//------------------------------------------------------------------------------
// ServerDriver.cpp
// Implementation of server driver class for processing syntax trees
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "ServerDriver.h"
#include <limits>

#include "Indexer.h"
#include "ServerDiagClient.h"
#include "SystemTaskDocs.h"
#include "ast/ServerCompilation.h"
#include "ast/ServerCompilationAnalysis.h"
#include "ast/TrustedUvmLibrary.h"
#include "completions/CompletionDispatch.h"
#include "diagnostics/DiagnosticSnapshotCodec.h"
#include "document/DocumentEdits.h"
#include "document/DocumentEditTransaction.h"
#include "document/NativeDiagnosticSnapshot.h"
#include "document/SlangDoc.h"
#include "lsp/LspTypes.h"
#include "lsp/RequestContext.h"
#include "lsp/URI.h"
#include "util/Converters.h"
#include "util/DisposableParseRequest.h"
#include "util/Formatting.h"
#include "util/Logging.h"
#include "util/Markdown.h"
#include "util/SlangExtensions.h"
#include "util/UvmPhaseTrace.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <queue>
#include <set>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "slang/ast/Compilation.h"
#include "slang/ast/Symbol.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/CoverSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/Type.h"
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/diagnostics/TextDiagnosticClient.h"
#include "slang/driver/Driver.h"
#include "slang/driver/SourceLoader.h"
#include "slang/parsing/Lexer.h"
#include "slang/parsing/Parser.h"
#include "slang/parsing/ParserMetadata.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"

namespace server {
using namespace slang;
namespace {
// Attribution only. Tree estimates may overlap through shared namespace views;
// the source registry separately deduplicates physical source allocations.
void traceDriverStorage(const char* event, ServerDriver& current, const ServerDriver* previous) {
    auto path = std::getenv("SLANG_DRIVER_STORAGE_TRACE");
    if (!path || !*path)
        return;
    auto syntaxBytes = [](const ServerDriver& driver) {
        std::set<const syntax::SyntaxTree*> seen;
        size_t bytes = 0;
        auto add = [&](const std::shared_ptr<syntax::SyntaxTree>& tree) {
            if (tree && seen.insert(tree.get()).second)
                bytes += tree->getRetainedSyntaxBytes();
        };
        for (const auto& tree : driver.driver.syntaxTrees)
            add(tree);
        for (const auto& [_, doc] : driver.docs)
            add(doc->getCachedSyntaxTree());
        return bytes;
    };
    const auto currentSyntax = syntaxBytes(current);
    const auto previousSyntax = previous ? syntaxBytes(*previous) : 0;
    const auto storage = current.sourceStorageUsage().total;
    const auto stamp = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    if (auto file = std::fopen(path, "a")) {
        std::fprintf(
            file, "%ld\t%lld\t%s\t%p\t%p\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\t%zu\n",
            long(slang::OS::getpid()), static_cast<long long>(stamp), event,
            static_cast<void*>(&current), static_cast<const void*>(previous), currentSyntax,
            previousSyntax, current.sm.getSourceLocationTableBytes() + current.sm.getMemoryUsage(),
            previous ? previous->sm.getSourceLocationTableBytes() + previous->sm.getMemoryUsage()
                     : 0,
            storage.total(), storage.locationTableBytes, storage.immutableTableBytes,
            storage.managers);
        std::fclose(file);
    }
}
} // namespace

bool ServerDriver::s_debugHoversEnabled =
#ifdef SLANG_DEBUG
    true;
#else
    false;
#endif

ServerDriver::ServerDriver(Indexer& indexer, SlangLspClient& client, const Config& config,
                           std::vector<std::string> buildfiles,
                           std::optional<std::string_view> workspaceFolder, bool requireValidConfig,
                           const ServerDriver* overlays,
                           const lsp::RequestContext* retirementContext,
                           bool borrowInitialLibraries, const ServerDriver* editorOverlays,
                           bool reuseInitialSources) :
    m_driverOwner(std::make_shared<driver::Driver>()), sm(m_driverOwner->sourceManager),
    diagEngine(m_driverOwner->diagEngine), client(client), driver(*m_driverOwner),
    diagClient(std::make_shared<ServerDiagClient>(
        sm, client, config.experimentalDiagnosticDeltaPublishing.value())),
    completions(*this, indexer, sm, options), codeActions(*this, sm, indexer), m_indexer(indexer),
    m_config(config), m_workspacePathPrefix(workspaceFolder.value_or("")) {
    options.set(ParallelDiagnosticOptions{config.experimentalParallelDiagnostics.value(),
                                          config.parallelDiagnosticThreads.value()});
    m_sourceRegistry = overlays ? overlays->m_sourceRegistry
                                : std::make_shared<SourceStorageRegistry>();
    m_sourceRegistry->track(driver.getSourceManagerObserver());
    m_stagedRetirement = retirementContext != nullptr;
    if (m_stagedRetirement)
        diagClient->disableDestructorPublication();
    // Syntax option bags can outlive this construction. Clear the shared request
    // on every exit so later native parsing cannot inherit a cancelled request.
    DisposableParseRequest parseRequest(retirementContext ? *retirementContext
                                                          : lsp::RequestContext{},
                                        retirementContext != nullptr);
    auto clearParseRequest = ScopeGuard([&] {
        if (retirementContext) {
            driver.options.parseCheckpoint = {};
            if (options.get<parsing::PreprocessorOptions>())
                options.insertOrGet<parsing::PreprocessorOptions>().parseCheckpoint = {};
        }
    });
    if (retirementContext) {
        retirementContext->checkpoint("before retirement inputs");
        driver.options.parseCheckpoint = parseRequest.callback();
    }
    if (overlays && (overlays->m_preserveTrustedUvm || borrowInitialLibraries) &&
        overlays->m_trustedScopes && config.experimentalScopeSemanticCache.value()) {
        if (overlays->m_preserveTrustedUvm)
            (void)overlays->trustedLibrarySourceContext(URI{});
        m_trustedScopes = overlays->m_trustedScopes;
        m_scopeBodies = overlays->m_scopeBodies;
        const auto semanticLimit = config.scopeSemanticBudgetMiB();
        if (m_scopeBodies && (borrowInitialLibraries ||
            semanticLimit != overlays->m_config.scopeSemanticBudgetMiB())) {
            // Exploration can leave independently analyzed RTL fragments and
            // rejected-context hints. They must not consume the first complete
            // design's admission budget. Keep fixed nominal semantics, but give
            // the configured design its own body registry. Existing borrowers
            // of the exploration registry remain valid.
            const auto frozen = config.frozenSources.value().value_or(
                Config::FrozenSourcesConfig{});
            m_scopeBodies = std::make_shared<ScopeBodyCache>(
                m_trustedScopes, semanticLimit ? size_t(*semanticLimit) * 1024 * 1024
                                               : std::numeric_limits<size_t>::max(),
                frozen.modules.value(), frozen.instances.value(), m_sourceRegistry, false,
                ScopeBodyCache::InstancePolicy::FreezeSelected);
        }
        m_scopeRoots = overlays->m_scopeRoots;
        m_scopeRootCount = overlays->m_scopeRootCount;
        m_scopeInstanceSelections = overlays->m_scopeInstanceSelections;
        sm.inheritImmutablePrefix(m_trustedScopes->sources);
        if (overlays->m_scopePrefix)
            m_scopePrefix = syntax::SyntaxTree::sharedPrefixView(overlays->m_scopePrefix, sm);
    }
    if (!m_trustedScopes && overlays &&
        (overlays->m_preserveTrustedUvm || borrowInitialLibraries) && overlays->m_trustedUvm &&
        config.experimentalUvmSemanticCache.value()) {
        m_trustedUvm = overlays->m_trustedUvm;
        sm.inheritImmutablePrefix(m_trustedUvm->sources);
    }
    if (isFrozenSourcesEnabled() || config.experimentalScopeSemanticCache.value())
        completions.requireCompletionEpoch();
    diagClient->setUriResolver([this](const URI& physical) {
        // Exact open URIs win; otherwise bind the known physical source to its
        // client's spelling. Never canonicalize arbitrary publication URIs.
        if (m_openDocs.contains(physical))
            return physical;
        for (const auto& uri : m_openDocs) {
            auto found = docs.find(uri);
            if (found != docs.end() &&
                sm.getFullPath(found->second->getBuffer()).generic_string() == physical.getPath())
                return uri;
        }
        return physical;
    });
    if (!m_workspacePathPrefix.empty() && m_workspacePathPrefix.back() != '/' &&
        m_workspacePathPrefix.back() != '\\') {
        m_workspacePathPrefix.push_back(std::filesystem::path::preferred_separator);
    }
    const auto* inputOverlays = editorOverlays ? editorOverlays : overlays;
    std::vector<std::filesystem::path> uvmEditorPaths;
    if (inputOverlays) {
        flat_hash_set<std::filesystem::path> uvmSources;
        if (!m_trustedScopes && !m_trustedUvm && !inputOverlays->m_openDocs.empty()) {
            if (const auto& tree = inputOverlays->driver.precompiledUvm) {
                for (auto buffer : tree->getSourceBufferIds()) {
                    const auto& path = tree->sourceManager().getFullPath(buffer);
                    if (!path.empty())
                        uvmSources.emplace(path);
                }
            }
        }
        for (const auto& uri : inputOverlays->m_openDocs) {
            auto found = inputOverlays->docs.find(uri);
            if (found == inputOverlays->docs.end() &&
                !inputOverlays->m_deferredEditorTexts.contains(uri) &&
                !inputOverlays->m_fixedScopeEditorTexts.contains(uri))
                continue;
            auto text = inputOverlays->editorText(uri);
            if (!text.empty() && text.back() == '\0')
                text.remove_suffix(1);
            auto path = found != inputOverlays->docs.end()
                            ? inputOverlays->sm.getFullPath(found->second->getBuffer())
                            : std::filesystem::weakly_canonical(uri.getPath());
            // A consumer borrowing fixed semantics must read the same fixed bytes.
            // The first driver in an explicit rebuild has no borrowed scope and
            // admits the latest editor bytes below.
            if (isFixedSemanticSource(path) && inputOverlays->m_fixedScopeEditorTexts.contains(uri))
                continue;
            if (uvmSources.contains(path))
                uvmEditorPaths.push_back(path);
            if (isFrozenSourcesEnabled() || found == inputOverlays->docs.end()) {
                std::error_code error;
                auto current = std::filesystem::weakly_canonical(uri.getPath(), error);
                if (!error)
                    path = current;
                driver.sourceLoader.addInputOverlay(path);
            }
            // A newly prepared fixed prefix can already contain this exact
            // unsaved overlay. Reuse it, or replace only this consumer's buffer;
            // assigning the same owned path twice is intentionally rejected.
            if (sm.isCached(path)) {
                if (auto existing = sm.readSource(path)) {
                    if (existing->data.size() != text.size() + 1 ||
                        existing->data.substr(0, text.size()) != text) {
                        SmallVector<char> buffer;
                        buffer.insert(buffer.end(), text.begin(), text.end());
                        buffer.push_back('\0');
                        sm.replaceBuffer(existing->id, std::move(buffer));
                    }
                    continue;
                }
            }
            sm.assignText(path.string(), text);
        }
    }

    const bool retainedLibraries = overlays && overlays->m_preserveTrustedUvm &&
                                   (m_trustedUvm || m_trustedScopes);
    m_configLoaded = parseAndLoadSources(buildfiles, requireValidConfig,
                                         borrowInitialLibraries || retainedLibraries ? overlays
                                                                                     : nullptr,
                                         reuseInitialSources, uvmEditorPaths);
    if (retirementContext)
        retirementContext->checkpoint("after retirement inputs");
}

bool ServerDriver::parseAndLoadSources(const std::vector<std::string>& buildfiles,
                                       bool requireValidConfig, const ServerDriver* libraryInputs,
                                       bool reuseInitialSources,
                                       std::span<const std::filesystem::path> uvmEditorPaths) {
    // Resolve configuration paths in the workspace, then restore the caller's
    // cwd before recording immutable source lookups for diagnostics.
    const auto previousDirectory = std::filesystem::current_path();
    auto restoreDirectory = ScopeGuard([&] {
        std::error_code error;
        std::filesystem::current_path(previousDirectory, error);
    });
    if (!m_workspacePathPrefix.empty())
        std::filesystem::current_path(m_workspacePathPrefix);
    driver.addStandardArgs();
    diagEngine.removeClient(driver.textDiagClient);
    if (requireValidConfig) {
        driver.textDiagClient = std::make_shared<TextDiagnosticClient>();
        diagEngine.addClient(driver.textDiagClient);
    }
    else {
        diagEngine.addClient(diagClient);
    }

    slang::CommandLine::ParseOptions parseOpts;
    parseOpts.expandEnvVars = true;
    parseOpts.ignoreProgramName = true;
    parseOpts.supportComments = true;
    parseOpts.ignoreDuplicates = true;
    std::optional<std::string> missingEnvironmentVariable;
    if (!m_config.env.value().empty()) {
        driver.commandFileEnvironment = [this, &missingEnvironmentVariable](const std::string& name) {
            auto value = m_config.getEnvironmentVariable(name);
            if (!value && !missingEnvironmentVariable)
                missingEnvironmentVariable = name;
            return value.value_or("");
        };
        parseOpts.environmentLookup = driver.commandFileEnvironment;
    }
    auto resetEnvironment = ScopeGuard([&] { driver.commandFileEnvironment = {}; });

    // Parse each config file's flags separately so -D defines are attributed correctly
    bool ok = true;

    for (auto& src : m_config.flagsByFile.value()) {
        auto guard = driver.setCurrentCommandFile(src.filePath);
        ok &= driver.parseCommandLine(src.flags, parseOpts);
    }

    if (m_config.compilationFilelist.value()) {
        auto path = std::filesystem::path(*m_config.compilationFilelist.value());
        if (path.is_relative())
            path = std::filesystem::path(m_workspacePathPrefix) / path;
        ok &= !m_config.compilationFilelist.value()->empty() &&
              driver.processCommandFiles(path.string(), true, false);
    }

    for (auto& buildfile : buildfiles) {
        if ((libraryInputs || m_config.experimentalUvmSemanticCache.value() ||
             m_config.experimentalScopeSemanticCache.value()) &&
            m_config.compilationFilelist.value()) {
            // The configured list was just read above. Processing the same list
            // again would append duplicate -D / include options and make an
            // unchanged provider appear incompatible with itself. Apply the
            // same rule to promotion, explicit rebuild and context retirement.
            const auto configured = std::filesystem::path(m_workspacePathPrefix) /
                                    *m_config.compilationFilelist.value();
            const auto requested = std::filesystem::path(m_workspacePathPrefix) / buildfile;
            std::error_code error;
            if (std::filesystem::equivalent(configured, requested, error) && !error)
                continue;
        }
        bool loaded = driver.processCommandFiles(buildfile, m_config.buildRelativePaths.value(),
                                                 false);
        ok &= loaded;
        if (loaded) {
            INFO("Processed build file: {}", buildfile);
        }
        else if (!requireValidConfig) {
            client.showError(fmt::format("Failed to process build file: {}", buildfile));
        }
    }

    if (missingEnvironmentVariable) {
        auto message = fmt::format("Unknown environment variable '{}' in build inputs",
                                   *missingEnvironmentVariable);
        if (requireValidConfig) {
            WARN("Config reload failed: {}", message);
        }
        else {
            client.showError(message);
        }
        ok = false;
    }

    driver.options.errorLimit = 0;
    ok &= driver.processOptions(false);
    if (!ok && !requireValidConfig)
        client.showError(m_config.compilationFilelist.value()
                             ? "Failed to parse configuration or compilation filelist"
                             : "Failed to parse config flags");
    for (const auto& directory : m_config.incdirs.value()) {
        auto path = std::filesystem::path(directory);
        if (path.is_relative() && !m_workspacePathPrefix.empty())
            path = std::filesystem::path(m_workspacePathPrefix) / path;
        if (auto ec = sm.addUserDirectories(path.string())) {
            ok = false;
            auto message = fmt::format("Cannot use include directory {}: {}", path.string(),
                                       ec.message());
            if (requireValidConfig) {
                WARN("Config reload failed: {}", message);
            }
            else {
                client.showError(message);
            }
        }
    }

    // Facts must be requested before the UVM archive is restored; setting this
    // only with later compilation options would leave the fixed prefix untraced.
    driver.options.trackMacroAccesses = m_config.experimentalMethodBodyQueries.value() &&
        m_config.experimentalMethodBodyMacroProof.value() &&
        m_config.methodBodyMacroProofMaxMiB.value() != 0;
    driver.options.maxTrackedMacroAccessBytes =
        uint64_t(m_config.methodBodyMacroProofMaxMiB.value()) * 1024 * 1024;
    ok &= configureUvmLibrary(m_workspacePathPrefix.empty()
                                  ? previousDirectory
                                  : std::filesystem::path(m_workspacePathPrefix),
                              requireValidConfig, uvmEditorPaths);
    if (m_config.uvm.value() && m_config.uvm.value()->useBundled.value() &&
        !driver.precompiledUvm) {
        options = driver.createOptionBag();
        options.set(ParallelDiagnosticOptions{m_config.experimentalParallelDiagnostics.value(),
                                              m_config.parallelDiagnosticThreads.value()});
        auto pp = options.getOrDefault<parsing::PreprocessorOptions>();
        pp.precompiledSourceRoot = m_uvmDirectory;
        options.set(pp);
        m_configurationInputsFailed = m_nativeInputsFailed = true;
        return false;
    }
    if (m_config.experimentalUvmSemanticCache.value() &&
        (m_config.experimentalFrozenSources.value() ||
         m_config.experimentalMethodScopeOverlay.value()))
        ok &= uvmConfigurationError(
            "experimentalUvmSemanticCache cannot be combined with experimentalFrozenSources "
            "or experimentalMethodScopeOverlay",
            requireValidConfig);

    if (!ok && requireValidConfig) {
        WARN("Config reload failed: {}", driver.textDiagClient->getString());
        return false;
    }

    // Build macro name -> source file map from the driver's per-file define lists
    for (auto& [path, meta] : driver.getCommandFileMetadata()) {
        for (auto& define : meta.defines) {
            auto eqPos = define.find('=');
            auto macroName = eqPos != std::string::npos ? define.substr(0, eqPos) : define;
            m_defineSources[macroName] = path;
        }
    }

    // Configure diagnostic engine. The LSP server reports warnings as editor
    // diagnostics by default; user-provided -Wno-* mappings still suppress
    // specific warnings via the severity table populated by processOptions().
    diagEngine.setIgnoreAllWarnings(false);
    diagEngine.setIgnoreAllNotes(false);

    const auto frozen = m_config.frozenSources.value().value_or(Config::FrozenSourcesConfig{});
    m_captureFrozenNativeSeed = isFrozenSourcesEnabled() && frozen.syntaxBudgetBytes() &&
                                (!frozen.packages.value().empty() ||
                                 !frozen.modules.value().empty() ||
                                 !frozen.instances.value().empty()) &&
                                !std::getenv("SLANG_FROZEN_NATIVE_SEED_DISABLE");
    driver.options.captureUvmPrefix = isUvmPrefixCacheEnabled() || m_captureFrozenNativeSeed;
    driver.options.trackMacroHistory = m_config.experimentalMethodBodyQueries.value();
    options = driver.createOptionBag();
    options.set(ParallelDiagnosticOptions{m_config.experimentalParallelDiagnostics.value(),
                                          m_config.parallelDiagnosticThreads.value()});
    if (m_config.experimentalMethodBodyQueries.value()) {
        options.insertOrGet<ast::CompilationOptions>().flags |=
            ast::CompilationFlags::TrackSubroutineBodyDependencies;
    }
    options.set(driver.getAnalysisOptions());
    if (libraryInputs) {
        // Both initial promotion and retirement can retain nominal libraries.
        // Reprocess command files and compare effective options; equal Config
        // values alone do not prove that a filelist stayed unchanged.
        auto previous = libraryInputs->driver.createOptionBag();
        if (m_config.experimentalMethodBodyQueries.value())
            previous.insertOrGet<ast::CompilationOptions>().flags |=
                ast::CompilationFlags::TrackSubroutineBodyDependencies;
        previous.set(libraryInputs->driver.getAnalysisOptions());
        auto fingerprint = [](const Bag& bag) {
            // Precompiled syntax is checked by configureUvmLibrary's preparse
            // key. It is a live owner, not a serializable compiler option.
            const Bag values{bag.getOrDefault<parsing::LexerOptions>(),
                             bag.getOrDefault<parsing::PreprocessorOptions>(),
                             bag.getOrDefault<parsing::ParserOptions>(),
                             bag.getOrDefault<ast::CompilationOptions>(),
                             bag.getOrDefault<driver::SourceOptions>(),
                             bag.getOrDefault<analysis::AnalysisOptions>()};
            // Scheduling does not alter compiler semantics or fixed-library inputs.
            // Account for this known server-only option; unknown options still fail closed.
            if (bag.size() != values.size() + (bag.get<syntax::PrecompiledUvmSyntax>() ? 1 : 0) +
                                  (bag.get<ParallelDiagnosticOptions>() ? 1 : 0))
                throw diagnostic_snapshot::CodecError("unsupported initial library option");
            return rfl::json::write(diagnostic_snapshot::captureOptions(values));
        };
        auto commandDefines = [](const driver::Driver& input) {
            std::map<std::string, std::vector<std::string>> result;
            for (const auto& [path, metadata] : input.getCommandFileMetadata())
                result.emplace(path.generic_string(), metadata.defines);
            return result;
        };
        try {
            if (fingerprint(options) != fingerprint(previous) ||
                rfl::json::write(sm.getIncludeConfiguration()) !=
                    rfl::json::write(libraryInputs->sm.getIncludeConfiguration()) ||
                commandDefines(driver) != commandDefines(libraryInputs->driver))
                return false;
        }
        catch (const diagnostic_snapshot::CodecError&) {
            return false;
        }
    }
    // Native command files can change cwd and install include paths. Only the
    // subsequent source parse belongs to the immutable diagnostic replay graph.
    // Existing editor overlays remain in the cache and their actual reads are recorded.
    std::filesystem::current_path(previousDirectory);
    restoreDirectory.release();
    sm.setFastCwdSnapshotChecks(m_config.fastCwdSnapshotChecks.value());
    sm.enableSnapshotRecording(true);
    m_configurationInputsFailed = !ok;
    // Only the immediate fixed-provider isolation handoff can borrow this parse.
    // Effective options were compared above; these are raw reads, never a proof
    // result. Retirement and explicit reload still construct fresh input evidence.
    const bool reusedInitial = ok && reuseInitialSources && libraryInputs &&
                               !libraryInputs->m_nativeInputsFailed &&
                               driver.tryReuseInitialParsedSources(libraryInputs->driver);
    traceDriverStorage("before-input-parse", *this, libraryInputs);
    std::shared_ptr<syntax::SyntaxTree> initialCheckpointTree;
    size_t initialCheckpointRoots = 0;
    const auto& selectedPackages = frozen.packages.value();
    const bool namedPackageBoundary = !selectedPackages.empty() &&
        frozen.modules.value().empty() && frozen.instances.value().empty();
    const bool adaptiveStartupPrefix = namedPackageBoundary &&
        m_config.experimentalSyntaxPrefixCache.value() &&
        m_config.experimentalCooperativeAnalysis.value() && !m_config.syntaxPrefixBudgetMiB() &&
        driver.options.trackMacroHistory && !driver.options.trackMacroAccesses;
    // Named source freezing can reuse the original preprocessing state on
    // a native miss. This does not enable syntax caching for other routes.
    const bool frozenReplay = !frozen.maxMiB.value() &&
        (!selectedPackages.empty() || !frozen.modules.value().empty());
    const bool frozenFallbackCapture = !libraryInputs && m_captureFrozenNativeSeed &&
        (frozenReplay || m_config.experimentalSyntaxPrefixCache.value()) &&
        !m_config.syntaxPrefixBudgetMiB() &&
        isCooperativeAnalysisEnabled() && !driver.options.trackMacroAccesses &&
        driver.options.singleUnit.value_or(false) && (m_uvmEntryPath.empty() || driver.precompiledUvm);
    // When local method queries already track macro history, the first native
    // parse can record its root boundaries without reparsing to seed the cache.
    const bool standaloneStartupPrefix = !libraryInputs && !isFrozenSourcesEnabled() &&
        !m_config.experimentalScopeSemanticCache.value() &&
        m_config.experimentalSyntaxPrefixCache.value() && !m_config.syntaxPrefixBudgetMiB() &&
        driver.options.trackMacroHistory && !driver.options.trackMacroAccesses &&
        isCooperativeAnalysisEnabled() && driver.options.singleUnit.value_or(false) &&
        m_uvmEntryPath.empty();
    const bool explicitTopBoundary =
        selectedPackages.empty() && frozen.modules.value().empty() &&
        frozen.instances.value().size() == 1 &&
        std::ranges::find(driver.options.topModules, frozen.instances.value().front()) !=
            driver.options.topModules.end();
    // A subtree's physical boundary is known only after the first parse.
    // Record its checkpoints on that parse without enabling method-body history
    // for later editor parses. The deferred view still needs the usual proof.
    const bool standaloneSubtreeBoundary = m_uvmEntryPath.empty() &&
        isCooperativeAnalysisEnabled() && selectedPackages.empty() && frozen.modules.value().empty() &&
        std::ranges::any_of(frozen.instances.value(), [](const auto& path) {
            return path.find('.') != std::string::npos;
        });
    const bool deferredBoundary = !explicitTopBoundary && !frozen.instances.value().empty() &&
        (driver.options.trackMacroHistory || standaloneSubtreeBoundary) &&
        !driver.options.trackMacroAccesses;
    const bool scopedStartupPrefix = adaptiveStartupPrefix ||
        (deferredBoundary && m_config.experimentalSyntaxPrefixCache.value() &&
         !m_config.syntaxPrefixBudgetMiB() && isCooperativeAnalysisEnabled());
    // Retirement preserves the fixed provider's namespace but must still load
    // current mutable roots and command files. Offer only the already validated
    // ordered prefix to the native loader; all other source groups parse normally.
    auto previousParseOverride = std::move(driver.sourceLoader.singleUnitParseOverride);
    auto restoreParseOverride = ScopeGuard(
        [&] { driver.sourceLoader.singleUnitParseOverride = std::move(previousParseOverride); });
    if (libraryInputs && libraryInputs->m_preserveTrustedUvm && m_trustedScopes && m_scopePrefix &&
        m_config.experimentalCooperativeAnalysis.value()) {
        driver.sourceLoader.singleUnitParseOverride = [this](std::span<const SourceBuffer> buffers,
                                                             const Bag& parseOptions) {
            std::vector<std::filesystem::path> paths;
            paths.reserve(buffers.size());
            for (auto buffer : buffers)
                paths.push_back(sm.getFullPath(buffer.id));
            return resumeScopeLibrary(paths, buffers, parseOptions, false);
        };
    }
    else if (ok && (frozenFallbackCapture || standaloneStartupPrefix)) {
        driver.sourceLoader.singleUnitParseOverride =
            [&](std::span<const SourceBuffer> buffers, const Bag& parseOptions) {
                auto capture = parseOptions;
                auto& pp = capture.insertOrGet<parsing::PreprocessorOptions>();
                pp.captureUvmPrefix = false;
                pp.trackMacroHistory = true;
                initialCheckpointTree = syntax::SyntaxTree::fromBuffersWithDeferredCheckpoints(
                    buffers, sm, capture, /* sealForEditing */ true);
                return initialCheckpointTree;
            };
    }
    else if (ok && !reusedInitial && !libraryInputs &&
             m_config.experimentalScopeSemanticCache.value() &&
             !m_config.experimentalFrozenSources.value() &&
             !m_config.experimentalMethodScopeOverlay.value() &&
             !m_config.scopeSemanticBudgetMiB() &&
             (m_uvmEntryPath.empty() ||
              ((deferredBoundary || adaptiveStartupPrefix) && driver.precompiledUvm)) &&
             driver.options.singleUnit.value_or(false) &&
             (namedPackageBoundary || explicitTopBoundary || deferredBoundary)) {
        // The file name suggests a boundary for a package. The resolved
        // declarations and exact ordered roots must still confirm it.
        driver.sourceLoader.singleUnitParseOverride =
            [&](std::span<const SourceBuffer> buffers, const Bag& parseOptions)
                -> std::shared_ptr<syntax::SyntaxTree> {
                if (deferredBoundary || (adaptiveStartupPrefix && driver.precompiledUvm)) {
                    auto capture = parseOptions;
                    capture.insertOrGet<parsing::PreprocessorOptions>().trackMacroHistory = true;
                    initialCheckpointTree = syntax::SyntaxTree::fromBuffersWithDeferredCheckpoints(
                        buffers, sm, capture, scopedStartupPrefix);
                    return initialCheckpointTree;
                }
                if (explicitTopBoundary && driver.options.topModules.size() == 1) {
                    // Built syntax knows the actual declaration's last root,
                    // even when the enclosing file does not name its module.
                    auto selectsLastRoot = [&](const syntax::SyntaxTree& tree) {
                        return std::ranges::any_of(tree.getMetadata().nodeMeta,
                                                   [&](const auto& entry) {
                            const auto* node = entry.first;
                            if (node->kind != syntax::SyntaxKind::ModuleDeclaration ||
                                node->header->name.valueText() != driver.options.topModules.front())
                                return false;
                            auto id = sm.getFullyExpandedLoc(node->getLastToken().location()).buffer();
                            while (auto from = sm.getIncludedFrom(id))
                                id = sm.getFullyExpandedLoc(from).buffer();
                            return id == buffers.back().id;
                        });
                    };
                    auto tree = syntax::SyntaxTree::fromBuffersWithTerminalCheckpoint(
                        buffers, sm, parseOptions, selectsLastRoot);
                    if (tree->getPrefixSourceEffects().has_value()) {
                        initialCheckpointTree = tree;
                        initialCheckpointRoots = buffers.size();
                    }
                    return tree;
                }
                if (buffers.size() < 2)
                    return {};
                const auto pp = parseOptions.getOrDefault<parsing::PreprocessorOptions>();
                if (pp.bufferChangeCB || !pp.keywordMapping.empty() || pp.captureUvmPrefix)
                    return {};
                size_t boundary = buffers.size() - 1;
                if (namedPackageBoundary) {
                    flat_hash_map<std::filesystem::path, size_t> matches;
                    for (const auto& name : selectedPackages)
                        matches.try_emplace(name, 0);
                    boundary = 0;
                    for (size_t i = 0; i < buffers.size(); ++i) {
                        auto found = matches.find(sm.getFullPath(buffers[i].id).stem());
                        if (found == matches.end())
                            continue;
                        if (found->second)
                            return {}; // More than one file suggests this package.
                        found->second = i + 1;
                        boundary = std::max(boundary, i + 1);
                    }
                    if (!boundary || boundary == buffers.size() ||
                        std::ranges::any_of(matches, [](const auto& match) { return !match.second; }))
                        return {};
                }
                if (adaptiveStartupPrefix) {
                    initialCheckpointTree = syntax::SyntaxTree::fromBuffersWithDeferredCheckpoints(
                        buffers, sm, parseOptions, /* sealForEditing */ true);
                    return initialCheckpointTree;
                }
                initialCheckpointRoots = boundary;
                initialCheckpointTree = syntax::SyntaxTree::fromBuffersWithCheckpoint(
                    buffers, sm, parseOptions, initialCheckpointRoots);
                return initialCheckpointTree;
            };
    }
    if (reusedInitial) {
        INFO("initial-reuse: shared prepared native syntax for fixed-provider isolation");
    }
    else {
        ok &= driver.parseAllSources();
    }
    traceDriverStorage("after-input-parse", *this, libraryInputs);
    if (!m_uvmEntryPath.empty() && !completeUvmLibraryInputs(requireValidConfig)) {
        ok = false;
        m_configurationInputsFailed = true;
    }
    diagEngine.setMappingsFromPragmas();

    if (requireValidConfig) {
        if (!ok) {
            WARN("Source reload failed: {}", driver.textDiagClient->getString());
            return false;
        }
        if (!driver.textDiagClient->getString().empty())
            WARN("Config reload diagnostics: {}", driver.textDiagClient->getString());
        diagEngine.removeClient(driver.textDiagClient);
        diagEngine.addClient(diagClient);
    }
    m_nativeInputsFailed = !ok;
    // Initial native capture is separate from independent completion-file parsing.
    // Keep those query parses under the explicitly enabled older UVM contract only.
    auto queryPP = options.getOrDefault<parsing::PreprocessorOptions>();
    queryPP.captureUvmPrefix = isUvmPrefixCacheEnabled();
    options.set(std::move(queryPP));
    {
        const auto releaseStartupCheckpoints = ScopeGuard([&] {
            if (initialCheckpointTree && !initialCheckpointRoots &&
                !initialCheckpointTree->hasSealedDeferredCheckpoints())
                initialCheckpointTree->discardDeferredCheckpoints();
        });
        if (ok && m_config.experimentalScopeSemanticCache.value())
            prepareScopeLibrary(initialCheckpointTree, initialCheckpointRoots,
                                buildfiles.size() == 1 && !m_stagedRetirement &&
                                    !m_config.experimentalUvmSemanticCache.value());
    }
    if (ok && !m_trustedScopes && m_config.experimentalUvmSemanticCache.value())
        prepareTrustedUvmLibrary();
    // Initial fixed-provider isolation already proved and transferred the same
    // parsed inputs. Its new namespace view retains the original checkpoint.
    if (reusedInitial && libraryInputs->driver.syntaxTrees.size() == 1 &&
        libraryInputs->m_pendingSyntaxPrefix == libraryInputs->driver.syntaxTrees.front()) {
        initialCheckpointTree = driver.syntaxTrees.front();
        initialCheckpointRoots = libraryInputs->m_pendingSyntaxRoots;
        if (scopedStartupPrefix && !initialCheckpointRoots && m_scopePrefix &&
            libraryInputs->m_scopePrefix &&
            libraryInputs->m_syntaxPrefixBase.lock() == libraryInputs->m_scopePrefix &&
            m_trustedScopes == libraryInputs->m_trustedScopes &&
            initialCheckpointTree->hasSealedDeferredCheckpoints()) {
            m_pendingSyntaxPrefix = initialCheckpointTree;
            m_syntaxPrefixBase = m_scopePrefix;
        }
    }
    traceDriverStorage("after-library-prepare", *this, libraryInputs);
    installConfiguredUnits(driver.syntaxTrees);
    // A projected library does not own a contiguous syntax prefix. Leave the
    // startup parse's checkpoint pending for the first real edit to certify.
    const auto syntaxLimit = m_config.syntaxPrefixBudgetMiB();
    const bool keepFrozenStartupPrefix = frozenFallbackCapture &&
        (m_config.experimentalSyntaxPrefixCache.value() ||
         std::ranges::any_of(m_frozenPlans.units, [](const auto& plan) {
             return plan.frozenRootCount < plan.roots.size();
         }));
    if (ok && (keepFrozenStartupPrefix || standaloneStartupPrefix) && initialCheckpointTree &&
        initialCheckpointTree->hasSealedDeferredCheckpoints() && !m_scopePrefix &&
        driver.syntaxTrees.size() == 1 && driver.syntaxTrees.front() == initialCheckpointTree) {
        m_pendingSyntaxPrefix = initialCheckpointTree;
    }
    else if (initialCheckpointTree &&
        (initialCheckpointRoots || initialCheckpointTree->hasSealedDeferredCheckpoints()) &&
        !m_scopePrefix && m_trustedScopes &&
        m_config.experimentalSyntaxPrefixCache.value() && (!syntaxLimit || *syntaxLimit) &&
        m_config.experimentalCooperativeAnalysis.value() &&
        initialCheckpointRoots < m_scopeRoots.size() && driver.syntaxTrees.size() == 1 &&
        driver.syntaxTrees.front() == initialCheckpointTree) {
        m_pendingSyntaxPrefix = driver.syntaxTrees.front();
        m_pendingSyntaxRoots = initialCheckpointRoots;
    }
    else if (initialCheckpointTree && m_pendingSyntaxPrefix != initialCheckpointTree) {
        initialCheckpointTree->discardDeferredCheckpoints();
    }
    // Namespace handoff copies the journal reference. Only the new view needs
    // its boundaries once the original startup parse has been transferred.
    if (reusedInitial && !initialCheckpointRoots && initialCheckpointTree &&
        libraryInputs->m_pendingSyntaxPrefix)
        libraryInputs->m_pendingSyntaxPrefix->discardDeferredCheckpoints();
    return ok;
}

std::vector<SourceBuffer> ServerDriver::getExplorePreincludeBuffers(BufferID target) {
    std::vector<SourceBuffer> buffers;
    if (comp || m_config.explorePreincludeFiles.value().empty())
        return buffers;

    auto targetPath = sm.getFullPath(target);
    bool targetIsRoot = false;
    flat_hash_set<URI> roots;
    for (const auto& configured : m_config.explorePreincludeFiles.value()) {
        auto path = std::filesystem::path(configured);
        if (path.is_relative())
            path = std::filesystem::path(m_workspacePathPrefix) / path;
        std::error_code ec;
        auto canonical = std::filesystem::weakly_canonical(path, ec);
        if (!ec)
            path = canonical;
        roots.emplace(URI::fromFile(path));
        m_explorePreincludeUris.emplace(URI::fromFile(path));
        targetIsRoot |= path == targetPath;
        auto buffer = sm.readSource(path.string(), nullptr);
        if (!buffer) {
            if (m_reportedPreincludeFailures.emplace(path.string()).second)
                client.showError(fmt::format("Failed to read exploration preinclude {}: {}",
                                             path.string(), buffer.error().message()));
            continue;
        }
        m_reportedPreincludeFailures.erase(path.string());
        buffers.push_back(*buffer);
    }
    // Never force a macro header to include itself: include guards would hide its
    // edited text and break diagnostics/navigation in the macro document itself.
    if (buffers.empty()) {
        if (m_explorePreincludeTree) {
            m_explorePreincludeTree.reset();
            ++m_explorePreincludeRevision;
        }
        return {};
    }

    if (!m_explorePreincludeTree || !hasValidBuffers(sm, m_explorePreincludeTree)) {
        m_explorePreincludeTree = syntax::SyntaxTree::fromBuffers(buffers, sm, options);
        ++m_explorePreincludeRevision;
        m_explorePreincludeUris = std::move(roots);
        for (auto buffer : m_explorePreincludeTree->getSourceBufferIds()) {
            auto path = sm.getFullPath(buffer);
            if (!path.empty())
                m_explorePreincludeUris.emplace(URI::fromFile(path));
        }
    }
    if (targetIsRoot || m_explorePreincludeUris.contains(URI::fromFile(targetPath)))
        return {};
    return buffers;
}

bool ServerDriver::isExplorePreinclude(const URI& uri) const {
    if (!hasExplorePreincludes())
        return false;
    if (m_explorePreincludeUris.contains(uri))
        return true;
    auto found = docs.find(uri);
    if (found != docs.end())
        return m_explorePreincludeUris.contains(
            URI::fromFile(sm.getFullPath(found->second->getBuffer())));
    std::error_code ec;
    auto path = std::filesystem::weakly_canonical(std::filesystem::path(uri.getPath()), ec);
    return m_explorePreincludeUris.contains(ec ? uri : URI::fromFile(path));
}

void ServerDriver::issueExplorePreincludeDiagnostics(BufferID target) {
    if (!hasExplorePreincludes())
        return;
    auto targetUri = URI::fromFile(sm.getFullPath(target));
    bool changed = m_publishedPreincludeRevision != m_explorePreincludeRevision;
    if (changed) {
        // Clear previous members too: a header may have left the preinclude graph.
        for (const auto& uri : m_publishedPreincludeUris)
            diagClient->clear(uri);
        for (const auto& uri : m_explorePreincludeUris)
            diagClient->clear(uri);
    }
    else if (m_explorePreincludeUris.contains(targetUri)) {
        // analyzeDocument cleared this macro document before entering here.
        diagClient->clear(targetUri);
    }
    else {
        return;
    }
    if (!m_explorePreincludeTree)
        return;
    for (auto buffer : m_explorePreincludeTree->getSourceBufferIds())
        diagEngine.setMappingsFromPragmas(buffer);
    for (const auto& diagnostic : m_explorePreincludeTree->diagnostics()) {
        auto location = sm.getFullyOriginalLoc(diagnostic.location);
        if (changed ||
            (location.valid() && URI::fromFile(sm.getFullPath(location.buffer())) == targetUri))
            diagEngine.issue(diagnostic);
    }
}

void ServerDriver::analyzeDocument(SlangDoc& doc, const lsp::RequestContext& ctx,
                                   SemanticDiagnosticBatch* batch,
                                   const DocumentAnalysisInputs* inputs,
                                   DiagnosticSyntaxSources* syntaxSources) {
    ctx.throwIfCancelled("before diagnostics");

    if (comp) {
        bool covered = false;
        ServerCompilation::CurrentSyntaxInputs currentInputs;
        if (syntaxSources && syntaxSources->snapshotRevision == m_snapshotRevision &&
            m_configuredUnitRevision == m_snapshotRevision &&
            syntaxSources->indexRevision == getDependencyIndexRevision() &&
            syntaxSources->sourceEntries == sm.getSourceLocationEntryCount()) {
            covered = syntaxSources->paths.contains(sm.getFullPath(doc.getBuffer()));
        }
        else {
            auto previousUnits = m_configuredUnits;
            const bool refreshed = refreshConfiguredUnits(ctx);
            if (m_designUsesConfiguredUnits && previousUnits != m_configuredUnits)
                comp->invalidateDocuments(m_configuredUnits);
            std::span<const std::shared_ptr<SlangDoc>> refreshedUnits;
            if (refreshed && m_designUsesConfiguredUnits && !m_nativeInputsFailed)
                refreshedUnits = m_configuredUnits;
            currentInputs = comp->getCurrentSyntaxTrees(ctx, refreshedUnits);
            const auto& trees = currentInputs.trees;
            const auto path = sm.getFullPath(doc.getBuffer());
            if (syntaxSources) {
                syntaxSources->publishedModel.reset();
                syntaxSources->paths.clear();
                ctx.checkpoint("before indexing full-design syntax sources");
                for (const auto& tree : trees)
                    for (auto id : tree->getSourceBufferIds())
                        syntaxSources->paths.insert(sm.getFullPath(id));
                syntaxSources->snapshotRevision = m_snapshotRevision;
                syntaxSources->indexRevision = getDependencyIndexRevision();
                syntaxSources->sourceEntries = sm.getSourceLocationEntryCount();
                covered = syntaxSources->paths.contains(path);
            }
            else {
                covered = std::ranges::any_of(trees, [&](const auto& tree) {
                    return std::ranges::any_of(tree->getSourceBufferIds(), [&](auto id) {
                        return sm.getFullPath(id) == path;
                    });
                });
            }
        }
        if (covered) {
            // A shallow view cannot validate bind targets and cross-hierarchy
            // references. Publish from the current full design for its sources.
            publishCompilationDiagnostics(&doc.getURI(), &ctx, &currentInputs, syntaxSources);
            m_fullDiagnosticGeneration = m_diagnosticGeneration;
            publishInactiveRegions(doc, ctx);
            return;
        }
    }

    auto cwdPhase = sm.beginFastCwdPhase();
    // Clear and re-issue diagnostics for this document
    auto update = diagClient->beginUpdate();
    diagClient->clear(doc.getURI());

    auto analysis = doc.issueDiagnosticsTo(diagEngine, ctx, batch, inputs);
    issueExplicitContextDiagnostics(doc.getURI());
    ctx.throwIfCancelled("before publishing diagnostics");
    cwdPhase.finish();
    update.commit();
    if (!comp && !m_config.explorePreincludeFiles.value().empty()) {
        // Publication bookkeeping commits with the diagnostic transaction. A cancelled
        // attempt must retry the shared header diagnostics on the next analysis.
        m_publishedPreincludeRevision = m_explorePreincludeRevision;
        m_publishedPreincludeUris = m_explorePreincludeUris;
    }
    diagClient->setVersion(doc.getURI(), doc.getVersion());
    diagClient->pushDiags(doc.getURI());

    publishInactiveRegions(doc, ctx, std::move(analysis));
}

void ServerDriver::updateSavedDocumentIndex(SlangDoc& doc, const lsp::RequestContext& ctx) {
    if (hasConfiguredCompilationInputs() || (!comp && hasSourceContextHints())) {
        auto inputs = doc.getAnalysisInputs(ctx);
        m_indexer.updateDocument(doc.getURI().getPath(), *inputs.tree, inputs.buffer);
    }
    else
        m_indexer.updateDocument(doc.getURI().getPath(), *doc.getSyntaxTree(ctx), doc.getBuffer());
    m_indexer.updateIncludes(*doc.getSyntaxTree(ctx));
}

void ServerDriver::onDocDidSave(SlangDoc& doc, bool deferPendingDiagnostics) {
    advanceSnapshotRevision();
    updateSavedDocumentIndex(doc, {});

    if (!comp) {
        analyzeDocument(doc);
        // Reanalyze open documents whose dependency buffers were invalidated
        for (const auto& uri : m_openDocs) {
            if (uri == doc.getURI())
                continue;

            auto it = docs.find(uri);
            if (it == docs.end()) {
                ERROR("Open Doc {} not found", uri.getPath());
                continue;
            }
            if (it->second->hasAnalysis() && it->second->getSyntaxTree() != doc.getSyntaxTree())
                continue;

            analyzeDocument(*it->second);
        }
    }
    else {
        if (m_designUsesConfiguredUnits && m_fullDiagnosticGeneration &&
            m_fullDiagnosticGeneration == m_diagnosticGeneration &&
            !comp->needsDiagnosticPreparation() &&
            m_fullDiagnosticModel.lock() == comp->m_analysis &&
            comp->matchesDocuments(m_configuredUnits)) {
            const auto inputs = comp->getCurrentSyntaxTrees({}, {});
            // Match the model's original inputs, including when it holds syntax
            // views in an isolated source namespace. A sibling edit can invalidate
            // an unchanged target, so the whole current design must still match.
            if (!m_nativeInputsFailed && !inputs.trees.empty() &&
                m_fullDiagnosticModel.lock() == comp->m_analysis &&
                comp->matchesCurrentInputSyntax(inputs.trees) &&
                comp->containsCurrentSource(sm.getFullPath(doc.getBuffer()))) {
                client.onWorkspaceCodeLensRefresh(std::monostate{});
                client.onWorkspaceInlayHintRefresh(std::monostate{});
                diagClient->setVersion(doc.getURI(), doc.getVersion());
                diagClient->pushDiags(doc.getURI());
                publishInactiveRegions(doc);
                UvmPhaseTrace().mark("current-full-diagnostics-reused-on-save");
                return;
            }
        }
        if (deferPendingDiagnostics && isCooperativeAnalysisEnabled() &&
            m_designUsesConfiguredUnits && !m_nativeInputsFailed &&
            m_configuredUnitRevision == m_snapshotRevision &&
            m_pendingIncludedDiagnostics.contains(doc.getURI())) {
            const auto& path = sm.getFullPath(doc.getBuffer());
            const bool covered = std::ranges::any_of(m_currentConfiguredTrees, [&](const auto& tree) {
                return std::ranges::any_of(tree->getSourceBufferIds(), [&](auto id) {
                    return sm.getFullPath(id) == path;
                });
            });
            if (covered) {
                // The save index is current. The queued edit will publish the
                // whole design, with newer foreground edits still able to win.
                client.onWorkspaceCodeLensRefresh(std::monostate{});
                client.onWorkspaceInlayHintRefresh(std::monostate{});
                UvmPhaseTrace().mark("pending-full-diagnostics-reused-on-save");
                return;
            }
        }
        if (m_designUsesConfiguredUnits)
            comp->refreshDocuments(m_configuredUnits);
        else
            comp->refresh();
        invalidateAnalysesAndRefreshClient();
        publishCompilationDiagnostics(&doc.getURI());
        // Pending jobs covered by this full pass still finish their inactive-region
        // work, but must not overwrite full-design diagnostics with shallow results.
        m_fullDiagnosticGeneration = m_diagnosticGeneration;
        publishInactiveRegions(doc);
    }
}

void ServerDriver::publishCompilationDiagnostics(
    const URI* priorityUri, const lsp::RequestContext* ctx,
    const ServerCompilation::CurrentSyntaxInputs* inputs,
    DiagnosticSyntaxSources* indexedSources) {
    m_scopedQueryView.reset();
    auto cwdPhase = sm.beginFastCwdPhase();
    auto update = diagClient->beginUpdate();
    const std::span<const std::shared_ptr<syntax::SyntaxTree>> discovered =
        inputs ? std::span<const std::shared_ptr<syntax::SyntaxTree>>(inputs->trees)
               : std::span<const std::shared_ptr<syntax::SyntaxTree>>{};
    const bool inheritedSyntaxSynchronized = inputs && inputs->inheritedSyntaxSynchronized;
    if (isCooperativeAnalysisEnabled()) {
        UvmPhaseTrace preparation;
        const bool needsPreparation = comp->needsDiagnosticPreparation();
        if (needsPreparation) {
            for (const auto& [_, doc] : docs)
                doc->releaseUnborrowedDesignAnalysis();
            preparation.mark("cooperative-query-cache-release");
        }
        // A finished query cache is not an active borrower. After it releases
        // its view, the existing sole-owner path can prepare the current root.
        // Real external views still force the private replacement path. A
        // cancelled root remains dirty; never restore a view of partial work.
        comp->prepareDiagnostics(ctx ? *ctx : lsp::RequestContext{}, discovered,
                                 inheritedSyntaxSynchronized);
        if (needsPreparation)
            preparation.mark("cooperative-diagnostic-prepare");
    }
    else if (!discovered.empty())
        comp->ensureCurrent(ctx ? *ctx : lsp::RequestContext{}, discovered,
                            inheritedSyntaxSynchronized);
    auto design = comp->createActiveDesignContext({}, ctx ? *ctx : lsp::RequestContext{});
    auto& analysis = design.getAnalysis();
    const auto publicationRevision = m_snapshotRevision;
    const auto publicationGeneration = m_diagnosticGeneration;
    const auto requireCurrentModel = [&] {
        if (publicationRevision != m_snapshotRevision ||
            publicationGeneration != m_diagnosticGeneration || !comp->hasCurrentModel() ||
            &analysis != comp->m_analysis.get())
            throw lsp::RequestCancelled("full-design diagnostic inputs changed before publication");
    };
    const auto trees = analysis.compilation.getSyntaxTrees();
    flat_hash_set<URI> currentSources;
    const auto addSource = [&](const std::filesystem::path& path) {
        if (!path.empty())
            currentSources.emplace(URI::fromFile(path));
    };
    // Frozen source namespaces may install views of the exact routed trees.
    // Their original identities still prove the same source buffer paths.
    const bool useIndexedSources = indexedSources && !discovered.empty() &&
                                   indexedSources->snapshotRevision == m_snapshotRevision &&
                                   indexedSources->sourceEntries == sm.getSourceLocationEntryCount() &&
                                   (std::ranges::equal(trees, discovered) ||
                                    comp->matchesCurrentInputSyntax(discovered));
    if (useIndexedSources) {
        currentSources.reserve(indexedSources->paths.size());
        for (const auto& path : indexedSources->paths)
            addSource(path);
    }
    else {
        if (ctx)
            ctx->checkpoint("before scanning full-design diagnostic sources");
        for (auto id : analysis.inputSourceBuffers())
            addSource(sm.getFullPath(id));
    }
    // A full design can route thousands of physical URIs. Resolve open aliases
    // by path once, preserving exact URI precedence and the open-set order.
    std::map<std::string, URI, std::less<>> openAliases;
    for (const auto& uri : m_openDocs) {
        auto doc = docs.find(uri);
        if (doc != docs.end())
            openAliases.try_emplace(sm.getFullPath(doc->second->getBuffer()).generic_string(), uri);
    }
    const auto aliasRevision = m_snapshotRevision;
    const auto aliasSourceEntries = sm.getSourceLocationEntryCount();
    std::function<URI(const URI&)> previousResolver;
    previousResolver = diagClient->exchangeUriResolver([&](const URI& physical) {
        if (m_openDocs.contains(physical))
            return physical;
        if (aliasRevision != m_snapshotRevision ||
            aliasSourceEntries != sm.getSourceLocationEntryCount())
            return previousResolver ? previousResolver(physical) : physical;
        auto alias = openAliases.find(physical.getPath());
        return alias == openAliases.end() ? physical : alias->second;
    });
    const auto restoreResolver = ScopeGuard(
        [&] { diagClient->exchangeUriResolver(std::move(previousResolver)); });
    const auto clearSource = [&](const URI& uri) {
        const bool publishNewEmpty = m_openDocs.contains(uri) ||
                                     openAliases.contains(uri.getPath()) ||
                                     (priorityUri && *priorityUri == uri);
        diagClient->clear(uri, publishNewEmpty);
    };
    for (const auto& uri : currentSources)
        clearSource(uri);
    clearSource(URI::fromFile("<command-line>"));
    for (const auto& uri : m_buildSourceUris)
        if (!currentSources.contains(uri))
            clearSource(uri);
    std::vector<std::pair<URI, std::shared_ptr<SlangDoc>>> currentDocuments;
    for (const auto& [uri, doc] : docs) {
        const auto physical = URI::fromFile(sm.getFullPath(doc->getBuffer()));
        const bool current = currentSources.contains(physical);
        if (current)
            currentDocuments.emplace_back(uri, doc);
        if (uri != physical && (current || m_buildSourceUris.contains(physical)))
            clearSource(uri);
    }
    const auto* modelSources = analysis.compilation.getSourceManager();
    std::optional<DiagnosticEngine> independentEngine;
    // A retained model can append private locations during elaboration,
    // for example the syntax of a command-line hierarchical parameter override.
    if (modelSources && modelSources != &sm) {
        const auto entries = modelSources->getSourceLocationEntryCount();
        if (entries) {
            const BufferID last{uint32_t(entries - 1), ""};
            if (!modelSources->sharesRetainedSourcePrefix(sm, std::span(&last, 1))) {
                struct Forwarder final : DiagnosticClient {
                    explicit Forwarder(ServerDiagClient& target) : target(target) {}
                    void report(const ReportedDiagnostic& diag) override {
                        target.reportWithEngine(diag, *engine);
                    }
                    ServerDiagClient& target;
                };
                independentEngine.emplace(*modelSources, diagEngine);
                independentEngine->addClient(std::make_shared<Forwarder>(*diagClient));
            }
        }
    }
    diagEngine.setMappingsFromPragmas();
    if (independentEngine)
        independentEngine->setMappingsFromPragmas();
    auto& fullEngine = independentEngine ? *independentEngine : diagEngine;
    std::shared_ptr<NativeDiagnosticSnapshot> publication;
    // Method certification reuses raw diagnostic routes in the editor namespace.
    const auto canCapturePublication = [&] {
        if (independentEngine || !m_config.experimentalMethodBodyCertification.value() ||
            !m_config.experimentalMethodBodyQueries.value() ||
            !m_config.experimentalMethodBodyDiagnostics.value())
            return false;
        try {
            return diagEngine.captureSettings().errorLimit == 0;
        }
        catch (const std::runtime_error&) {
            // Full publication retains policies that a local snapshot cannot carry.
            return false;
        }
    };
    if (canCapturePublication()) {
        publication = std::make_shared<NativeDiagnosticSnapshot>();
        publication->owner = design.retainCompilation();
        publication->context = m_snapshotOwner;
        publication->config = rfl::json::write(m_config);
    }
    const auto issueFullDesign = [&](const std::function<void(size_t, const Diagnostic&)>& issue) {
        requireCurrentModel();
        for (const auto& tree : trees) {
            for (const auto& diagnostic : tree->diagnostics()) {
                if (issue)
                    issue(0, diagnostic);
                else
                    fullEngine.issue(diagnostic);
            }
        }
        return analysis.issueDiagnosticsTo(fullEngine, ctx ? *ctx : lsp::RequestContext{}, issue);
    };
    if (!publication) {
        issueFullDesign({});
    }
    else {
        struct Capture {
            const Diagnostic& diagnostic;
            NativeDiagnosticSnapshot::Rendered& rendered;
        };
        const Capture* active = nullptr;
        if (ctx)
            ctx->checkpoint("before installing native diagnostic route observers");
        std::unordered_map<URI, size_t> bucketIndices;
        const auto route = [&](const URI& uri, std::optional<size_t> bucket, size_t index) {
            auto& rendered = active->rendered;
            if (!rendered.key) {
                auto loc = sm.getFullyExpandedLoc(active->diagnostic.location);
                auto position = toPosition(loc, sm);
                rendered.key.emplace(sm.getFullPath(loc.buffer()).string(), position.line,
                                     position.character, active->diagnostic.code);
            }
            rendered.values.push_back({uri, index, bucket});
        };
        const auto detached = [&](const URI& uri, lsp::Diagnostic value) {
            const auto index = publication->detached.size();
            publication->detached.push_back(std::move(value));
            route(uri, std::nullopt, index);
        };
        ServerDiagClient::PhysicalReportObserver previousPhysical;
        ServerDiagClient::NativeRouteObserver previousNative;
        bool physicalInstalled = false;
        bool nativeInstalled = false;
        const auto restoreObserver = ScopeGuard([&] {
            if (nativeInstalled)
                diagClient->exchangeNativeRouteObserver(std::move(previousNative));
            if (physicalInstalled)
                diagClient->exchangePhysicalReportObserver(std::move(previousPhysical));
        });
        previousPhysical = diagClient->exchangePhysicalReportObserver({});
        physicalInstalled = true;
        if (previousPhysical)
            diagClient->exchangePhysicalReportObserver([&](const URI& uri, lsp::Diagnostic value) {
                if (!active)
                    previousPhysical(uri, std::move(value));
            });
        previousNative = diagClient->exchangeNativeRouteObserver(
            [&](const URI& uri, const URI& routed, size_t slot,
                std::optional<lsp::Diagnostic> original) {
                if (!active) {
                    if (previousNative)
                        previousNative(uri, routed, slot, std::move(original));
                    return;
                }
                if (original)
                    detached(uri, std::move(*original));
                else {
                    auto position = bucketIndices.try_emplace(routed, bucketIndices.size()).first;
                    route(uri, position->second, slot);
                }
            });
        nativeInstalled = true;
        // One observer handles the entire pass, but only collects values
        // emitted by the active issue call. Cancellation restores the pair.
        // The owner keeps its finalized semantic diagnostics in this order.
        // Take the coalesced driver diagnostics directly from the publishing pass.
        publication->driverDiagnostics = issueFullDesign([&](size_t phase, const Diagnostic& diagnostic) {
            if (ctx)
                ctx->checkpoint("native diagnostic route capture");
            if (phase == 0)
                publication->parseDiagnostics.push_back(diagnostic);
            const Capture capture{diagnostic, publication->rendered[phase].emplace_back()};
            active = &capture;
            const auto reset = ScopeGuard([&] { active = nullptr; });
            fullEngine.issue(diagnostic);
        });
        requireCurrentModel();
        publication->buckets.resize(bucketIndices.size());
        for (const auto& [uri, index] : bucketIndices)
            publication->buckets[index] = diagClient->sealRendered(uri);
        if (!bucketIndices.empty())
            UvmPhaseTrace().mark("native-diagnostic-route-values-shared");
    }
    for (const auto& [uri, doc] : currentDocuments) {
        issueExplicitContextDiagnostics(uri);
        diagClient->setVersion(uri, doc->getVersion());
    }
    if (ctx)
        ctx->throwIfCancelled("before publishing full-design diagnostics");
    // Commit routes, results and editor versions only for the selected model.
    requireCurrentModel();
    cwdPhase.finish();
    update.commit();
    if (useIndexedSources)
        indexedSources->publishedModel = comp->m_analysis;
    m_certifiedLocalPublication.reset();
    m_buildSourceUris = std::move(currentSources);
    if (priorityUri)
        diagClient->pushDiags(*priorityUri);
    else
        diagClient->pushDiags();
    // Generation zero is reserved for an unpublished full-design result.
    if (!m_diagnosticGeneration)
        ++m_diagnosticGeneration;
    m_fullDiagnosticGeneration = m_diagnosticGeneration;
    m_fullDiagnosticModel = analysis.weak_from_this();
    comp->m_localDiagnosticsSinceFullModel = false;
    if (publication)
        publication->generation = m_fullDiagnosticGeneration;
    m_nativeDiagnosticSnapshot = std::move(publication);
    UvmPhaseTrace().mark(m_nativeDiagnosticSnapshot ? "native-diagnostic-routes-captured"
                                                    : "native-diagnostic-routes-disabled");
}

void ServerDriver::publishCertifiedLocalDiagnostics(const URI& uri, bool deferTransport) {
    if (comp)
        comp->m_localDiagnosticsSinceFullModel = true;
    m_certifiedLocalPublication.reset();
    if (deferTransport)
        m_certifiedLocalPublication.emplace(CertifiedLocalPublication{
            uri, m_snapshotRevision, m_diagnosticGeneration, m_indexer.getRevision(), {}});
    else
        diagClient->pushDiags(uri);
}

void ServerDriver::publishCertifiedLocalInactiveRegions(const URI& uri,
                                                        std::vector<lsp::Range> regions,
                                                        bool deferTransport) {
    if (deferTransport && m_certifiedLocalPublication && m_certifiedLocalPublication->uri == uri)
        m_certifiedLocalPublication->inactiveRegions = std::move(regions);
    else
        client.onTextDocumentInactiveRegions({.uri = uri, .regions = std::move(regions)});
}

void ServerDriver::flushCertifiedLocalDiagnostics() {
    if (!m_certifiedLocalPublication)
        return;
    const auto& ready = m_certifiedLocalPublication;
    if (ready->revision != m_snapshotRevision || ready->generation != m_diagnosticGeneration ||
        ready->indexRevision != m_indexer.getRevision()) {
        // Direct API callers may edit before flushing. Do not relabel old DTOs.
        // A successful replacement pass clears this ticket when it commits;
        // an invalid ticket that survives always needs fresh publication work.
        m_pendingIncludedDiagnostics.try_emplace(ready->uri, m_diagnosticGeneration);
        m_certifiedLocalPublication.reset();
        return;
    }
    diagClient->pushDiags(ready->uri);
    if (ready->inactiveRegions)
        client.onTextDocumentInactiveRegions(
            {.uri = ready->uri, .regions = std::move(*ready->inactiveRegions)});
    m_certifiedLocalPublication.reset();
}

void ServerDriver::prepareForContextRetirement(bool releaseFullAnalysisCaches) {
    m_scopedQueryView.reset();
    // Mutable syntax checkpoints are not transferred into the replacement
    // namespace. Drop this cache's ownership before constructing its candidate;
    // existing syntax/semantic consumers retain only the trees they still use.
    m_syntaxPrefix.reset();
    m_frozenBoundaryMacros.reset();
    discardPendingSyntaxPrefix();
    m_syntaxPrefixBase.reset();
    m_syntaxPrefixBytes = m_syntaxPrefixRoots = 0;
    m_syntaxDeclinedInputs.clear();
    m_syntaxDeclinedRoots = 0;
    // A stale-input refusal survives a cancelled replacement until a fresh
    // driver commits. Clearing caches must never make that old context usable.
    if (m_frozenSources)
        m_frozenSources->clear("context retirement");
    m_frozenPlanner.clear();
    completions.invalidateParsedLibraryCache();
    for (auto& [uri, doc] : docs)
        doc->releaseSemanticCaches();
    for (auto& doc : m_configuredUnits)
        doc->releaseSemanticCaches();
    if (releaseFullAnalysisCaches && isCooperativeAnalysisEnabled() && comp) {
        // Publication routes can point into the manager and only weakly own its root.
        m_nativeDiagnosticSnapshot.reset();
        const bool released = comp->releaseUnsharedModel();
        UvmPhaseTrace().mark(released ? "replacement-model-released"
                                      : "replacement-model-retained");
    }
}

void ServerDriver::copyOpenDocumentsFrom(const ServerDriver* oldDriver,
                                         bool deferConfiguredDiagnostics) {
    if (!oldDriver)
        return;

    m_deferredSaveIndexes = oldDriver->m_deferredSaveIndexes;
    m_includeSelections = oldDriver->m_includeSelections;
    if (m_stagedRetirement)
        m_buildSourceUris = oldDriver->m_buildSourceUris;
    completions.resolveEdits = oldDriver->completions.resolveEdits;
    const bool handoff = (m_stagedRetirement || oldDriver->m_preserveTrustedUvm) &&
                         diagClient->inheritPublications(*oldDriver->diagClient,
                                                         m_stagedRetirement);
    if (!handoff && !m_stagedRetirement)
        oldDriver->diagClient->clearAndPush();
    for (const auto& uri : oldDriver->m_openDocs) {
        auto docIt = oldDriver->docs.find(uri);
        if (docIt == oldDriver->docs.end() && !oldDriver->m_deferredEditorTexts.contains(uri) &&
            !oldDriver->m_fixedScopeEditorTexts.contains(uri)) {
            ERROR("Open Doc {} not found in old driver", uri.getPath());
            continue;
        }

        // openDocument expects no \0
        auto text = oldDriver->editorText(uri);
        text.remove_suffix(1);
        openDocument(uri, text, oldDriver->editorVersion(uri), deferConfiguredDiagnostics);
        if (docIt != oldDriver->docs.end() && !oldDriver->m_deferredEditorTexts.contains(uri) &&
            !oldDriver->m_fixedScopeEditorTexts.contains(uri))
            docs.at(uri)->inheritCompletionTextIdentity(*docIt->second);
    }
    if (handoff && !m_stagedRetirement)
        diagClient->completePublicationHandoff(*oldDriver->diagClient);
}

std::unique_ptr<ServerDriver> ServerDriver::isolateFixedProviderSources(
    std::unique_ptr<ServerDriver> prepared, const std::vector<std::string>& buildfiles,
    std::optional<std::string_view> workspaceFolder, const ServerDriver* editorOverlays,
    bool requireValidConfig, const lsp::RequestContext* retirementContext) {
    const auto* imports = prepared->options.get<TrustedUvmImport>();
    if (!imports || !imports->library ||
        imports->library->sourceOwner != prepared->driver.getSourceOwner())
        return prepared;

    // Stop the provider namespace before accepting editor generations. The
    // consumer borrows the completed semantic library and cached syntax prefix;
    // neither provider binding nor its SourceManager is modified or rebuilt.
    // Keep editor overlays separate from the temporary library bootstrap driver.
    prepared->diagClient->disableDestructorPublication();
    auto consumer = std::make_unique<ServerDriver>(prepared->m_indexer, prepared->client,
                                                   prepared->m_config, buildfiles, workspaceFolder,
                                                   requireValidConfig, prepared.get(),
                                                   retirementContext, true, editorOverlays, true);
    if (requireValidConfig && !consumer->m_configLoaded)
        return nullptr;
    // This is one logical initialization. Borrowing its just-prepared in-memory
    // prefix is not a project-cache hit on a later server start.
    consumer->m_uvmProjectCacheHit = prepared->m_uvmProjectCacheHit;
    consumer->m_finishScopeHierarchyFromModel = prepared->m_finishScopeHierarchyFromModel;
    return consumer;
}

std::unique_ptr<ServerDriver> ServerDriver::createForExplore(
    Indexer& indexer, SlangLspClient& client, const Config& config,
    std::optional<std::string_view> workspaceFolder, const ServerDriver* oldDriver,
    bool requireValidConfig, bool deferOpenDiagnostics,
    const lsp::RequestContext* retirementContext) {
    UvmPhaseTrace phases(deferOpenDiagnostics && config.experimentalUvmPrefixCache.value());
    auto newDriver = std::make_unique<ServerDriver>(indexer, client, config,
                                                    std::vector<std::string>{}, workspaceFolder,
                                                    requireValidConfig, oldDriver,
                                                    retirementContext);
    phases.mark("retirement-construct");
    if (requireValidConfig && !newDriver->m_configLoaded)
        return nullptr;
    newDriver = isolateFixedProviderSources(std::move(newDriver), {}, workspaceFolder, oldDriver,
                                            requireValidConfig, retirementContext);
    if (!newDriver)
        return nullptr;
    newDriver->copyOpenDocumentsFrom(oldDriver, deferOpenDiagnostics);
    phases.mark("retirement-copy-open");
    return newDriver;
}

std::unique_ptr<ServerDriver> ServerDriver::createFromFileLists(
    Indexer& indexer, SlangLspClient& client, const Config& config,
    std::vector<std::string> buildfiles, std::optional<std::string_view> workspaceFolder,
    const ServerDriver* oldDriver, bool requireValidConfig, bool deferOpenDiagnostics,
    const lsp::RequestContext* retirementContext) {
    UvmPhaseTrace phases;
    std::unique_ptr<ServerDriver> newDriver;
    // Initialization may already have prepared the same fixed libraries. Avoid
    // building them twice when the client selects that configured filelist. Later
    // explicit reloads retain their manual-rebuild semantics.
    if (oldDriver && !oldDriver->comp && oldDriver->m_openDocs.empty() &&
        oldDriver->m_configLoaded && config.experimentalCooperativeAnalysis.value() &&
        (oldDriver->m_trustedScopes || oldDriver->m_trustedUvm) && !retirementContext &&
        buildfiles.size() == 1 && config.compilationFilelist.value() &&
        rfl::json::write(config) == rfl::json::write(oldDriver->m_config)) {
        std::error_code error;
        const auto workspace = std::filesystem::path(workspaceFolder.value_or("."));
        const auto oldWorkspace = std::filesystem::path(oldDriver->m_workspacePathPrefix);
        const auto configured = workspace / *config.compilationFilelist.value();
        const auto requested = std::filesystem::path(buildfiles.front()).is_absolute()
                                   ? std::filesystem::path(buildfiles.front())
                                   : workspace / buildfiles.front();
        if (std::filesystem::equivalent(workspace, oldWorkspace, error) && !error &&
            std::filesystem::equivalent(configured, requested, error) && !error) {
            newDriver = std::make_unique<ServerDriver>(indexer, client, config, buildfiles,
                                                       workspaceFolder, true, oldDriver, nullptr,
                                                       true);
            if (!newDriver->m_configLoaded)
                newDriver.reset();
        }
    }
    if (!newDriver)
        newDriver = std::make_unique<ServerDriver>(indexer, client, config, buildfiles,
                                                   workspaceFolder, requireValidConfig, oldDriver,
                                                   retirementContext);
    if (requireValidConfig && !newDriver->m_configLoaded)
        return nullptr;
    newDriver = isolateFixedProviderSources(std::move(newDriver), buildfiles, workspaceFolder,
                                            oldDriver, requireValidConfig, retirementContext);
    if (!newDriver)
        return nullptr;

    std::vector<std::shared_ptr<SlangDoc>> buildDocuments;
    buildDocuments.reserve(newDriver->docs.size());
    for (const auto& entry : newDriver->docs) {
        buildDocuments.push_back(entry.second);
    }

    if (buildDocuments.empty()) {
        newDriver->m_declinedScopePlan.reset();
        if (requireValidConfig)
            return nullptr;
        newDriver->copyOpenDocumentsFrom(oldDriver);
        ERROR("No documents available for compilation");
        return newDriver;
    }

    // The constructor seeded current editor overlays before parsing. Register
    // their versions while still in exploration mode, without binding diagnostics
    // for each document and again for the whole design during retirement.
    if (deferOpenDiagnostics)
        newDriver->copyOpenDocumentsFrom(oldDriver, true);
    phases.mark("retirement-build-inputs");
    traceDriverStorage("inputs-ready", *newDriver, oldDriver);
    newDriver->m_designUsesConfiguredUnits = true;
    const auto& frozen = config.frozenSources.value();
    // A single nested RTL scope can reuse the initial model's projected
    // hierarchy. Whole tops and combined package / RTL owners keep the
    // existing ordering of indexing and semantic preparation.
    const bool projectFrozenSubtree =
        frozen && newDriver->m_uvmEntryPath.empty() && frozen->packages.value().empty() &&
        frozen->modules.value().empty() && frozen->instances.value().size() == 1 &&
        frozen->instances.value().front().find('.') != std::string::npos;
    const bool projectInitialHierarchy =
        newDriver->m_configLoaded && newDriver->isCooperativeAnalysisEnabled() &&
        !retirementContext && !deferOpenDiagnostics && buildfiles.size() == 1 &&
        (!oldDriver || (!oldDriver->comp && oldDriver->m_openDocs.empty())) &&
        (!newDriver->isFrozenSourcesEnabled() || !frozen || frozen->instances.value().empty()) &&
        (!newDriver->options.get<ScopeBodyImport>() || projectFrozenSubtree) &&
        newDriver->options.getOrDefault<ast::CompilationOptions>().errorLimit == 0 &&
        std::ranges::all_of(buildDocuments, [](const auto& doc) {
            return doc->isNativeCompilationUnit();
        });
    newDriver->comp = std::make_unique<ServerCompilation>(
        std::move(buildDocuments), newDriver->options, newDriver->sm, newDriver->client,
        std::nullopt,
        (newDriver->isFrozenSourcesEnabled() || newDriver->isUvmPrefixCacheEnabled()) && oldDriver
            ? oldDriver->comp.get()
            : nullptr,
        retirementContext ? *retirementContext : lsp::RequestContext{},
        config.experimentalCooperativeAnalysis.value(), newDriver->driver.getSourceOwner(),
        projectInitialHierarchy ||
            (retirementContext && config.experimentalCooperativeAnalysis.value()),
        std::move(newDriver->m_declinedScopePlan));

    // The first configured analysis can build the hierarchy after elaboration,
    // when the canonical instances needed by the projected index are available.
    if (projectInitialHierarchy)
        newDriver->comp->prepareUnpublishedDiagnostics({}, true);
    newDriver->configureFrozenInstances(retirementContext ? *retirementContext
                                                          : lsp::RequestContext{});
    if (retirementContext)
        retirementContext->checkpoint("after retirement model");
    phases.mark("retirement-build-model");
    traceDriverStorage("model-ready", *newDriver, oldDriver);
    if (!deferOpenDiagnostics && newDriver->isCooperativeAnalysisEnabled() &&
        !projectInitialHierarchy)
        newDriver->comp->prepareUnpublishedDiagnostics(
            retirementContext ? *retirementContext : lsp::RequestContext{});
    newDriver->finishScopeHierarchy();
    if (!deferOpenDiagnostics) {
        newDriver->diagClient->clear();
        newDriver->copyOpenDocumentsFrom(oldDriver);
        newDriver->publishCompilationDiagnostics();
    }
    phases.mark("retirement-build-diagnostics");
    return newDriver;
}

void ServerDriver::openDocument(const URI& uri, const std::string_view text,
                                std::optional<int> version, bool deferConfiguredDiagnostics) {
    if (version && retainFixedScopeOpen(uri, text, *version))
        return;
    completions.invalidateParsedLibraryCache();
    advanceSnapshotRevision();
    // An explicitly opened package takes precedence over automatic candidate discovery.
    if (m_automaticOwnerRoots.erase(uri))
        ++m_ownerEpoch;
    auto docIter = docs.find(uri);
    // A missing nested preinclude has no BufferID to invalidate. Conservatively
    // rebuild the explicit prelude when an editor supplies any cached failure.
    bool recoveredMissingSource = !comp &&
                                  (!m_config.explorePreincludeFiles.value().empty() ||
                                   hasConfiguredCompilationInputs() || hasSourceContextHints()) &&
                                  sm.isCached(uri.getPath()) && !sm.readSource(uri.getPath());
    bool preincludeReplaced = (isExplorePreinclude(uri) || recoveredMissingSource) &&
                              (docIter == docs.end() || !docIter->second->textMatches(text));
    std::shared_ptr<SlangDoc> doc;
    bool matchesBuildSource = false;
    if (docIter != docs.end() && docIter->second->textMatches(text)) {
        doc = docIter->second;
        matchesBuildSource = m_buildSourceUris.contains(uri);
    }
    else if (docIter == docs.end() && m_buildSourceUris.contains(uri)) {
        doc = SlangDoc::open(*this, uri);
        if (doc && doc->textMatches(text)) {
            matchesBuildSource = true;
            docs[uri] = doc;
        }
        else {
            doc.reset();
        }
    }

    if (!doc) {
        if (docIter != docs.end())
            WARN("Document {} text does not match, updating", uri.getPath());
        doc = SlangDoc::fromText(*this, uri, text);
        docs[uri] = doc;
    }

    if (preincludeReplaced) {
        ++m_ownerEpoch;
        if (recoveredMissingSource)
            m_explorePreincludeTree.reset();
        for (auto& [_, document] : docs)
            document->invalidateSyntax();
    }
    if (recoveredMissingSource)
        for (const auto& unit : m_configuredUnits)
            unit->invalidateSyntax();
    doc->setVersion(version);
    m_openDocs.insert(uri);
    auto physicalUri = URI::fromFile(sm.getFullPath(doc->getBuffer()));
    if (comp && !matchesBuildSource && m_buildSourceUris.contains(physicalUri)) {
        ++m_diagnosticGeneration;
        comp->invalidate();
        m_fullDiagnosticGeneration = 0;
        invalidateAnalysesAndRefreshClient();
    }
    if (!m_openDocs.contains(physicalUri))
        diagClient->adoptDocumentUri(physicalUri, uri);
    // Protocol callers with an idle diagnostic loop can postpone complete
    // filelist diagnostics. Direct callers retain synchronous publication.
    const bool deferred = deferConfiguredDiagnostics && !comp && hasConfiguredCompilationInputs() &&
                          !preincludeReplaced;
    if (deferred) {
        m_pendingIncludedDiagnostics.insert_or_assign(uri, ++m_diagnosticGeneration);
    }
    else if (comp && matchesBuildSource) {
        if (m_fullDiagnosticGeneration && m_fullDiagnosticGeneration == m_diagnosticGeneration &&
            comp->containsCurrentSource(sm.getFullPath(doc->getBuffer()))) {
            // Reuse the complete current publication, with this editor version,
            // including an explicit empty list when the source has no diagnostics.
            auto found = diagClient->renderedDiagnostics().find(uri);
            auto rendered = found == diagClient->renderedDiagnostics().end()
                                ? std::vector<lsp::Diagnostic>{}
                                : found->second.values();
            diagClient->replaceRendered(uri, std::move(rendered));
            diagClient->setVersion(uri, doc->getVersion());
            diagClient->pushDiags(uri);
            publishInactiveRegions(*doc);
        }
        else
            analyzeDocument(*doc);
    }
    else {
        analyzeDocument(*doc);
    }

    // Opening a package can supply context for headers that were already open.
    // Refresh only headers whose selected context actually changes to this root.
    auto tree = doc->getCachedSyntaxTree();
    bool hasPackage = false;
    if (tree) {
        for (const auto& [node, _] : tree->getMetadata().nodeMeta) {
            if (node->kind == syntax::SyntaxKind::PackageDeclaration) {
                hasPackage = true;
                break;
            }
        }
    }
    if (hasPackage) {
        for (const auto& openUri : m_openDocs) {
            if (openUri == uri)
                continue;
            auto openDoc = docs.find(openUri);
            if (openDoc == docs.end())
                continue;
            auto previous = openDoc->second->getCachedAnalysisTree();
            auto context = getIncludeContext(openUri, previous.get());
            if (context && context->tree != previous &&
                sm.getFullPath(context->tree->getSourceBufferIds().front()) ==
                    sm.getFullPath(doc->getBuffer())) {
                if (deferred)
                    m_pendingIncludedDiagnostics.insert_or_assign(openUri, m_diagnosticGeneration);
                else
                    analyzeDocument(*openDoc->second);
            }
        }
    }

    // Track this as an open document
    if (preincludeReplaced)
        refreshOpenIncludeContexts();
}

std::shared_ptr<SlangDoc> ServerDriver::getDocument(const URI& uri) {
    if (auto doc = tryGetDocument(uri))
        return doc;
    throw lsp::RequestFailed(fmt::format("Cannot read document {}", uri.getPath()));
}

std::shared_ptr<SlangDoc> ServerDriver::tryGetDocument(const URI& uri) {
    auto it = docs.find(uri);
    if (it != docs.end())
        return it->second;

    auto doc = SlangDoc::open(*this, uri);
    if (doc) {
        docs[uri] = doc;
    }
    return doc;
}

bool ServerDriver::isDocumentOpen(const URI& uri) {
    return m_openDocs.find(uri) != m_openDocs.end();
}

std::string_view ServerDriver::editorText(const URI& uri) const {
    if (auto pending = m_deferredEditorTexts.find(uri); pending != m_deferredEditorTexts.end())
        return {pending->second.text.data(), pending->second.text.size()};
    if (auto fixed = m_fixedScopeEditorTexts.find(uri); fixed != m_fixedScopeEditorTexts.end())
        return {fixed->second.text.data(), fixed->second.text.size()};
    return docs.at(uri)->getText();
}

std::optional<int> ServerDriver::editorVersion(const URI& uri) const {
    if (auto pending = m_deferredEditorTexts.find(uri); pending != m_deferredEditorTexts.end())
        return pending->second.version;
    if (auto fixed = m_fixedScopeEditorTexts.find(uri); fixed != m_fixedScopeEditorTexts.end())
        return fixed->second.version;
    return docs.at(uri)->getVersion();
}

size_t ServerDriver::deferredEditorBytes() const {
    size_t total = 0;
    for (const auto& [_, value] : m_deferredEditorTexts)
        total += value.text.capacity();
    return total;
}

void ServerDriver::retainFixedScopeText(SlangDoc& doc, SmallVector<char> text, int version) {
    const auto& uri = doc.getURI();
    m_deferredEditorTexts.erase(uri);
    m_deferredSaveIndexes.erase(uri);
    if (std::string_view(text.data(), text.size()) == doc.getText()) {
        m_fixedScopeEditorTexts.erase(uri);
        doc.setVersion(version);
        diagClient->suppressPublication(uri, false);
        diagClient->setVersion(uri, version);
        diagClient->pushDiags(uri);
        return;
    }
    m_fixedScopeEditorTexts.insert_or_assign(uri, DeferredEditorText{std::move(text), version});
    diagClient->suppressPublication(uri, true);
}

bool ServerDriver::isFixedSemanticSource(const std::filesystem::path& path) const {
    return isTrustedScopeSource(path) ||
           (m_trustedUvm && m_trustedUvm->files.contains(path.lexically_normal().generic_string()));
}

bool ServerDriver::retainFixedScopeOpen(const URI& uri, std::string_view text, int version) {
    if (!m_trustedScopes && !m_trustedUvm)
        return false;
    if (auto found = docs.find(uri); found != docs.end()) {
        if (!isFixedSemanticSource(sm.getFullPath(found->second->getBuffer())))
            return false;
    }
    else if (!isFixedSemanticSource(uri.getPath())) {
        std::error_code error;
        auto physical = std::filesystem::weakly_canonical(uri.getPath(), error);
        if (error || !isFixedSemanticSource(physical))
            return false;
    }
    auto doc = tryGetDocument(uri);
    if (!doc || (doc->textMatches(text) && !m_fixedScopeEditorTexts.contains(uri)))
        return false;
    m_openDocs.insert(uri);
    SmallVector<char> bytes(text.begin(), text.end());
    if (bytes.empty() || bytes.back() != '\0')
        bytes.push_back('\0');
    retainFixedScopeText(*doc, std::move(bytes), version);
    return true;
}

bool ServerDriver::retainFixedScopeChanges(const lsp::DidChangeTextDocumentParams& params) {
    const auto& uri = params.textDocument.uri;
    if ((!m_trustedScopes && !m_trustedUvm) || !m_openDocs.contains(uri))
        return false;
    auto found = docs.find(uri);
    if (found == docs.end() || !isFixedSemanticSource(sm.getFullPath(found->second->getBuffer())))
        return false;
    if (params.contentChanges.empty())
        return true;
    auto next = applyDocumentChanges(editorText(uri), params.contentChanges,
                                     client.capabilities.utf8Positions);
    retainFixedScopeText(*found->second, std::move(next), params.textDocument.version);
    return true;
}

bool ServerDriver::retainFixedScopeSave(const lsp::DidSaveTextDocumentParams& params) {
    if (!m_trustedScopes && !m_trustedUvm)
        return false;
    const auto& uri = params.textDocument.uri;
    auto found = docs.find(uri);
    if (!m_openDocs.contains(uri) || found == docs.end() ||
        !isFixedSemanticSource(sm.getFullPath(found->second->getBuffer())))
        return false;
    if (params.text)
        retainFixedScopeOpen(uri, *params.text, editorVersion(uri).value_or(0));
    return true;
}

void ServerDriver::requireFixedScopeQueryCoordinates(const URI& uri) const {
    if (m_fixedScopeEditorTexts.contains(uri))
        throw lsp::RequestFailed("Fixed scope source was edited; run slang.rebuildScopeLibrary "
                                 "to query the current text: " + std::string(uri.getPath()));
}

void ServerDriver::deferDocumentOpen(const lsp::DidOpenTextDocumentParams& params) {
    const auto& document = params.textDocument;
    SmallVector<char> text;
    text.append(document.text.begin(), document.text.end());
    if (text.empty() || text.back() != '\0')
        text.push_back('\0');
    const bool alreadyOpen = m_openDocs.contains(document.uri);
    m_openDocs.insert(document.uri);
    auto rollback = ScopeGuard([&] {
        if (!alreadyOpen)
            m_openDocs.erase(document.uri);
    });
    m_deferredEditorTexts.insert_or_assign(document.uri,
                                           DeferredEditorText{std::move(text), document.version});
    rollback.release();
    advanceSnapshotRevision();
    ++m_diagnosticGeneration;
    m_certifiedLocalPublication.reset();
}

void ServerDriver::deferDocumentSave(const lsp::DidSaveTextDocumentParams& params) {
    const auto& uri = params.textDocument.uri;
    if (!m_openDocs.contains(uri))
        return;
    // A save can repair a missed change notification. Keep its text even while
    // the configured model cannot be rebuilt; saving itself has no new version.
    if (params.text) {
        deferDocumentOpen({.textDocument = {.uri = uri,
                                            .languageId = "systemverilog",
                                            .version = editorVersion(uri).value_or(0),
                                            .text = *params.text}});
    }
    m_deferredSaveIndexes.insert(uri);
}

void ServerDriver::flushDeferredSaveIndexes(const lsp::RequestContext& ctx) {
    while (!m_deferredSaveIndexes.empty()) {
        ctx.checkpoint("before deferred saved document indexing");
        auto uri = *m_deferredSaveIndexes.begin();
        auto doc = getDocument(uri);
        if (doc)
            updateSavedDocumentIndex(*doc, ctx);
        m_deferredSaveIndexes.erase(uri);
    }
}

void ServerDriver::deferDocumentChanges(const lsp::DidChangeTextDocumentParams& params) {
    const auto& uri = params.textDocument.uri;
    if (!m_openDocs.contains(uri) || (!docs.contains(uri) && !m_deferredEditorTexts.contains(uri)))
        throw std::runtime_error("Cannot defer edits for an unopened document");
    if (auto previous = editorVersion(uri); previous && params.textDocument.version <= *previous)
        throw std::runtime_error("Deferred editor version must advance");
    auto next = applyDocumentChanges(editorText(uri), params.contentChanges,
                                     client.capabilities.utf8Positions);
    m_deferredEditorTexts.insert_or_assign(uri, DeferredEditorText{std::move(next),
                                                                   params.textDocument.version});
    advanceSnapshotRevision();
    ++m_diagnosticGeneration;
    m_certifiedLocalPublication.reset();
}

void ServerDriver::onDocDidChange(const lsp::DidChangeTextDocumentParams& params,
                                  const lsp::RequestContext& ctx,
                                  DocumentEditTransaction* transaction) {
    // Protocol dispatch already handles fixed edits before it creates a
    // transaction or asks the method overlay to certify the change.
    if (!transaction && retainFixedScopeChanges(params))
        return;
    advanceSnapshotRevision();
    auto doc = getDocument(params.textDocument.uri);
    if (!doc) {
        ctx.error("Document {} not found", params.textDocument.uri.getPath());
        return;
    }

    ++m_diagnosticGeneration;
    auto changedPath = sm.getFullPath(doc->getBuffer());
    // Remember old ownership before replacing the owner's tree. In particular, a
    // removed include must clear diagnostics in its still-open header.
    for (const auto& uri : m_openDocs) {
        if (uri == doc->getURI())
            continue;
        auto openDoc = docs.find(uri);
        if (openDoc == docs.end())
            continue;
        auto tree = openDoc->second->getCachedAnalysisTree();
        if (tree && sm.getFullPath(tree->getSourceBufferIds().front()) == changedPath)
            m_pendingIncludedDiagnostics.insert_or_assign(uri, m_diagnosticGeneration);
    }

    ++m_ownerEpoch;
    doc->onChange(params.contentChanges,
                  transaction ? transaction->preparedBuffer(doc->getBuffer()) : nullptr);
    doc->setVersion(params.textDocument.version);
    if (comp) {
        comp->invalidate();
        // A query can rebuild semantic state without publishing a full diagnostic
        // pass. That newer compilation must not authenticate an older saved pass.
        m_fullDiagnosticGeneration = 0;
        invalidateAnalysesAndRefreshClient();
    }
    bool preincludeChanged = isExplorePreinclude(doc->getURI());
    if (preincludeChanged) {
        // A nested file can enter or leave the preinclude graph. Invalidate even
        // exempt macro documents, whose old trees might not contain the changed file.
        for (auto& [_, document] : docs)
            document->invalidateSyntax();
        for (const auto& uri : m_openDocs)
            if (uri != doc->getURI())
                m_pendingIncludedDiagnostics.insert_or_assign(uri, m_diagnosticGeneration);
    }
    // A changed sibling include can invalidate another open header's package
    // analysis even though neither document is the package root. Keep standalone
    // RTL diagnostic publication on its existing save-triggered path. Semantic
    // queries use the lazily refreshed full-design context, including unsaved text.
    for (const auto& uri : m_openDocs) {
        auto openDoc = docs.find(uri);
        if (uri == doc->getURI() || openDoc == docs.end() || openDoc->second->hasAnalysis())
            continue;
        auto previous = openDoc->second->getCachedAnalysisTree();
        if (previous && (preincludeChanged || hasConfiguredCompilationInputs() ||
                         m_explicitContexts.contains(uri) ||
                         sm.getFullPath(previous->getSourceBufferIds().front()) !=
                             sm.getFullPath(openDoc->second->getBuffer())))
            m_pendingIncludedDiagnostics.insert_or_assign(uri, m_diagnosticGeneration);
    }
    // Give the directly edited document the newest work generation. It leads the
    // eventual batch, preserving producer-before-sibling diagnostic reuse.
    m_pendingIncludedDiagnostics.insert_or_assign(doc->getURI(), ++m_diagnosticGeneration);
}

void ServerDriver::runPendingDiagnostics(const lsp::RequestContext& ctx,
                                         const SequentialDiagnosticInputs* sequential) {
    if (m_pendingIncludedDiagnostics.empty())
        return;
    ctx.throwIfCancelled("before analysis");
    // This batch is scoped to one uninterrupted idle pass; it never crosses edits.
    SemanticDiagnosticBatch batch(m_semanticDiagnosticStatistics);
    auto* diagnosticBatch = comp ? nullptr : &batch;
    std::optional<ServerCompilation::DiagnosticSourceCoverage> coverage;
    DiagnosticSyntaxSources syntaxSources;
    auto coveredByFullDesign = [&](const std::filesystem::path& path, uint64_t generation) {
        if (!comp || generation > m_fullDiagnosticGeneration)
            return false;
        if (comp->hasCurrentModel() && syntaxSources.snapshotRevision == m_snapshotRevision &&
            syntaxSources.indexRevision == getDependencyIndexRevision() &&
            syntaxSources.sourceEntries == sm.getSourceLocationEntryCount() &&
            syntaxSources.publishedModel.lock() == comp->m_analysis)
            return syntaxSources.paths.contains(path);
        if (!coverage && m_pendingIncludedDiagnostics.size() > 1)
            coverage.emplace();
        return coverage ? comp->containsCurrentSource(path, *coverage, ctx)
                        : comp->containsCurrentSource(path);
    };
    struct PendingTarget {
        URI uri;
        uint64_t generation;
        size_t order;
    };
    const auto older = [](const PendingTarget& left, const PendingTarget& right) {
        if (left.generation != right.generation)
            return left.generation < right.generation;
        return left.order > right.order;
    };
    // The map remains authoritative across cancellation. The heap only orders
    // work within this pass and can contain superseded generations.
    SmallVector<PendingTarget, 2> queue;
    size_t nextOrder = 0;
    queue.reserve(m_pendingIncludedDiagnostics.size());
    for (const auto& [uri, generation] : m_pendingIncludedDiagnostics)
        queue.push_back({uri, generation, nextOrder++});
    std::make_heap(queue.begin(), queue.end(), older);
    while (!queue.empty()) {
        ctx.checkpoint("before analysis");
        std::pop_heap(queue.begin(), queue.end(), older);
        auto [uri, generation, order] = std::move(queue.back());
        queue.pop_back();
        const auto current = m_pendingIncludedDiagnostics.find(uri);
        if (current == m_pendingIncludedDiagnostics.end() || current->second != generation)
            continue;
        auto found = docs.find(uri);
        if (found == docs.end()) {
            m_pendingIncludedDiagnostics.erase(current);
            continue;
        }
        auto doc = found->second;
        auto changedPath = sm.getFullPath(doc->getBuffer());
        if (m_openDocs.contains(uri)) {
            // Closed owners can be visited first for include discovery, but
            // only the first open target can consume the captured analysis.
            const auto* captured = std::exchange(sequential, nullptr);
            if (coveredByFullDesign(changedPath, generation))
                publishInactiveRegions(*doc, ctx);
            else {
                const DocumentAnalysisInputs* inputs = nullptr;
                if (captured && captured->graph && captured->document == doc.get() &&
                    captured->snapshotRevision == m_snapshotRevision &&
                    captured->ownerEpoch == m_ownerEpoch &&
                    captured->sourceEntries == sm.getSourceLocationEntryCount() &&
                    captured->graph->indexRevision == getDependencyIndexRevision() &&
                    std::ranges::all_of(captured->graph->trees, [&](const auto& tree) {
                        return hasValidBuffers(sm, tree);
                    })) {
                    inputs = captured->graph.get();
                }
                auto* sources = m_designUsesConfiguredUnits &&
                                        (m_pendingIncludedDiagnostics.size() > 1 ||
                                         syntaxSources.snapshotRevision)
                                    ? &syntaxSources
                                    : nullptr;
                analyzeDocument(*doc, ctx, diagnosticBatch, inputs, sources);
            }
        }
        else {
            // Closing an edited owner cannot lose discovery of newly included open
            // headers. Parse its retained context, but never publish closed-file diagnostics.
            doc->getSyntaxTree();
        }
        ctx.throwIfCancelled("before discovering included header contexts");

        auto tree = doc->getCachedSyntaxTree();
        bool hasPackage = false;
        if (tree) {
            for (const auto& [node, _] : tree->getMetadata().nodeMeta) {
                if (node->kind == syntax::SyntaxKind::PackageDeclaration) {
                    hasPackage = true;
                    break;
                }
            }
        }
        if (hasPackage) {
            for (const auto& openUri : m_openDocs) {
                if (openUri == uri)
                    continue;
                auto openDoc = docs.find(openUri);
                if (openDoc == docs.end())
                    continue;
                auto previous = openDoc->second->getCachedAnalysisTree();
                auto context = getIncludeContext(openUri, previous.get(), ctx);
                if (context &&
                    sm.getFullPath(context->tree->getSourceBufferIds().front()) == changedPath) {
                    auto [pending, inserted] = m_pendingIncludedDiagnostics.try_emplace(openUri,
                                                                                        generation);
                    if (inserted || pending->second < generation) {
                        pending->second = generation;
                        queue.push_back({openUri, generation, nextOrder++});
                        std::push_heap(queue.begin(), queue.end(), older);
                    }
                }
            }
        }
        ctx.throwIfCancelled("before completing diagnostic generation");
        auto pending = m_pendingIncludedDiagnostics.find(uri);
        if (pending != m_pendingIncludedDiagnostics.end() && pending->second == generation)
            m_pendingIncludedDiagnostics.erase(pending);
    }
}

void ServerDriver::closeDocument(const URI& uri) {
    completions.invalidateParsedLibraryCache();
    advanceSnapshotRevision();
    // Closing returns authority to disk even if a replacement cannot currently
    // load its configuration. Never replay discarded editor text on a retry.
    m_deferredEditorTexts.erase(uri);
    if (m_fixedScopeEditorTexts.erase(uri))
        diagClient->suppressPublication(uri, false);
    if (isExplorePreinclude(uri))
        m_publishedPreincludeRevision.reset();
    // Remove from open docs set
    m_openDocs.erase(uri);
    // Retain pending owner discovery; idle work skips publication for closed documents.
    if (auto it = docs.find(uri); it != docs.end())
        it->second->setVersion(std::nullopt);
    diagClient->setVersion(uri, std::nullopt);
    if (!comp) {
        diagClient->clear(uri);
    }
}

void ServerDriver::reloadDocument(const URI& uri) {
    advanceSnapshotRevision();
    // Only reload if this is an open document
    if (m_openDocs.find(uri) == m_openDocs.end()) {
        return;
    }

    auto doc = getDocument(uri);
    if (!doc) {
        WARN("Document {} not found for reload", uri.getPath());
        return;
    }

    if (!doc->reloadBuffer()) {
        return;
    }

    INFO("Reloaded document {} from disk", uri.getPath());

    // Update the document (reparse and issue diagnostics)
    analyzeDocument(*doc);
}

void ServerDriver::onWorkspaceDidChangeWatchedFiles(
    const lsp::DidChangeWatchedFilesParams& params) {
    completions.invalidateParsedLibraryCache();
    advanceSnapshotRevision();
    bool preincludeChanged = false;
    std::vector<std::shared_ptr<SlangDoc>> updatedDocs;
    for (const auto& change : params.changes) {
        preincludeChanged |= isExplorePreinclude(change.uri);
        bool openOverlay = false;
        std::error_code canonicalError;
        auto changedPath = std::filesystem::weakly_canonical(change.uri.getPath(), canonicalError);
        if (isTrustedScopeSource(canonicalError ? std::filesystem::path(change.uri.getPath())
                                                : changedPath) ||
            isTrustedUvmSource(canonicalError ? std::filesystem::path(change.uri.getPath())
                                              : changedPath))
            continue;
        for (const auto& openUri : m_openDocs) {
            auto open = docs.find(openUri);
            if (open != docs.end() && sm.getFullPath(open->second->getBuffer()) == changedPath)
                openOverlay = true;
        }
        if (openOverlay)
            continue;
        if (change.type == lsp::FileChangeType::Changed ||
            change.type == lsp::FileChangeType::Created) {
            auto found = docs.find(change.uri);
            if (found != docs.end()) {
                if (found->second->reloadBuffer())
                    updatedDocs.push_back(found->second);
            }
            else if (sm.isCached(change.uri.getPath())) {
                // Nested include buffers may have no SlangDoc of their own.
                auto buffer = sm.readSource(change.uri.getPath(), nullptr);
                if (buffer) {
                    auto reloaded = sm.reloadBuffer(buffer->id);
                    if (!reloaded)
                        WARN("Unable to reload cached include {}: {}", change.uri.getPath(),
                             reloaded.error().message());
                }
            }
        }
        else if (change.type == lsp::FileChangeType::Deleted) {
            closeDocument(change.uri);
            docs.erase(change.uri);
            m_automaticOwnerRoots.erase(change.uri);
        }
    }
    if (preincludeChanged)
        for (auto& [_, document] : docs)
            document->invalidateSyntax();
    ++m_ownerEpoch;
    // Retain main's closed-document publication behavior, but only after the
    // complete disk batch has been loaded so no analysis sees half an update.
    for (const auto& document : updatedDocs)
        analyzeDocument(*document);
    refreshOpenIncludeContexts();
}

void ServerDriver::invalidateAnalysesAndRefreshClient() {
    m_nativeDiagnosticSnapshot.reset();
    advanceSnapshotRevision();
    for (auto& [_, doc] : docs) {
        doc->invalidateAnalysis();
    }
    client.onWorkspaceCodeLensRefresh(std::monostate{});
    client.onWorkspaceInlayHintRefresh(std::monostate{});
}

bool ServerDriver::setActiveInstance(std::string_view hierPath, const lsp::RequestContext& ctx) {
    if (!comp) {
        return false;
    }

    if (!comp->setActiveInstance(std::string(hierPath), ctx)) {
        return false;
    }

    // Selection changes shallow views, not the complete native diagnostic pass.
    // Consumers still prove the exact compilation owner / generation before reuse.
    auto publication = std::move(m_nativeDiagnosticSnapshot);
    invalidateAnalysesAndRefreshClient();
    m_nativeDiagnosticSnapshot = std::move(publication);
    return true;
}

std::optional<ServerDriver::PackageIncludeContext> ServerDriver::getIncludeContext(
    const URI& uri, const syntax::SyntaxTree* previous, const lsp::RequestContext& ctx) {
    UvmPhaseTrace phases;
    ctx.checkpoint("before include owner resolution");
    auto target = docs.find(uri);
    if (target == docs.end())
        return std::nullopt;
    const auto targetDoc = target->second;
    const auto targetPath = sm.getFullPath(targetDoc->getBuffer());
    bool explicitContext = false;
    auto explicitSelection = getExplicitIncludeContext(uri, explicitContext, ctx);
    phases.mark("owner-explicit-context");
    if (explicitContext)
        return explicitSelection;
    auto findBuffer = [&](const syntax::SyntaxTree& tree) {
        return findPackageInclude(tree, targetPath);
    };

    auto ownerSyntax = [&](const std::shared_ptr<SlangDoc>& owner) {
        ctx.checkpoint("before owner syntax");
        return owner->getSyntaxTree(ctx);
    };

    struct Candidate {
        std::shared_ptr<SlangDoc> doc;
        bool previous;
    };
    std::vector<Candidate> candidates;
    for (const auto& [candidateUri, doc] : docs) {
        ctx.throwIfCancelled("during owner candidate selection");
        if (m_automaticOwnerRoots.contains(candidateUri))
            continue;
        if (sm.getFullPath(doc->getBuffer()) == targetPath)
            continue;
        auto tree = doc->getCachedSyntaxTree();
        if (!tree || !findBuffer(*tree))
            continue;
        bool wasPrevious = previous && sm.getFullPath(previous->getSourceBufferIds().front()) ==
                                           sm.getFullPath(doc->getBuffer());
        candidates.push_back({doc, wasPrevious});
    }
    std::ranges::sort(candidates, [](const Candidate& lhs, const Candidate& rhs) {
        if (lhs.previous != rhs.previous)
            return lhs.previous > rhs.previous;
        return lhs.doc->getPath() < rhs.doc->getPath();
    });
    for (const auto& candidate : candidates) {
        ctx.checkpoint("before known owner syntax");
        // Only reparse a known owner. Its cached includes may have become stale after an edit.
        auto tree = ownerSyntax(candidate.doc);
        if (auto buffer = findBuffer(*tree)) {
            m_ownerDiscovery.insert_or_assign(
                uri, OwnerDiscoveryCache{.indexRevision = m_indexer.getRevision(),
                                         .ownerEpoch = m_ownerEpoch,
                                         .state = OwnerDiscoveryState::Unique,
                                         .root = candidate.doc->getURI()});
            return PackageIncludeContext{std::move(tree), *buffer};
        }
    }

    // Explicit full-design mode retains its configured/build contexts.
    phases.mark("owner-known-candidates");
    if (comp)
        return std::nullopt;

    auto hasStandaloneUnit = [&] {
        auto localTree = targetDoc->getCachedSyntaxTree();
        if (!localTree || !hasValidBuffers(sm, localTree)) {
            auto parseOptions = options;
            DisposableParseRequest request(ctx, isCooperativeAnalysisEnabled());
            request.apply(parseOptions);
            ctx.checkpoint("before standalone owner probe");
            localTree = syntax::SyntaxTree::fromBuffer(
                {.data = targetDoc->getText(), .id = targetDoc->getBuffer()}, sm, parseOptions);
            ctx.checkpoint("after standalone owner probe");
        }
        // Inspect only physical declarations in this buffer. Calling the shared
        // include resolver here would parse owners before checking the budget.
        for (auto* member : localTree->root().as<syntax::CompilationUnitSyntax>().members)
            if (syntax::ModuleDeclarationSyntax::isKind(member->kind) &&
                sm.getFullPath(
                    sm.getFullyExpandedLoc(
                          member->as<syntax::ModuleDeclarationSyntax>().header->name.location())
                        .buffer()) == targetPath)
                return true;
        return false;
    };
    auto revision = m_indexer.getRevision();
    auto cached = m_ownerDiscovery.find(uri);
    auto previousDiscovery = cached == m_ownerDiscovery.end() ? std::optional<OwnerDiscoveryCache>{}
                                                              : std::optional{cached->second};
    if (cached != m_ownerDiscovery.end() && cached->second.indexRevision == revision &&
        cached->second.ownerEpoch != m_ownerEpoch && cached->second.oneCandidate &&
        cached->second.state == OwnerDiscoveryState::Unique && !hasStandaloneUnit()) {
        // A single indexed candidate can be revalidated directly after text changes,
        // without walking the reverse graph again on every keystroke.
        auto root = docs.find(*cached->second.root);
        if (root != docs.end()) {
            auto tree = ownerSyntax(root->second);
            if (auto buffer = findBuffer(*tree)) {
                cached->second.ownerEpoch = m_ownerEpoch;
                return PackageIncludeContext{std::move(tree), *buffer};
            }
        }
    }
    if (cached != m_ownerDiscovery.end() && cached->second.indexRevision == revision &&
        cached->second.ownerEpoch == m_ownerEpoch) {
        if (cached->second.root) {
            auto root = docs.find(*cached->second.root);
            if (root != docs.end()) {
                auto tree = ownerSyntax(root->second);
                if (auto buffer = findBuffer(*tree))
                    return PackageIncludeContext{std::move(tree), *buffer};
            }
        }
        return std::nullopt;
    }

    OwnerDiscoveryCache discovery{.indexRevision = revision, .ownerEpoch = m_ownerEpoch};
    // Standalone design units already provide their own scope. Never reinterpret RTL
    // or package definitions through an indexed include candidate.
    if (hasStandaloneUnit()) {
        m_ownerDiscovery[uri] = discovery;
        return std::nullopt;
    }

    ++m_ownerDiscoveryAttempts;
    ctx.throwIfCancelled("before indexed owner discovery");
    auto indexed = m_indexer.getPackageOwnerCandidates(targetPath);
    ctx.throwIfCancelled("after indexed owner discovery");
    discovery.indexRevision = indexed.revision;
    if (indexed.limitExceeded) {
        discovery.state = OwnerDiscoveryState::LimitExceeded;
        m_ownerDiscovery[uri] = discovery;
        if (!previousDiscovery || previousDiscovery->indexRevision != indexed.revision ||
            previousDiscovery->state != discovery.state)
            client.showWarning(fmt::format("Package owner discovery limit reached for {}. Open the "
                                           "owning package; semantic diagnostics are deferred.",
                                           uri.getPath()));
        return std::nullopt;
    }

    std::optional<PackageIncludeContext> selected;
    std::optional<URI> selectedUri;
    std::set<std::filesystem::path> validatedRoots;
    for (const auto& path : indexed.paths) {
        ctx.checkpoint("before indexed owner syntax");
        auto rootUri = URI::fromFile(path);
        auto found = docs.find(rootUri);
        bool wasKnown = found != docs.end() && !m_automaticOwnerRoots.contains(rootUri);
        std::error_code ec;
        if (found == docs.end() && !std::filesystem::is_regular_file(path, ec))
            continue;
        std::shared_ptr<SlangDoc> root;
        try {
            root = getDocument(rootUri);
        }
        catch (const std::exception& error) {
            WARN("Unable to load package candidate {}: {}", path.string(), error.what());
            continue;
        }
        if (sm.getFullPath(root->getBuffer()) == targetPath)
            continue;
        if (!wasKnown && !m_openDocs.contains(rootUri) && !m_buildSourceUris.contains(rootUri))
            m_automaticOwnerRoots.insert(rootUri);
        auto tree = ownerSyntax(root);
        if (auto buffer = findBuffer(*tree)) {
            if (wasKnown) {
                m_ownerDiscovery.insert_or_assign(
                    uri, OwnerDiscoveryCache{.indexRevision = revision,
                                             .ownerEpoch = m_ownerEpoch,
                                             .state = OwnerDiscoveryState::Unique,
                                             .root = rootUri});
                return PackageIncludeContext{std::move(tree), *buffer};
            }
            auto rootPath = sm.getFullPath(tree->getSourceBufferIds().front());
            if (validatedRoots.insert(rootPath).second && !selected) {
                selected = PackageIncludeContext{std::move(tree), *buffer};
                selectedUri = rootUri;
            }
        }
    }
    // Preserve main's deterministic default and its explicit include picker.
    // Authoritative filelists and source hints still reject ambiguous contexts.
    if (selected) {
        discovery.state = OwnerDiscoveryState::Unique;
        discovery.oneCandidate = indexed.paths.size() == 1;
        discovery.root = selectedUri;
    }
    m_ownerDiscovery[uri] = discovery;
    return discovery.state == OwnerDiscoveryState::Unique ? selected : std::nullopt;
}

bool ServerDriver::isPackageContextDeferred(const URI& uri) const {
    if (hasExplicitContextError(uri))
        return true;
    auto found = m_ownerDiscovery.find(uri);
    return found != m_ownerDiscovery.end() &&
           (found->second.state == OwnerDiscoveryState::Ambiguous ||
            found->second.state == OwnerDiscoveryState::LimitExceeded);
}

void ServerDriver::refreshOpenIncludeContexts() {
    // File/index changes can affect an automatically loaded, closed package owner.
    // Refresh only open documents whose analysis or selected context actually changed.
    for (const auto& uri : m_openDocs) {
        auto found = docs.find(uri);
        if (found == docs.end())
            continue;
        auto doc = found->second;
        auto previous = doc->getCachedAnalysisTree();
        bool wasDeferred = isPackageContextDeferred(uri);
        auto context = getIncludeContext(uri, previous.get());
        bool changed = context
                           ? context->tree != previous
                           : previous && sm.getFullPath(previous->getSourceBufferIds().front()) !=
                                             sm.getFullPath(doc->getBuffer());
        if (changed || !doc->hasAnalysis() || wasDeferred != isPackageContextDeferred(uri))
            analyzeDocument(*doc);
    }
}

std::vector<ServerDriver::IncludeContext> ServerDriver::getIncludeContexts(
    const std::filesystem::path& path, bool selectedOnly, const lsp::RequestContext& ctx) {
    const auto canonical = std::filesystem::weakly_canonical(path);
    if (!m_indexer.hasPotentialIncluders(canonical))
        return {};
    std::error_code ec;
    if (!sm.isCached(canonical) && !std::filesystem::is_regular_file(canonical, ec))
        return {};
    auto target = tryGetDocument(URI::fromFile(canonical));
    if (!target || target->isMacroOnly())
        return {};
    std::vector<std::filesystem::path> pending{canonical};
    std::unordered_set<std::filesystem::path> visited;
    std::vector<std::filesystem::path> sources;
    std::optional<IncludeContextSelection> preferred;
    for (size_t i = 0; i < pending.size(); ++i) {
        ctx.checkpoint("during include owner graph traversal");
        const auto current = pending[i];
        if (!visited.insert(current).second)
            continue;
        if (!preferred) {
            if (auto it = m_includeSelections.find(current); it != m_includeSelections.end()) {
                preferred = it->second;
                if (current != canonical)
                    preferred->occurrence = 0;
            }
        }
        auto parents = m_indexer.getFilesIncluding(current);
        std::ranges::sort(parents);
        if (parents.empty() && current != canonical)
            sources.push_back(current);
        pending.insert(pending.end(), parents.begin(), parents.end());
    }
    if (!preferred) {
        auto owner = m_ownerDiscovery.find(URI::fromFile(canonical));
        if (owner != m_ownerDiscovery.end() && owner->second.state == OwnerDiscoveryState::Unique &&
            owner->second.root)
            preferred = IncludeContextSelection{.uri = URI::fromFile(canonical),
                                                .source = *owner->second.root};
    }
    std::ranges::sort(sources);
    if (sources.empty())
        return {};
    if (preferred) {
        auto it = std::ranges::find(sources, std::filesystem::path(preferred->source.getPath()));
        if (it != sources.end())
            std::rotate(sources.begin(), it, it + 1);
    }

    std::vector<IncludeContext> contexts;
    for (const auto& source : sources) {
        ctx.checkpoint("before include context syntax");
        std::error_code ec;
        if (!sm.isCached(source) && !std::filesystem::is_regular_file(source, ec))
            continue;
        auto doc = tryGetDocument(URI::fromFile(source));
        if (!doc)
            continue;
        auto tree = doc->getSyntaxTree(ctx);
        size_t occurrence = 0;
        for (const auto& include : tree->getIncludeDirectives()) {
            if (!include.buffer || sm.getFullPath(include.buffer.id) != canonical)
                continue;
            contexts.push_back({.source = doc,
                                .buffer = include.buffer.id,
                                .location = toLocation(include.syntax->sourceRange(), sm),
                                .occurrence = occurrence++});
        }
        if (selectedOnly && !contexts.empty())
            break;
    }
    if (preferred) {
        auto it = std::ranges::find_if(contexts, [&](const auto& context) {
            return context.source->getURI() == preferred->source &&
                   context.occurrence == preferred->occurrence;
        });
        if (it != contexts.end())
            std::rotate(contexts.begin(), it, it + 1);
    }
    if (selectedOnly && contexts.size() > 1)
        contexts.erase(contexts.begin() + 1, contexts.end());
    return contexts;
}

bool ServerDriver::setIncludeContext(const IncludeContextSelection& selection,
                                     const lsp::RequestContext& ctx) {
    auto canonical = std::filesystem::weakly_canonical(selection.uri.getPath());
    auto source = URI::fromFile(std::filesystem::weakly_canonical(selection.source.getPath()));
    auto contexts = getIncludeContexts(canonical, false, ctx);
    if (std::ranges::none_of(contexts, [&](const auto& context) {
            return context.source->getURI() == source && context.occurrence == selection.occurrence;
        }))
        return false;
    ctx.checkpoint("before include selection commit");
    m_includeSelections.insert_or_assign(
        canonical, IncludeContextSelection{.uri = URI::fromFile(canonical),
                                           .source = source,
                                           .occurrence = selection.occurrence});
    invalidateAnalysesAndRefreshClient();
    for (const auto& uri : m_openDocs)
        analyzeDocument(*getDocument(uri));
    return true;
}

std::shared_ptr<syntax::SyntaxTree> ServerDriver::parseShallowTree(SourceBuffer buffer,
                                                                   Bag& documentOptions,
                                                                   const lsp::RequestContext& ctx) {
    auto checkpoint = documentOptions.getOrDefault<parsing::PreprocessorOptions>().parseCheckpoint;
    documentOptions = options;
    if (checkpoint)
        documentOptions.insertOrGet<parsing::PreprocessorOptions>().parseCheckpoint = checkpoint;
    auto tree = syntax::SyntaxTree::fromBuffer(buffer, sm, documentOptions);
    if (!m_buildSourceUris.contains(URI::fromFile(sm.getFullPath(buffer.id)))) {
        const auto configured = documentOptions.getOrDefault<parsing::PreprocessorOptions>();
        auto findTarget = [&](const parsing::IncludeMetadata& include) {
            auto location = sm.getFullyExpandedLoc(include.syntax->sourceRange().start());
            auto normal = sm.readHeader(include.path, location, sm.getLibraryFor(location.buffer()),
                                        false, configured.additionalIncludePaths);
            auto target = normal ? std::optional(sm.getFullPath(normal->id))
                                 : m_indexer.getNearestFileForInclude(
                                       include.path, sm.getFullPath(location.buffer()));
            return std::pair{std::move(target), bool(normal)};
        };
        std::vector<std::filesystem::path> inferred;
        while (true) {
            ctx.checkpoint("during inferred include search");
            auto ppOptions = configured;
            auto& paths = ppOptions.additionalIncludePaths;
            auto proposed = inferred;
            for (const auto& include : tree->getIncludeDirectives()) {
                ctx.throwIfCancelled("during inferred include selection");
                if (include.isSystem)
                    continue;
                auto [target, normal] = findTarget(include);
                if (!target)
                    continue;
                auto suffix = std::filesystem::path(include.path).lexically_normal();
                if (suffix.is_absolute() ||
                    std::ranges::any_of(suffix, [](const auto& part) { return part == ".."; }))
                    continue;
                auto directory = *target;
                while (!suffix.empty() && directory.filename() == suffix.filename()) {
                    directory = directory.parent_path();
                    suffix = suffix.parent_path();
                }
                if (!suffix.empty())
                    continue;
                // Additional paths precede global -I paths, so keep known resolutions first.
                auto& destinations = normal ? paths : proposed;
                if (std::ranges::find(destinations, directory) == destinations.end())
                    destinations.push_back(std::move(directory));
            }
            if (proposed == inferred)
                break;
            for (const auto& directory : proposed) {
                if (std::ranges::find(paths, directory) == paths.end())
                    paths.push_back(directory);
            }
            auto proposedOptions = documentOptions;
            proposedOptions.set(std::move(ppOptions));
            auto candidate = syntax::SyntaxTree::fromBuffer(buffer, sm, proposedOptions);
            bool compatible = true;
            for (const auto& include : candidate->getIncludeDirectives()) {
                if (include.isSystem || !include.buffer)
                    continue;
                auto expected = findTarget(include).first;
                if (!expected || std::filesystem::weakly_canonical(*expected) !=
                                     sm.getFullPath(include.buffer.id)) {
                    compatible = false;
                    break;
                }
            }
            // One tree has one search order; conflicting choices need explicit configuration.
            if (!compatible)
                break;
            inferred = std::move(proposed);
            documentOptions = std::move(proposedOptions);
            tree = std::move(candidate);
        }
    }
    ctx.checkpoint("before include index commit");
    m_indexer.updateIncludes(*tree);
    return tree;
}

std::vector<std::shared_ptr<syntax::SyntaxTree>> ServerDriver::getDependentTrees(
    std::shared_ptr<syntax::SyntaxTree> tree, const URI* target, const lsp::RequestContext& ctx) {
    if (!hasConfiguredCompilationInputs() && !hasSourceContextHints() &&
        !std::ranges::any_of(tree->getSourceBufferIds(),
                             [&](auto id) {
                                 return sm.getSourceText(id).find("slang-server:") !=
                                        std::string_view::npos;
                             }) &&
        getExplorePreincludeBuffers(tree->getSourceBufferIds().front()).empty())
        return getDependentTrees(std::move(tree), false, ctx);
    if (target) {
        bool handled = false;
        auto configured = getExplicitDependencies(tree, *target, handled, ctx);
        if (handled)
            return configured;
    }
    std::vector<std::shared_ptr<syntax::SyntaxTree>> result;
    std::queue<std::shared_ptr<syntax::SyntaxTree>> treesToProcess;
    flat_hash_set<std::string_view> knownNames;
    flat_hash_map<std::string_view, std::shared_ptr<syntax::SyntaxTree>> knownProviders;
    flat_hash_set<std::string> processedFiles;

    treesToProcess.push(tree);

    while (!treesToProcess.empty()) {
        ctx.checkpoint("during dependency traversal");
        auto currentTree = treesToProcess.front();
        treesToProcess.pop();

        auto& meta = currentTree->getMetadata();

        // Collect declared symbols from current tree
        meta.visitDeclaredSymbols([&](std::string_view name) {
            knownNames.emplace(name);
            knownProviders.try_emplace(name, currentTree);
        });

        const SourceContextImportHints* importHints = nullptr;
        auto loadDependency = [&](std::string_view name) {
            ctx.checkpoint("before named dependency syntax");
            std::shared_ptr<syntax::SyntaxTree> dependencyTree;
            bool hinted = false;
            if (target) {
                // Source directives are bound to this tree, independent of
                // which referenced symbol first needs dependency resolution.
                if (!importHints) {
                    ctx.checkpoint("before dependency import hints");
                    importHints = &getImportHints(currentTree, ctx);
                    for (const auto& issue : importHints->issues)
                        addExplicitContextError(*target, issue.message, issue.range);
                }
                if (!importHints->imports.empty())
                    dependencyTree =
                        getHintedPackageTree(currentTree, *importHints, name, *target, hinted, ctx);
            }
            if (hinted && !dependencyTree)
                return;
            if (!knownNames.emplace(name).second) {
                if (hinted) {
                    auto provider = knownProviders.find(name);
                    if (provider != knownProviders.end() && provider->second != dependencyTree)
                        addExplicitContextError(
                            *target,
                            "Package source directive conflicts with the selected provider: " +
                                std::string(name));
                }
                return;
            }
            std::string filePath;
            if (dependencyTree)
                filePath = sm.getFullPath(dependencyTree->getSourceBufferIds().front()).string();
            else {
                auto symbolLoc = m_indexer.getNearestSymbolLoc(
                    name, sm.getFullPath(currentTree->getSourceBufferIds().front()));
                if (!symbolLoc)
                    return;
                filePath = symbolLoc->uri->string();
            }
            if (!processedFiles.insert(filePath).second)
                return;
            auto newdoc = dependencyTree ? nullptr : tryGetDocument(URI::fromFile(filePath));
            if (newdoc || dependencyTree) {
                if (!dependencyTree)
                    dependencyTree = newdoc->getSyntaxTree(ctx, true);
                knownProviders.try_emplace(name, dependencyTree);
                result.push_back(dependencyTree);

                // Recurse into packages and interfaces, since they may contain types from other
                // packages that are referenced by the analyzed module.
                for (auto& [decl, _] : dependencyTree->getMetadata().nodeMeta) {
                    if (decl->kind == syntax::SyntaxKind::PackageDeclaration ||
                        decl->kind == syntax::SyntaxKind::InterfaceDeclaration) {
                        treesToProcess.push(dependencyTree);
                        break;
                    }
                }
            }
            else {
                ERROR("No doc found for {}", filePath);
            }
        };

        meta.visitReferencedSymbols(loadDependency);
    }

    return result;
}

std::vector<std::shared_ptr<syntax::SyntaxTree>> ServerDriver::getDependentTrees(
    std::shared_ptr<syntax::SyntaxTree> tree, bool fullHierarchy, const lsp::RequestContext& ctx) {

    std::vector<std::shared_ptr<syntax::SyntaxTree>> result;
    std::queue<std::shared_ptr<syntax::SyntaxTree>> treesToProcess;
    flat_hash_set<std::string_view> knownNames;
    flat_hash_set<const syntax::SyntaxTree*> processedTrees{tree.get()};
    std::unordered_set<std::filesystem::path> processedFiles;
    for (auto buffer : tree->getSourceBufferIds())
        processedFiles.insert(sm.getFullPath(buffer));

    treesToProcess.push(tree);
    tree->getMetadata().visitDeclaredSymbols(
        [&](std::string_view name) { knownNames.emplace(name); });

    while (!treesToProcess.empty()) {
        ctx.checkpoint("during dependency traversal");
        auto currentTree = treesToProcess.front();
        treesToProcess.pop();

        auto& meta = currentTree->getMetadata();

        auto loadDependency = [&](parsing::Token token) {
            ctx.checkpoint("before indexed dependency syntax");
            auto name = token.valueText();
            if (name.empty() || knownNames.contains(name))
                return;

            const auto& source = sm.getFullPath(sm.getFullyExpandedLoc(token.location()).buffer());
            auto symbolLoc = m_indexer.getNearestSymbolLoc(name, source);
            if (!symbolLoc)
                return;
            knownNames.emplace(name);
            // An included file may declare this name only under different preprocessor flags.
            // Reloading it would discard that context and can re-enter this compilation's analysis.
            if (processedFiles.contains(std::filesystem::weakly_canonical(*symbolLoc->uri)))
                return;
            auto newdoc = tryGetDocument(URI::fromFile(*symbolLoc->uri));
            if (newdoc) {
                auto dependencyTree = newdoc->getSyntaxTree(ctx, true);
                if (!processedTrees.insert(dependencyTree.get()).second)
                    return;
                for (auto buffer : dependencyTree->getSourceBufferIds())
                    processedFiles.insert(sm.getFullPath(buffer));
                result.push_back(dependencyTree);
                dependencyTree->getMetadata().visitDeclaredSymbols(
                    [&](std::string_view declared) { knownNames.emplace(declared); });

                if (fullHierarchy ||
                    std::ranges::any_of(
                        dependencyTree->getMetadata().nodeMeta, [](const auto& entry) {
                            return entry.first->kind == syntax::SyntaxKind::PackageDeclaration ||
                                   entry.first->kind == syntax::SyntaxKind::InterfaceDeclaration;
                        }))
                    treesToProcess.push(dependencyTree);
            }
            else {
                ERROR("No doc found for {}", symbolLoc->uri->string());
            }
        };

        // Keep each reference's location so dependencies in included files use their own directory.
        for (auto instance : meta.globalInstances)
            loadDependency(instance->type);
        for (auto name : meta.classPackageNames)
            loadDependency(name->identifier);
        for (auto import : meta.packageImports) {
            for (auto item : import->items)
                loadDependency(item->package);
        }
        for (auto type : meta.virtualInterfaceTypes)
            loadDependency(type->name);
        if (!fullHierarchy) {
            for (auto port : meta.interfacePorts)
                loadDependency(port->nameOrKeyword);
            for (auto type : meta.namedPortTypes)
                loadDependency(type->identifier);
        }
    }

    return result;
}

std::vector<std::string> ServerDriver::getModulesInFile(const std::string& path) {
    // Find the document
    auto uri = URI::fromFile(path);
    auto it = docs.find(uri);
    if (it == docs.end()) {
        WARN("Document {} not found", path);
        return {};
    }

    auto& doc = it->second;

    // Get the module-like things from the document and collect into a vector
    std::vector<std::string> moduleNames;
    for (auto& name : doc->getSyntaxTree()->getMetadata().getDeclaredSymbols()) {
        moduleNames.push_back(std::string{name});
    }
    if (moduleNames.empty()) {
        WARN("No modules found in file {}", path);
    }
    INFO("Found {} modules in file {}", moduleNames.size(), path);
    return moduleNames;
}

std::unique_ptr<ServerDriver> ServerDriver::createFromTop(
    Indexer& indexer, SlangLspClient& client, const Config& config, const URI& topUri,
    std::optional<std::string_view> workspaceFolder, const ServerDriver* oldDriver,
    bool requireValidConfig, bool deferOpenDiagnostics,
    const lsp::RequestContext* retirementContext) {
    auto newDriver = createForExplore(indexer, client, config, workspaceFolder, oldDriver,
                                      requireValidConfig, deferOpenDiagnostics, retirementContext);
    if (!newDriver)
        return nullptr;
    auto doc = newDriver->getDocument(topUri);
    if (!doc) {
        if (requireValidConfig)
            return nullptr;
        client.showError("Document not found: " + std::string(topUri.getPath()));
        return newDriver;
    }

    const auto ctx = retirementContext ? *retirementContext : lsp::RequestContext{};
    auto topTree = doc->getSyntaxTree(ctx);
    std::string topName;
    const auto& metadata = topTree->getMetadata().nodeMeta;
    if (metadata.size() == 1 &&
        (metadata[0].first->kind == syntax::SyntaxKind::ModuleDeclaration ||
         metadata[0].first->kind == syntax::SyntaxKind::InterfaceDeclaration ||
         metadata[0].first->kind == syntax::SyntaxKind::ProgramDeclaration)) {
        topName = topTree->getMetadata().nodeMeta[0].first->header->name.valueText();
    }
    else {
        ast::Compilation shallowCompilation;
        shallowCompilation.addSyntaxTree(topTree);
        ctx.checkpoint("before top inference root binding");
        auto& topInstances = (config.experimentalCooperativeAnalysis.value() && ctx
                                  ? shallowCompilation.getDisposableRoot([&] {
                                        ctx.checkpoint("during top inference root binding");
                                    })
                                  : shallowCompilation.getRoot())
                                 .topInstances;
        ctx.checkpoint("after top inference root binding");
        if (topInstances.empty()) {
            if (requireValidConfig)
                return nullptr;
            client.showError("No top modules found in: " + std::string(topUri.getPath()));
            return newDriver;
        }
        for (auto& top : topInstances.subspan(1)) {
            WARN("Extra top module: {}", top->name);
        }
        topName = topInstances[0]->name;
    }

    auto syntaxTrees = newDriver->getDependentTrees(topTree, /* fullHierarchy */ true, ctx);
    for (auto& dependency : syntaxTrees)
        dependency->isLibraryUnit = true;
    syntaxTrees.insert(syntaxTrees.begin(), topTree);

    std::vector<std::shared_ptr<SlangDoc>> documents;
    documents.reserve(syntaxTrees.size());
    for (const auto& tree : syntaxTrees) {
        documents.push_back(SlangDoc::fromTree(*newDriver, tree));
    }
    for (const auto& dependency : documents) {
        if (auto previous = newDriver->docs.find(dependency->getURI());
            previous != newDriver->docs.end()) {
            dependency->setVersion(previous->second->getVersion());
            dependency->inheritCompletionTextIdentity(*previous->second);
        }
        newDriver->docs[dependency->getURI()] = dependency;
    }

    newDriver->comp = std::make_unique<ServerCompilation>(
        documents, newDriver->options, newDriver->sm, newDriver->client, std::move(topName),
        (newDriver->isFrozenSourcesEnabled() || newDriver->isUvmPrefixCacheEnabled()) && oldDriver
            ? oldDriver->comp.get()
            : nullptr,
        retirementContext ? *retirementContext : lsp::RequestContext{},
        config.experimentalCooperativeAnalysis.value(), newDriver->driver.getSourceOwner(),
        retirementContext && config.experimentalCooperativeAnalysis.value());

    newDriver->configureFrozenInstances(retirementContext ? *retirementContext
                                                          : lsp::RequestContext{});
    if (retirementContext)
        retirementContext->checkpoint("after retirement model");
    if (!deferOpenDiagnostics) {
        if (newDriver->isCooperativeAnalysisEnabled())
            newDriver->comp->prepareUnpublishedDiagnostics(ctx);
        newDriver->publishCompilationDiagnostics();
    }
    return newDriver;
}

std::optional<DefinitionInfo> ServerDriver::getMacroDefinitionInfo(
    const ShallowAnalysis& analysis, const parsing::Token& token,
    const syntax::SyntaxNode& referenceSyntax, const lsp::RequestContext& ctx) {
    std::vector<const syntax::DefineDirectiveSyntax*> macroDefs;
    auto addMacroDef = [&](const syntax::DefineDirectiveSyntax* definition) {
        if (definition && std::ranges::find(macroDefs, definition) == macroDefs.end())
            macroDefs.push_back(definition);
    };
    if (referenceSyntax.kind == syntax::SyntaxKind::MacroUsage ||
        referenceSyntax.kind == syntax::SyntaxKind::UndefDirective) {
        auto it = analysis.macroUsageDefinitions.find(&referenceSyntax);
        if (it != analysis.macroUsageDefinitions.end())
            addMacroDef(it->second);
    }

    // A macro usage in a define body has no direct usage mapping. The workspace index also
    // supplies definitions that are not part of the current shallow compilation.
    if (macroDefs.empty()) {
        auto macroName = token.kind == parsing::TokenKind::Directive ? token.rawText().substr(1)
                                                                     : token.valueText();
        auto macro = analysis.macros.find(macroName);
        if (macro != analysis.macros.end()) {
            addMacroDef(macro->second);
        }
        else {
            std::vector<std::filesystem::path> visited;
            auto paths = m_indexer.getFilesForMacro(macroName);
            if (paths.size() > 1)
                std::ranges::sort(paths);
            for (const auto& path : paths) {
                if (std::ranges::find(visited, path) != visited.end())
                    continue;
                visited.push_back(path);

                auto macroDoc = tryGetDocument(URI::fromFile(path));
                if (!macroDoc)
                    continue;
                auto macroAnalysis = macroDoc->getAnalysis(ctx);
                auto indexedMacro = macroAnalysis->macros.find(macroName);
                if (indexedMacro != macroAnalysis->macros.end())
                    addMacroDef(indexedMacro->second);
            }
        }
        if (macroDefs.empty())
            return {};
    }

    std::vector<DefinitionInfo::Target> targets;
    for (auto* macroDef : macroDefs) {
        auto nameToken = macroDef->name;
        const bool isMacroGenerated = sm.isMacroLoc(nameToken.location());
        auto syntaxTarget = DefinitionInfo::SyntaxTarget::fromNode(macroDef, nameToken, sm);
        if (isMacroGenerated && syntaxTarget.macroUsageRange == SourceRange::NoLocation)
            ERROR("Couldn't get original range for macro {}", nameToken.valueText());
        DefinitionInfo::MacroTarget::Definition macroDefinition = syntaxTarget;

        const auto defPath = sm.getFullPath(nameToken.location().buffer());
        const auto defPathStr = defPath.filename().string();
        if (!isMacroGenerated && (defPathStr.empty() || defPathStr[0] == '<')) {
            std::string defineSourceFile;
            const auto srcIt = m_defineSources.find(std::string(nameToken.valueText()));
            if (srcIt != m_defineSources.end())
                defineSourceFile = srcIt->second.string();
            macroDefinition = DefinitionInfo::CommandLineDefineTarget{nameToken, defineSourceFile};
        }

        targets.emplace_back(
            DefinitionInfo::MacroTarget{std::move(macroDefinition), referenceSyntax, analysis});
    }
    return DefinitionInfo{sm, std::move(targets)};
}

std::optional<DefinitionInfo> ServerDriver::getDefinitionInfoAt(
    const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx,
    std::shared_ptr<ShallowAnalysis> analysis) {
    auto doc = getDocument(uri);
    if (!doc) {
        return {};
    }
    if (!analysis)
        analysis = doc->getAnalysis(ctx);

    // Get location, token, and syntax node at position
    auto loc = toSourceLocation(analysis->getBuffer(), position, sm);
    if (!loc) {
        return {};
    }
    const parsing::Token* declTok = analysis->syntaxes.getNavigationTokenAt(*loc);
    // Constructors have a declaration target but `new` is not a renameable identifier.
    if (!declTok) {
        auto* token = analysis->syntaxes.getTokenAt(*loc);
        if (token && token->kind == parsing::TokenKind::NewKeyword)
            declTok = token;
        else if (auto* left = analysis->syntaxes.getTokenBefore(*loc);
                 left && left->kind == parsing::TokenKind::NewKeyword &&
                 left->range().end() == *loc)
            declTok = left;
    }
    const auto* declSyntax = declTok ? analysis->syntaxes.getTokenParent(declTok)
                                     : analysis->syntaxes.getSyntaxAt(*loc);
    if (!declSyntax)
        return {};
    if (auto* directive = declSyntax->as_if<syntax::IncludeDirectiveSyntax>()) {
        if (auto header = analysis->getIncludeTarget(*directive, ctx); header.valid())
            return DefinitionInfo{sm, DefinitionInfo::IncludeTarget{directive->directive, header}};
        return {};
    }
    if (!declTok)
        return {};

    auto isMacroRef = [&]() {
        // Normal macro usage (`FOO) or usage inside a `define body
        return declTok->kind == parsing::TokenKind::Directive &&
               (declSyntax->kind == syntax::SyntaxKind::MacroUsage ||
                declSyntax->kind == syntax::SyntaxKind::DefineDirective);
    };
    auto isUndefRef = [&]() {
        // Identifier in `undef FOO
        return declTok->kind == parsing::TokenKind::Identifier &&
               declSyntax->kind == syntax::SyntaxKind::UndefDirective;
    };
    auto isIfdefRef = [&]() {
        // Identifier in `ifdef FOO / `ifndef FOO / `elsif FOO
        return declTok->kind == parsing::TokenKind::Identifier &&
               declSyntax->kind == syntax::SyntaxKind::NamedConditionalDirectiveExpression;
    };

    if (isMacroRef() || isUndefRef() || isIfdefRef())
        return getMacroDefinitionInfo(*analysis, *declTok, *declSyntax, ctx);

    if (declTok->kind == parsing::TokenKind::SystemIdentifier) {
        if (const auto* timingCheck = declSyntax->as_if<syntax::SystemTimingCheckSyntax>();
            timingCheck && timingCheck->name.location() == declTok->location()) {
            if (const auto* doc = getTimingCheckDoc(declTok->valueText()))
                return DefinitionInfo{sm, DefinitionInfo::SystemSubroutineTarget{
                                              *declTok, doc,
                                              DefinitionInfo::SystemSubroutineTarget::Kind::TimingCheck}};
            return {};
        }
        auto knownName = declTok->systemName();
        if (knownName == parsing::KnownSystemName::Unknown)
            return {};

        auto* sub = analysis->getCompilation()->getSystemSubroutine(knownName);
        auto* sysDoc = getSystemTaskDoc(knownName);
        if (!sub || !sysDoc)
            return {};

        using Kind = DefinitionInfo::SystemSubroutineTarget::Kind;
        auto kind = sub->kind == ast::SubroutineKind::Task ? Kind::Task : Kind::Function;
        if (sysDoc->signature.starts_with("task "))
            kind = Kind::Task;
        else if (sysDoc->signature.starts_with("function "))
            kind = Kind::Function;
        return DefinitionInfo{sm, DefinitionInfo::SystemSubroutineTarget{*declTok, sysDoc, kind}};
    }
    auto symbolsEquivalent = [&](const ast::Symbol* left, const ast::Symbol* right) {
        if (left == right)
            return true;
        if (left->kind != right->kind ||
            sm.getFullyOriginalLoc(left->location) != sm.getFullyOriginalLoc(right->location)) {
            return false;
        }

        if (ast::ValueSymbol::isKind(left->kind)) {
            auto& leftValue = left->as<ast::ValueSymbol>();
            auto& rightValue = right->as<ast::ValueSymbol>();
            if (!leftValue.getType().isMatching(rightValue.getType()))
                return false;

            auto constantsMatch = [](const ConstantValue& a, const ConstantValue& b) {
                return (a.bad() || b.bad()) ? a.bad() == b.bad() : a == b;
            };
            if (ast::ParameterSymbol::isKind(left->kind)) {
                return constantsMatch(left->as<ast::ParameterSymbol>().getValue(),
                                      right->as<ast::ParameterSymbol>().getValue());
            }
            if (ast::EnumValueSymbol::isKind(left->kind)) {
                return constantsMatch(left->as<ast::EnumValueSymbol>().getValue(),
                                      right->as<ast::EnumValueSymbol>().getValue());
            }
            return true;
        }
        if (ast::Type::isKind(left->kind))
            return left->as<ast::Type>().isMatching(right->as<ast::Type>());
        if (ast::TypeParameterSymbol::isKind(left->kind)) {
            return left->as<ast::TypeParameterSymbol>().targetType.getType().isMatching(
                right->as<ast::TypeParameterSymbol>().targetType.getType());
        }
        return false;
    };

    struct SymbolCandidate {
        const ast::Symbol* symbol;
        std::shared_ptr<ShallowAnalysis> analysis;
        bool renderInterfaceConnection;
    };
    std::vector<SymbolCandidate> symbols;
    auto addSymbol = [&](const ast::Symbol* symbol,
                         const std::shared_ptr<ShallowAnalysis>& symbolAnalysis,
                         bool renderInterfaceConnection = true) {
        if (!symbol)
            return;
        auto duplicate = std::ranges::find_if(symbols, [&](const auto& existing) {
            return (existing.symbol == symbol && existing.analysis == symbolAnalysis) ||
                   (existing.analysis != symbolAnalysis && existing.symbol->kind == symbol->kind &&
                    existing.symbol->location == symbol->location) ||
                   symbolsEquivalent(existing.symbol, symbol);
        });
        if (duplicate != symbols.end()) {
            duplicate->renderInterfaceConnection |= renderInterfaceConnection;
        }
        else {
            symbols.push_back({symbol, symbolAnalysis, renderInterfaceConnection});
        }
    };

    auto localSymbols = analysis->getSymbolsAtToken(declTok);
    if (localSymbols.empty()) {
        if (const auto* doc = analysis->getBuiltinCallDoc(*declTok)) {
            using Kind = DefinitionInfo::SystemSubroutineTarget::Kind;
            auto kind = doc->signature.starts_with("function ") &&
                                declTok->valueText() == "randomize"
                            ? Kind::Function
                            : Kind::Method;
            return DefinitionInfo{sm, DefinitionInfo::SystemSubroutineTarget{*declTok, doc, kind}};
        }
    }
    for (auto* symbol : localSymbols) {
        if (symbol->kind == ast::SymbolKind::Variable) {
            auto* scope = symbol->getParentScope();
            auto* function = scope ? scope->asSymbol().as_if<ast::SubroutineSymbol>() : nullptr;
            if (function && function->returnValVar == symbol)
                symbol = function;
        }
        addSymbol(symbol, analysis);
        if (auto* port = symbol->as_if<ast::InterfacePortSymbol>()) {
            if (auto* connection = analysis->getActiveInterfaceConnection(*port)) {
                for (auto* designSymbol : connection->sourcePath)
                    addSymbol(designSymbol, analysis, false);
            }
        }
    }
    if (std::ranges::any_of(localSymbols, [](const auto* symbol) {
            return symbol->kind == ast::SymbolKind::Genvar;
        })) {
        for (auto* parameter : analysis->getGenvarIterationParametersAtToken(declTok))
            addSymbol(parameter, analysis);
    }

    auto getGeneratedSignalCount = [&](const ast::Symbol* symbol) {
        if (symbol->kind != ast::SymbolKind::Net && symbol->kind != ast::SymbolKind::Variable)
            return size_t{1};

        bool isGenerated = false;
        for (auto* scope = symbol->getHierarchicalParent(); scope;
             scope = scope->asSymbol().getHierarchicalParent()) {
            if (scope->asSymbol().kind == ast::SymbolKind::GenerateBlock) {
                isGenerated = true;
                break;
            }
        }
        if (!isGenerated)
            return size_t{1};

        std::vector<const ast::Symbol*> generatedSignals;
        for (auto* candidate : localSymbols) {
            if ((candidate->kind == ast::SymbolKind::Net ||
                 candidate->kind == ast::SymbolKind::Variable) &&
                symbolsEquivalent(symbol, candidate) &&
                std::ranges::find(generatedSignals, candidate) == generatedSignals.end()) {
                generatedSignals.push_back(candidate);
            }
        }
        return std::max(size_t{1}, generatedSignals.size());
    };

    bool hasTopLevelResolution = std::ranges::any_of(localSymbols, [](const ast::Symbol* symbol) {
        return symbol->kind == ast::SymbolKind::Definition ||
               symbol->kind == ast::SymbolKind::Package;
    });
    bool hasLocalTopLevelResolution =
        std::ranges::any_of(localSymbols, [&](const ast::Symbol* symbol) {
            return (symbol->kind == ast::SymbolKind::Definition ||
                    symbol->kind == ast::SymbolKind::Package) &&
                   sm.getFullyExpandedLoc(symbol->location).buffer() == analysis->getBuffer();
        });

    // A declaration in the queried document is authoritative. Other top-level names retain
    // every indexed definition tied at the nearest directory distance.
    bool searchIndex = localSymbols.empty() ||
                       (hasTopLevelResolution && !hasLocalTopLevelResolution);
    if (searchIndex) {
        auto matchesResolvedKind = [&](const ast::Symbol* candidate) {
            if (localSymbols.empty())
                return true;
            return std::ranges::any_of(localSymbols, [&](const ast::Symbol* resolved) {
                if (resolved->kind != candidate->kind)
                    return false;
                if (auto* resolvedDef = resolved->as_if<ast::DefinitionSymbol>()) {
                    auto* candidateDef = candidate->as_if<ast::DefinitionSymbol>();
                    return candidateDef &&
                           candidateDef->definitionKind == resolvedDef->definitionKind;
                }
                return true;
            });
        };

        auto nearest = m_indexer.getNearestSymbolLocs(declTok->valueText(),
                                                      doc->getURI().getPath());
        if (!nearest.empty()) {
            std::erase_if(symbols, [&](const auto& candidate) {
                if (candidate.symbol->kind != ast::SymbolKind::Definition &&
                    candidate.symbol->kind != ast::SymbolKind::Package)
                    return false;
                auto path = sm.getFullPath(
                    sm.getFullyExpandedLoc(candidate.symbol->location).buffer());
                return std::ranges::none_of(nearest, [&](const auto& entry) {
                    return URI::fromFile(*entry.uri) == URI::fromFile(path);
                });
            });
        }
        for (const auto& entry : nearest) {
            auto symbolDoc = tryGetDocument(URI::fromFile(*entry.uri));
            if (!symbolDoc)
                continue;
            auto symbolAnalysis = symbolDoc->getAnalysis(ctx);
            auto addGlobalDefinition = [&](const ast::Symbol* symbol) {
                if (symbol && symbol->name == declTok->valueText() &&
                    sm.getFullyExpandedLoc(symbol->location).buffer() ==
                        symbolAnalysis->getBuffer() &&
                    matchesResolvedKind(symbol)) {
                    addSymbol(symbol, symbolAnalysis);
                }
            };

            for (auto* definition : symbolAnalysis->getCompilation()->getDefinitions())
                addGlobalDefinition(definition);

            for (auto* unit : symbolAnalysis->getCompilation()->getCompilationUnits()) {
                for (auto& member : unit->members()) {
                    if (member.kind == ast::SymbolKind::Package)
                        addGlobalDefinition(&member);
                }
            }
        }
    }

    auto makeSyntaxTarget =
        [&](const ast::Symbol* symbol) -> std::optional<DefinitionInfo::SyntaxTarget> {
        auto* symSyntax = symbol->getSyntax();
        if (auto* point = symbol->as_if<ast::CoverpointSymbol>(); point && !point->getSyntax()) {
            if (const auto* origin = point->declaredType.getInitializerSyntax())
                return DefinitionInfo::SyntaxTarget::fromNode(origin, origin->getFirstToken(), sm);
        }
        if (!symSyntax) {
            if (auto* typeParam = symbol->as_if<ast::TypeParameterSymbol>())
                symSyntax = typeParam->getTypeAlias().getSyntax();
            else if (auto* property = symbol->as_if<ast::ClassPropertySymbol>()) {
                // An embedded covergroup declares a property with no separate syntax.
                if (auto* group = property->getType().as_if<ast::CovergroupType>())
                    symSyntax = group->getSyntax();
            }
        }
        if (!symSyntax) {
            ERROR("Failed to get syntax for symbol {} of kind {}", symbol->name,
                  toString(symbol->kind));
            return {};
        }

        // Modports have a directional declaration around their name syntax.
        if ((symbol->kind == ast::SymbolKind::Modport ||
             symbol->kind == ast::SymbolKind::ModportPort) &&
            symSyntax->parent) {
            symSyntax = symSyntax->parent;
        }

        auto foundNameToken = findNameToken(symSyntax, symbol->name);
        if (!foundNameToken) {
            ERROR("Failed to find name token for symbol '{}' of kind {} = {}", symbol->name,
                  toString(symbol->kind), symSyntax->toString());
        }
        parsing::Token nameToken = foundNameToken ? *foundNameToken : symSyntax->getFirstToken();

        auto result = DefinitionInfo::SyntaxTarget::fromNode(symSyntax, nameToken, sm);
        if (sm.isMacroLoc(nameToken.location()) &&
            result.macroUsageRange == SourceRange::NoLocation) {
            ERROR("Couldn't get original range for symbol {}", nameToken.valueText());
        }
        return result;
    };

    auto makeSymbolTarget =
        [&](const ast::Symbol* symbol, const std::shared_ptr<ShallowAnalysis>& symbolAnalysis,
            bool renderInterfaceConnection = true) -> std::optional<DefinitionInfo::SymbolTarget> {
        if (!symbol)
            return {};

        std::vector<DefinitionInfo::SyntaxTarget> syntaxes;
        bool hasBuiltinHover = false;
        if (!symbol->getSyntax()) {
            hasBuiltinHover = symbol->kind == ast::SymbolKind::Iterator;
            if (hasBuiltinHover && symbol->location.buffer() == symbolAnalysis->getBuffer()) {
                auto& index = symbolAnalysis->syntaxes;
                auto* token = index.getTokenAt(symbol->location);
                if (token && token->valueText() == symbol->name)
                    syntaxes.push_back(DefinitionInfo::SyntaxTarget::fromNode(
                        index.getTokenParent(token), *token, sm));
            }
            for (auto* scope = symbol->getParentScope(); scope;
                 scope = scope->asSymbol().getParentScope()) {
                auto kind = scope->asSymbol().kind;
                // An implicit coverpoint has a source anchor in its cross expression.
                if (symbol->kind != ast::SymbolKind::Coverpoint &&
                    (kind == ast::SymbolKind::CovergroupBody ||
                     kind == ast::SymbolKind::CoverCross || kind == ast::SymbolKind::Coverpoint)) {
                    hasBuiltinHover = true;
                    break;
                }
                if (kind != ast::SymbolKind::UnpackedStructType)
                    break;
            }
            auto* owner = symbol->getParentScope();
            const auto* stdPackage = owner ? &owner->getCompilation().getStdPackage() : nullptr;
            for (auto* scope = owner; scope; scope = scope->asSymbol().getParentScope()) {
                if (&scope->asSymbol() == stdPackage) {
                    hasBuiltinHover = true;
                    break;
                }
                auto kind = scope->asSymbol().kind;
                if (kind != ast::SymbolKind::ClassType && kind != ast::SymbolKind::EnumType)
                    break;
            }
            if (auto* method = symbol->as_if<ast::SubroutineSymbol>()) {
                hasBuiltinHover |= owner && owner->asSymbol().kind == ast::SymbolKind::ClassType &&
                                   method->flags.has(ast::MethodFlags::BuiltIn);
            }
        }
        if (!hasBuiltinHover) {
            auto syntaxTarget = makeSyntaxTarget(symbol);
            if (!syntaxTarget)
                return {};
            syntaxes.push_back(std::move(*syntaxTarget));
        }
        if (auto* modportPort = symbol->as_if<ast::ModportPortSymbol>()) {
            if (modportPort->internalSymbol) {
                if (auto internalSyntax = makeSyntaxTarget(modportPort->internalSymbol))
                    syntaxes.push_back(std::move(*internalSyntax));
            }
        }
        auto* designSymbol = hasBuiltinHover ? nullptr : symbolAnalysis->getDesignSymbol(*symbol);
        return DefinitionInfo::SymbolTarget{.syntaxes = std::move(syntaxes),
                                            .symbol = designSymbol ? designSymbol : symbol,
                                            .analysis = symbolAnalysis,
                                            .renderInterfaceConnection = renderInterfaceConnection,
                                            .generatedSignalCount = getGeneratedSignalCount(
                                                symbol)};
    };

    if (declSyntax && declSyntax->kind == syntax::SyntaxKind::NamedPortConnection &&
        !declSyntax->as<syntax::NamedPortConnectionSyntax>().openParen && localSymbols.size() > 1) {
        std::vector<DefinitionInfo::Target> targets;
        for (size_t i = 0; i + 1 < localSymbols.size(); i += 2) {
            auto outer = makeSymbolTarget(localSymbols[i], analysis);
            auto inner = makeSymbolTarget(localSymbols[i + 1], analysis);
            if (outer && inner) {
                inner->renderInputPortDriver = true;
                DefinitionInfo::PortConnectionTarget port{std::move(*outer), std::move(*inner)};
                auto duplicate = std::ranges::any_of(targets, [&](const auto& target) {
                    auto* existing = std::get_if<DefinitionInfo::PortConnectionTarget>(&target);
                    return existing &&
                           symbolsEquivalent(existing->outer.symbol, port.outer.symbol) &&
                           symbolsEquivalent(existing->inner.symbol, port.inner.symbol);
                });
                if (!duplicate)
                    targets.emplace_back(std::move(port));
            }
            else if (outer) {
                targets.emplace_back(std::move(*outer));
            }
            else if (inner) {
                targets.emplace_back(std::move(*inner));
            }
        }
        for (const auto& [symbol, symbolAnalysis, renderInterfaceConnection] : symbols) {
            auto alreadyRepresented = std::ranges::any_of(localSymbols, [&](const auto* local) {
                return local == symbol ||
                       (local->kind == symbol->kind && local->getSyntax() == symbol->getSyntax());
            });
            if (!alreadyRepresented) {
                if (auto target = makeSymbolTarget(symbol, symbolAnalysis,
                                                   renderInterfaceConnection)) {
                    targets.emplace_back(std::move(*target));
                }
            }
        }
        if (!targets.empty())
            return DefinitionInfo{sm, std::move(targets)};
    }

    std::vector<DefinitionInfo::Target> targets;
    std::vector<const ast::Symbol*> foldedSymbols;
    for (const auto& [symbol, symbolAnalysis, renderInterfaceConnection] : symbols) {
        if (std::ranges::find(foldedSymbols, symbol) != foldedSymbols.end())
            continue;

        auto target = makeSymbolTarget(symbol, symbolAnalysis, renderInterfaceConnection);
        if (!target)
            continue;

        if (auto* connection = declSyntax->as_if<syntax::NamedPortConnectionSyntax>();
            connection && connection->expr) {
            target->renderInputPortDriver = true;
        }

        if (auto* modportPort = symbol->as_if<ast::ModportPortSymbol>()) {
            if (modportPort->internalSymbol)
                foldedSymbols.push_back(modportPort->internalSymbol);
        }
        targets.emplace_back(std::move(*target));
    }

    if (targets.empty())
        return {};
    return DefinitionInfo{sm, std::move(targets)};
}

std::optional<lsp::SignatureHelp> ServerDriver::getDocSignatureHelp(
    const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx,
    std::shared_ptr<ShallowAnalysis> analysis) {
    if (!analysis) {
        auto doc = getDocument(uri);
        if (!doc)
            return {};
        analysis = doc->getAnalysis(ctx);
    }
    const auto& sm = analysis->getSourceManager();
    auto location = toSourceLocation(analysis->getBuffer(), position, sm);
    if (!location)
        return {};

    auto resolve = [&](const parsing::Token& name, const auto& args,
                       const parsing::Token& open, const parsing::Token& close)
        -> std::optional<lsp::SignatureHelp> {
        if (name.isMissing() || open.isMissing() || open.location() >= *location ||
            (!close.isMissing() && close.location() < *location))
            return {};
        auto target = getDefinitionInfoAt(uri, toPosition(name.location(), sm), ctx, analysis);
        if (!target)
            return {};

        size_t active = 0;
        std::string_view named;
        for (size_t i = 0; i < args.getChildCount(); i++) {
            auto child = args.getChild(i);
            if (child.isToken()) {
                if (child.token().kind == parsing::TokenKind::Comma &&
                    child.token().location() < *location)
                    active++;
            }
            else if (auto* argument = child.node()->template as_if<syntax::NamedArgumentSyntax>();
                     argument && argument->sourceRange().contains(*location)) {
                named = argument->name.valueText();
            }
        }
        const bool closedEmpty = !close.isMissing() && args.empty();
        return target->getSignatureHelp(active, named, closedEmpty);
    };

    const auto* token = analysis->syntaxes.getTokenBefore(*location);
    auto* node = token ? analysis->syntaxes.getTokenParent(token)
                       : analysis->syntaxes.getSyntaxAt(*location);
    for (; node; node = node->parent) {
        ctx.throwIfCancelled("during signature help");
        if (const auto* list = node->as_if<syntax::ArgumentListSyntax>()) {
            const auto* parent = list->parent.get();
            if (const auto* call = parent ? parent->as_if<syntax::InvocationExpressionSyntax>()
                                          : nullptr) {
                if (auto help = resolve(call->left->getLastToken(), list->parameters,
                                        list->openParen, list->closeParen))
                    return help;
            }
            else if (const auto* ctor = parent ? parent->as_if<syntax::NewClassExpressionSyntax>()
                                              : nullptr) {
                if (auto help = resolve(ctor->scopedNew->getLastToken(), list->parameters,
                                        list->openParen, list->closeParen))
                    return help;
            }
        }
        else if (const auto* timing = node->as_if<syntax::SystemTimingCheckSyntax>()) {
            if (auto help = resolve(timing->name, timing->args, timing->openParen, timing->closeParen))
                return help;
        }
    }
    return {};
}

std::optional<lsp::Hover> ServerDriver::getDocHover(
    const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx,
    std::optional<Config::HoverConfig::MacroView> macroView,
    std::shared_ptr<ShallowAnalysis> analysis) {
    const auto doc = getDocument(uri);
    if (!doc) {
        return {};
    }
    if (!analysis)
        analysis = doc->getQueryAnalysis(position, ctx);
    auto loc = toSourceLocation(analysis->getBuffer(), position, sm);
    if (!loc) {
        return {};
    }
    auto maybeInfo = getDefinitionInfoAt(uri, position, ctx, analysis);
    if (!maybeInfo) {
        if (s_debugHoversEnabled) {
            // Shows debug info for the token under cursor when debugging.
            markup::Document markup;
            markup.addParagraph(analysis->getDebugHover(loc.value()));
            return lsp::Hover{.contents = markup.build()};
        }
        return {};
    }
    const auto& info = *maybeInfo;
    auto hovers = m_config.hovers.value();
    if (macroView)
        hovers.macroView = *macroView;
    return lsp::Hover{.contents = info.getHover(analysis->getBuffer(), hovers)};
}

namespace {
std::optional<lsp::Location> physicalMemberDeclaration(const ast::Symbol& symbol,
                                                       const SourceManager& sources) {
    if (symbol.kind != ast::SymbolKind::Field && symbol.kind != ast::SymbolKind::Subroutine &&
        symbol.kind != ast::SymbolKind::MethodPrototype)
        return std::nullopt;
    auto start = sources.getFullyOriginalLoc(symbol.location);
    auto end = start + symbol.name.size();
    if (auto syntax = symbol.getSyntax();
        syntax && syntax->kind == syntax::SyntaxKind::Declarator) {
        const auto& name = syntax->as<syntax::DeclaratorSyntax>().name;
        start = sources.getFullyOriginalLoc(name.range().start());
        end = sources.getFullyOriginalLoc(name.range().end());
    }
    // Projected fields and imported functions can lack declarations in the
    // current local token index, especially in an invalid-parameter fallback.
    // Only actual physical spellings can participate in reference / rename edits.
    if (start && end && start.buffer() == end.buffer() && start.offset() <= end.offset() &&
        end.offset() <= sources.getSourceText(start.buffer()).size() &&
        sources.getSourceText(SourceRange(start, end)) == symbol.name)
        return toOriginalLocation(SourceRange(start, end), sources);
    return std::nullopt;
}
} // namespace

std::optional<std::vector<lsp::DocumentHighlight>> ServerDriver::getDocDocumentHighlight(
    const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx) {
    ctx.checkpoint("before document highlights");
    auto doc = getDocument(uri);
    if (!doc) {
        return std::nullopt;
    }
    auto analysis = doc->getAnalysis(ctx);

    // Get the symbol at the position
    auto loc = toSourceLocation(analysis->getBuffer(), position, sm);
    if (!loc) {
        return std::nullopt;
    }
    auto declTok = analysis->syntaxes.getNavigationTokenAt(*loc);
    if (!declTok) {
        return std::nullopt;
    }
    auto symbol = analysis->getSymbolAtToken(declTok);
    if (!symbol) {
        return std::nullopt;
    }

    // Find all references to the symbol in the current document
    std::vector<lsp::Location> references;
    analysis->addLocalReferences(references, symbol->location, symbol->name, ctx);
    if (auto declaration = physicalMemberDeclaration(*symbol, sm);
        declaration && declaration->uri == uri &&
        std::ranges::none_of(references, [&](const auto& reference) {
            return reference.uri == declaration->uri && reference.range == declaration->range;
        }))
        references.push_back(*declaration);
    if (references.empty()) {
        return std::nullopt;
    }

    std::vector<lsp::DocumentHighlight> highlights;
    highlights.reserve(references.size());
    for (auto& ref : references) {
        ctx.checkpoint("during document highlight collection");
        highlights.push_back(lsp::DocumentHighlight{
            .range = ref.range,
        });
    }

    ctx.checkpoint("before publishing document highlights");
    return highlights;
}

void ServerDriver::addMemberReferences(std::vector<lsp::Location>& references,
                                       const ast::Symbol& parentSymbol,
                                       const ast::Symbol& targetSymbol, bool isTypeMember,
                                       const lsp::RequestContext& ctx) {

    auto targetBuffer = sm.getFullyOriginalLoc(targetSymbol.location).buffer();
    auto targetDoc = getDocument(URI::fromFile(sm.getFullPath(targetBuffer)));
    auto targetName = targetSymbol.name;

    auto referencingFiles = m_indexer.getFilesReferencingSymbol(parentSymbol.name);
    for (auto& filePath : referencingFiles) {
        ctx.throwIfCancelled("while finding member references");
        URI fileUri = URI::fromFile(filePath.string());

        // Skip the file where targetSymbol is defined to avoid duplicates
        if (fileUri == targetDoc->getURI()) {
            continue;
        }

        auto fileDoc = getDocument(fileUri);
        if (!fileDoc) {
            continue;
        }

        // The workspace index can include files outside a complete compilation
        // filelist. They are search candidates, not additional semantic inputs.
        getIncludeContext(fileUri, nullptr, ctx);
        if (hasExplicitContextError(fileUri))
            continue;

        // if a package, check if we can just use the package ref syntaxes to save on
        // making analysis
        if (!isTypeMember && parentSymbol.kind == ast::SymbolKind::Package) {
            auto& meta = fileDoc->getSyntaxTree(ctx)->getMetadata();
            bool hasWildcard = [&] {
                for (auto ref : meta.packageImports) {
                    for (auto item : ref->items) {
                        if (item->package.valueText() == parentSymbol.name &&
                            item->item.kind == parsing::TokenKind::Star) {
                            return true;
                        }
                    }
                }
                return false;
            }();
            if (!hasWildcard) {
                // no wildcard, just check cases of pkg::<targetName>
                for (auto ref : meta.classPackageNames) {
                    if (ref->identifier.valueText() != parentSymbol.name) {
                        continue;
                    }
                    auto tok = ref->parent->as<syntax::ScopedNameSyntax>().right->getFirstToken();
                    if (tok.valueText() == targetName) {
                        references.push_back(toOriginalLocation(tok.range(), sm));
                    }
                }
                continue;
            }
        }

        auto fileAnalysis = fileDoc->getAnalysis(ctx);
        fileAnalysis->addLocalReferences(references, targetSymbol.location, targetName, ctx);
    }
}

std::optional<std::vector<lsp::Location>> ServerDriver::getDocReferences(
    const URI& srcUri, const lsp::Position& position, bool includeDeclaration,
    const lsp::RequestContext& ctx) {
    ctx.throwIfCancelled("before finding references");
    auto doc = getDocument(srcUri);
    if (!doc) {
        return std::nullopt;
    }

    // Get the symbol at the position. Hold the analysis via shared_ptr so that symbols remain
    // valid even if getAnalysis() is called on this doc again.
    auto analysis = doc->getAnalysis(ctx);
    ctx.throwIfCancelled("before resolving reference target");
    auto loc = toSourceLocation(analysis->getBuffer(), position, sm);
    if (!loc) {
        return std::nullopt;
    }

    const parsing::Token* declTok = analysis->syntaxes.getNavigationTokenAt(*loc);
    if (!declTok) {
        return std::nullopt;
    }

    struct ReferenceTarget {
        const ast::Symbol* symbol;
        std::shared_ptr<ShallowAnalysis> analysis;
        BufferID analysisBuffer;
    };
    SmallVector<ReferenceTarget, 2> targetSymbols;
    auto addTargetSymbol = [&](const ast::Symbol* symbol,
                               const std::shared_ptr<ShallowAnalysis>& symbolAnalysis,
                               BufferID symbolAnalysisBuffer) {
        if (!symbol)
            return;

        // A top level of a shallow compilation is an instance body; get the definition instead
        if (symbol->kind == ast::SymbolKind::InstanceBody)
            symbol = &symbol->as<ast::InstanceBodySymbol>().getDefinition();

        auto symbolLocation = sm.getFullyOriginalLoc(symbol->location);
        // Built-in members such as coverpoint option.weight have no source declaration.
        if (!symbolLocation || symbolLocation == SourceLocation::NoLocation ||
            sm.getFullPath(symbolLocation.buffer()).empty())
            return;
        auto duplicate = std::ranges::any_of(targetSymbols, [&](const ReferenceTarget& existing) {
            return existing.symbol == symbol ||
                   (existing.symbol->kind == symbol->kind &&
                    sm.getFullyOriginalLoc(existing.symbol->location) == symbolLocation);
        });
        if (!duplicate)
            targetSymbols.push_back({symbol, symbolAnalysis, symbolAnalysisBuffer});
    };

    auto addTargetsAt = [&](const std::shared_ptr<SlangDoc>& referenceDoc,
                            const std::shared_ptr<ShallowAnalysis>& referenceAnalysis,
                            const parsing::Token* token) {
        auto symbols = referenceAnalysis->getSymbolsAtToken(token);
        bool hasGlobal = std::ranges::any_of(symbols, [](const auto* symbol) {
            return symbol->kind == ast::SymbolKind::Definition ||
                   symbol->kind == ast::SymbolKind::Package ||
                   symbol->kind == ast::SymbolKind::InstanceBody;
        });
        if (hasGlobal || symbols.empty()) {
            auto info = getDefinitionInfoAt(referenceDoc->getURI(),
                                            toRange(token->range(), sm).start);
            if (info) {
                bool found = false;
                for (const auto& entry : info->targets) {
                    auto* target = std::get_if<DefinitionInfo::SymbolTarget>(&entry);
                    if (target && (target->symbol->kind == ast::SymbolKind::Definition ||
                                   target->symbol->kind == ast::SymbolKind::Package)) {
                        addTargetSymbol(target->symbol, target->analysis,
                                        referenceDoc->getBuffer());
                        found = true;
                    }
                }
                if (found)
                    return;
            }
        }
        for (auto* symbol : symbols)
            addTargetSymbol(symbol, referenceAnalysis, referenceDoc->getBuffer());
    };

    addTargetsAt(doc, analysis, declTok);

    if (targetSymbols.empty())
        return std::nullopt;

    std::vector<lsp::Location> references;
    std::vector<lsp::Location> declarations;

    auto targetName = declTok->rawText();

    auto findPkgReferencesInDocument = [&](const parsing::ParserMetadata& meta, const URI&) {
        for (auto ref : meta.packageImports) {
            for (auto item : ref->items) {
                if (item->package.valueText() == targetName) {
                    references.push_back(toOriginalLocation(item->package.range(), sm));
                }
            }
        }
        for (auto ref : meta.classPackageNames) {
            if (ref->identifier.valueText() == targetName) {
                references.push_back(toOriginalLocation(ref->identifier.range(), sm));
            }
        }
    };

    auto findModuleReferencesInDocument = [&](const parsing::ParserMetadata& meta, const URI&) {
        for (auto inst : meta.globalInstances) {
            if (inst->type.valueText() == targetName) {
                references.push_back(toOriginalLocation(inst->type.range(), sm));
            }
        }
    };

    auto findInterfaceReferencesInDocument = [&](const parsing::ParserMetadata& meta, const URI&) {
        for (auto inst : meta.globalInstances) {
            if (inst->type.valueText() == targetName) {
                references.push_back(toOriginalLocation(inst->type.range(), sm));
            }
        }
        for (auto intf : meta.interfacePorts) {
            if (intf->nameOrKeyword.valueText() == targetName) {
                references.push_back(toOriginalLocation(intf->nameOrKeyword.range(), sm));
            }
        }
    };

    for (size_t targetIndex = 0; targetIndex < targetSymbols.size(); targetIndex++) {
        ctx.throwIfCancelled("while finding references");
        const auto& target = targetSymbols[targetIndex];
        const auto* targetSymbol = target.symbol;
        const auto existingReferenceCount = references.size();
        auto targetLoc = sm.getFullyOriginalLoc(targetSymbol->location);
        auto targetDoc = getDocument(URI::fromFile(sm.getFullPath(targetLoc.buffer())));

        const ast::Symbol* indexedSymbol = targetSymbol;
        while (indexedSymbol && indexedSymbol->kind != ast::SymbolKind::Definition &&
               indexedSymbol->kind != ast::SymbolKind::Package) {
            if (auto* body = indexedSymbol->as_if<ast::InstanceBodySymbol>()) {
                indexedSymbol = &body->getDefinition();
                break;
            }
            auto* parent = indexedSymbol->getParentScope();
            indexedSymbol = parent ? &parent->asSymbol() : nullptr;
        }
        const bool hasDuplicates = indexedSymbol &&
                                   m_indexer.getFilesForSymbol(indexedSymbol->name).size() > 1;

        // Helper to process referencing files with a given finder function
        auto processReferencingFiles = [&](std::string_view name, auto&& finder) {
            for (const auto& filePath : m_indexer.getFilesReferencingSymbol(name)) {
                ctx.throwIfCancelled("while finding references");
                if (targetDoc && filePath == targetDoc->getURI().getPath())
                    continue;

                URI fileUri = URI::fromFile(filePath.string());
                auto fileDoc = getDocument(fileUri);
                if (fileDoc) {
                    getIncludeContext(fileUri, nullptr, ctx);
                    if (hasExplicitContextError(fileUri))
                        continue;
                    finder(fileDoc->getSyntaxTree(ctx)->getMetadata(), fileUri);
                }
                else {
                    ctx.error("No doc found for {}", filePath.string());
                }
            }
        };

        // Add refs in declaration file, and remove declaration if requested
        if (targetDoc) {
            auto targetAnalysis = targetDoc->getAnalysis(ctx);
            targetAnalysis->addLocalReferences(references, targetSymbol->location, targetName, ctx);
            if (auto declaration = physicalMemberDeclaration(*targetSymbol, sm)) {
                declarations.push_back(*declaration);
                if (includeDeclaration && std::ranges::none_of(references, [&](const auto& r) {
                        return r.uri == declaration->uri && r.range == declaration->range;
                    }))
                    references.insert(references.begin() + existingReferenceCount, *declaration);
            }
            if (!includeDeclaration) {
                auto targetLspLoc = lsp::Location{
                    .uri = URI::fromFile(sm.getFullPath(targetLoc.buffer())),
                    .range = toRange(SourceRange(targetLoc, targetLoc + targetSymbol->name.size()),
                                     sm),
                };
                declarations.push_back(targetLspLoc);
                references.erase(std::remove_if(references.begin(), references.end(),
                                                [&](const lsp::Location& loc) {
                                                    return loc.uri == targetLspLoc.uri &&
                                                           loc.range == targetLspLoc.range;
                                                }),
                                 references.end());
            }
        }

        // Add global references
        switch (targetSymbol->kind) {
            case ast::SymbolKind::Instance: {
                processReferencingFiles(
                    targetSymbol->as<ast::InstanceSymbol>().getDefinition().name,
                    findModuleReferencesInDocument);
            } break;
            case ast::SymbolKind::InstanceBody: {
                processReferencingFiles(
                    targetSymbol->as<ast::InstanceBodySymbol>().getDefinition().name,
                    findModuleReferencesInDocument);
            } break;
            case ast::SymbolKind::Definition: {
                const auto& definition = targetSymbol->as<ast::DefinitionSymbol>();
                if (definition.definitionKind == ast::DefinitionKind::Interface) {
                    processReferencingFiles(definition.name, findInterfaceReferencesInDocument);
                }
                else {
                    processReferencingFiles(definition.name, findModuleReferencesInDocument);
                }
            } break;
            case ast::SymbolKind::Package: {
                processReferencingFiles(targetName, findPkgReferencesInDocument);
            } break;
            default: {
                if (targetSymbol->getParentScope() == nullptr ||
                    targetSymbol->getParentScope()->asSymbol().getParentScope() == nullptr) {
                    ctx.error(
                        "Target symbol {}: {} has no parent scope, missed kind case for global "
                        "symbol",
                        targetName, toString(targetSymbol->kind));
                    break;
                }
                auto& parentSymbol = targetSymbol->getParentScope()->asSymbol();
                auto& gParentSymbol = parentSymbol.getParentScope()->asSymbol();
                if (gParentSymbol.kind == ast::SymbolKind::CompilationUnit) {
                    // Package and module members
                    addMemberReferences(references, parentSymbol, *targetSymbol, false, ctx);
                }
                else if (gParentSymbol.kind == ast::SymbolKind::Package &&
                         ast::Type::isKind(parentSymbol.kind)) {
                    // submembers in the case of structs and enums
                    addMemberReferences(references, gParentSymbol, *targetSymbol, true, ctx);
                }
                else if (targetLoc.buffer() != target.analysisBuffer) {
                    target.analysis->addLocalReferences(references, targetSymbol->location,
                                                        targetName, ctx);
                }
            }
        }

        if (hasDuplicates) {
            const auto targetLocation = toOriginalLocation(SourceRange(targetLoc, targetLoc), sm);
            auto begin = references.begin() + existingReferenceCount;
            references.erase(
                std::remove_if(
                    begin, references.end(),
                    [&](const auto& reference) {
                        ctx.throwIfCancelled("while matching reference declarations");
                        auto info = getDefinitionInfoAt(reference.uri, reference.range.start);
                        if (!info)
                            return true;
                        auto definitions = info->getDefinitionLspLinks();
                        return std::ranges::none_of(definitions, [&](const auto& definition) {
                            return definition.targetUri == targetLocation.uri &&
                                   definition.targetSelectionRange.start ==
                                       targetLocation.range.start;
                        });
                    }),
                references.end());
        }

        const auto newReferenceEnd = references.size();
        for (size_t i = existingReferenceCount; i < newReferenceEnd; i++) {
            ctx.throwIfCancelled("while resolving reference components");
            auto referenceDoc = getDocument(references[i].uri);
            if (!referenceDoc || !referenceDoc->hasAnalysis())
                continue;

            auto referenceAnalysis = referenceDoc->getAnalysis(ctx);
            auto referenceLoc = toSourceLocation(referenceAnalysis->getBuffer(),
                                                 references[i].range.start, sm);
            if (!referenceLoc)
                continue;

            auto* referenceToken = referenceAnalysis->syntaxes.getWordTokenAt(*referenceLoc);
            if (!referenceToken)
                continue;

            // Tied declarations and multi-symbol tokens join the same reference component.
            addTargetsAt(referenceDoc, referenceAnalysis, referenceToken);
        }

        auto output = references.begin() + existingReferenceCount;
        for (auto it = output; it != references.end(); ++it) {
            auto duplicate = std::any_of(references.begin(),
                                         references.begin() + existingReferenceCount,
                                         [&](const lsp::Location& existing) {
                                             return existing.uri == it->uri &&
                                                    existing.range == it->range;
                                         });
            if (!duplicate) {
                if (output != it)
                    *output = std::move(*it);
                ++output;
            }
        }
        references.erase(output, references.end());
    }

    // Cross-document discovery can append declarations after the local pass.
    // Apply declaration filtering and deduplication to the completed graph.
    auto key = [](const auto& location) {
        return std::tuple(location.uri.str(), location.range.start.line,
                          location.range.start.character, location.range.end.line,
                          location.range.end.character);
    };
    using LocationKey = decltype(key(references.front()));
    std::set<LocationKey> declarationKeys, referenceKeys;
    if (!includeDeclaration)
        for (const auto& declaration : declarations)
            declarationKeys.insert(key(declaration));
    std::vector<lsp::Location> uniqueReferences;
    for (auto& reference : references) {
        auto location = key(reference);
        if (!declarationKeys.contains(location) && referenceKeys.insert(std::move(location)).second)
            uniqueReferences.push_back(std::move(reference));
    }
    return uniqueReferences.empty() ? std::nullopt
                                    : std::make_optional(std::move(uniqueReferences));
}

std::optional<lsp::WorkspaceEdit> ServerDriver::getDocRename(const URI& uri,
                                                             const lsp::Position& position,
                                                             std::string_view newName,
                                                             const lsp::RequestContext& ctx) {
    // Reuse getDocReferences to find all locations (including declaration)
    auto references = getDocReferences(uri, position, /* includeDeclaration */ true, ctx);
    if (!references || references->empty()) {
        return std::nullopt;
    }

    // Group edits by URI
    std::unordered_map<std::string, std::vector<lsp::TextEdit>> changes;

    for (const auto& loc : *references) {
        ctx.checkpoint("during rename edit collection");
        requireFixedScopeQueryCoordinates(loc.uri);
        lsp::TextEdit edit{
            .range = loc.range,
            .newText = std::string(newName),
        };
        changes[loc.uri.str()].push_back(edit);
    }

    ctx.checkpoint("before publishing rename edits");
    return lsp::WorkspaceEdit{.changes = std::move(changes)};
}

void ServerDriver::publishInactiveRegions(SlangDoc& doc, const lsp::RequestContext& ctx,
                                          std::shared_ptr<ShallowAnalysis> analysis) {
    if (!client.capabilities.inactiveRegionsSupported ||
        m_fixedScopeEditorTexts.contains(doc.getURI()))
        return;

    ctx.throwIfCancelled("before collecting inactive regions");
    auto regions = doc.getInactiveRegions(ctx, std::move(analysis));
    ctx.info("Collected {} inactive regions for {}", regions.size(), doc.getWsRelativePath());
    ctx.throwIfCancelled("before publishing inactive regions");

    client.onTextDocumentInactiveRegions(lsp::InactiveRegionsParams{
        .uri = doc.getURI(),
        .regions = std::move(regions),
    });
}

} // namespace server
