//------------------------------------------------------------------------------
// ServerDriver.cpp
// Implementation of server driver class for processing syntax trees
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "ServerDriver.h"

#include "Indexer.h"
#include "ServerDiagClient.h"
#include "SystemTaskDocs.h"
#include "ast/ServerCompilation.h"
#include "ast/ServerCompilationAnalysis.h"
#include "ast/TrustedUvmLibrary.h"
#include "completions/CompletionDispatch.h"
#include "diagnostics/DiagnosticSnapshotCodec.h"
#include "document/DocumentEditTransaction.h"
#include "document/DocumentEdits.h"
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
#include <limits>
#include <map>
#include <memory>
#include <queue>
#include <set>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Symbol.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/symbols/ClassSymbols.h"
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
#include "slang/text/CharInfo.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/OS.h"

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
            Bag values{bag.getOrDefault<parsing::LexerOptions>(),
                             bag.getOrDefault<parsing::PreprocessorOptions>(),
                             bag.getOrDefault<parsing::ParserOptions>(),
                             bag.getOrDefault<ast::CompilationOptions>(),
                             bag.getOrDefault<driver::SourceOptions>(),
                             bag.getOrDefault<analysis::AnalysisOptions>()};
            if (const auto* registry = bag.get<ast::ConfiguredSystemSubroutines>())
                values.set(*registry);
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

    auto buildDocuments = newDriver->m_configuredUnits;
    if (buildDocuments.empty()) {
        buildDocuments.reserve(newDriver->docs.size());
        for (const auto& entry : newDriver->docs)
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
        newDriver->m_configLoaded &&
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

    // Opening an includer can supply scope to files that were opened before it.
    // Limit the refresh to actual include occurrences and a changed owner.
    auto tree = doc->getCachedSyntaxTree();
    bool hasPackage = false;
    std::unordered_set<std::filesystem::path> exploreIncludes;
    if (tree) {
        for (const auto& [node, _] : tree->getMetadata().nodeMeta) {
            if (node->kind == syntax::SyntaxKind::PackageDeclaration) {
                hasPackage = true;
                break;
            }
        }
        if (m_openDocs.size() > 1 && !comp && !hasConfiguredCompilationInputs() &&
            !hasSourceContextHints() && getExplorePreincludeBuffers(doc->getBuffer()).empty()) {
            for (const auto& include : tree->getIncludeDirectives()) {
                if (include.buffer)
                    exploreIncludes.insert(sm.getFullPath(include.buffer.id));
            }
        }
    }
    if (hasPackage || !exploreIncludes.empty()) {
        for (const auto& openUri : m_openDocs) {
            if (openUri == uri)
                continue;
            auto openDoc = docs.find(openUri);
            if (openDoc == docs.end())
                continue;
            const auto path = sm.getFullPath(openDoc->second->getBuffer());
            const bool included = exploreIncludes.contains(path);
            if (!hasPackage && !included)
                continue;
            auto previous = openDoc->second->getCachedAnalysisTree();
            auto context = getIncludeContext(openUri, previous.get());
            bool changedToOpenedRoot = context && context->tree != previous &&
                                       sm.getFullPath(
                                           context->tree->getSourceBufferIds().front()) ==
                                           sm.getFullPath(doc->getBuffer());
            if (!context && included && tree != previous) {
                auto contexts = getIncludeContexts(path, true);
                changedToOpenedRoot = !contexts.empty() && contexts.front().source == doc;
            }
            if (changedToOpenedRoot) {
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

std::shared_ptr<SlangDoc> ServerDriver::tryGetDocument(const URI& requested) {
    const auto& uri = client.documentIdentity(requested);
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

namespace {
using SymbolNamespace = Indexer::SymbolNamespace;

struct DependencyNames {
    struct Declaration {
        bool package = false;
        bool designUnit = false;
        bool classType = false;
    };
    flat_hash_map<std::string_view, Declaration> names;

    void addDeclarations(const parsing::ParserMetadata& metadata) {
        for (const auto& [declaration, _] : metadata.nodeMeta) {
            auto name = declaration->header->name.valueText();
            if (name.empty() || (declaration->parent &&
                                 declaration->parent->kind != syntax::SyntaxKind::CompilationUnit))
                continue;
            add(name, declaration->kind == syntax::SyntaxKind::PackageDeclaration
                          ? SymbolNamespace::Package : SymbolNamespace::DesignUnit);
        }
        for (auto* declaration : metadata.classDecls) {
            if (!declaration->name.valueText().empty())
                names[declaration->name.valueText()].classType = true;
        }
    }

    bool contains(std::string_view name, SymbolNamespace space) const {
        auto it = names.find(name);
        return it != names.end() &&
               (space == SymbolNamespace::Any ||
                (space == SymbolNamespace::Package ? it->second.package : it->second.designUnit));
    }

    bool hasClass(std::string_view name) const {
        auto it = names.find(name);
        return it != names.end() && it->second.classType;
    }

    void add(std::string_view name, SymbolNamespace space) {
        auto& entry = names[name];
        if (space == SymbolNamespace::Package)
            entry.package = true;
        else if (space == SymbolNamespace::DesignUnit)
            entry.designUnit = true;
    }
};

void visitDependencies(const parsing::ParserMetadata& metadata, const DependencyNames& declared,
                       bool includePortNames,
                       function_ref<void(parsing::Token, SymbolNamespace)> load) {
    for (auto* instance : metadata.globalInstances)
        load(instance->type, SymbolNamespace::DesignUnit);
    for (auto* name : metadata.classPackageNames) {
        if (!declared.hasClass(name->identifier.valueText()))
            load(name->identifier, SymbolNamespace::Package);
    }
    for (auto* declaration : metadata.packageImports)
        for (auto* item : declaration->items)
            load(item->package, SymbolNamespace::Package);
    for (auto* type : metadata.virtualInterfaceTypes)
        load(type->name, SymbolNamespace::DesignUnit);
    if (includePortNames) {
        for (auto* port : metadata.interfacePorts)
            load(port->nameOrKeyword, SymbolNamespace::DesignUnit);
        for (auto* type : metadata.namedPortTypes)
            load(type->identifier, SymbolNamespace::Any);
    }
}
} // namespace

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
    DependencyNames knownNames;
    flat_hash_map<std::string_view, std::shared_ptr<syntax::SyntaxTree>> packageProviders;
    flat_hash_set<std::string> processedFiles;

    treesToProcess.push(tree);
    auto noteDeclarations = [&](const std::shared_ptr<syntax::SyntaxTree>& syntaxTree) {
        const auto& metadata = syntaxTree->getMetadata();
        knownNames.addDeclarations(metadata);
        for (const auto& [declaration, _] : metadata.nodeMeta) {
            if (declaration->kind == syntax::SyntaxKind::PackageDeclaration)
                packageProviders.try_emplace(declaration->header->name.valueText(), syntaxTree);
        }
    };
    noteDeclarations(tree);

    while (!treesToProcess.empty()) {
        ctx.checkpoint("during dependency traversal");
        auto currentTree = treesToProcess.front();
        treesToProcess.pop();

        auto& meta = currentTree->getMetadata();

        const SourceContextImportHints* importHints = nullptr;
        auto loadDependency = [&](parsing::Token token, SymbolNamespace space) {
            auto name = token.valueText();
            if (name.empty())
                return;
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
                if (space != SymbolNamespace::DesignUnit && !importHints->imports.empty())
                    dependencyTree =
                        getHintedPackageTree(currentTree, *importHints, name, *target, hinted, ctx);
            }
            if (hinted && !dependencyTree)
                return;
            if (hinted)
                space = SymbolNamespace::Package;
            if (knownNames.contains(name, space)) {
                if (hinted) {
                    auto provider = packageProviders.find(name);
                    if (provider != packageProviders.end() && provider->second != dependencyTree)
                        addExplicitContextError(
                            *target,
                            "Package source directive conflicts with the selected provider: " +
                                std::string(name));
                }
                return;
            }
            knownNames.add(name, space);
            std::string filePath;
            if (dependencyTree)
                filePath = sm.getFullPath(dependencyTree->getSourceBufferIds().front()).string();
            else {
                auto symbolLoc = m_indexer.getNearestSymbolLoc(
                    name, sm.getFullPath(currentTree->getSourceBufferIds().front()), space);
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
                noteDeclarations(dependencyTree);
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

        visitDependencies(meta, knownNames, true, loadDependency);
    }

    return result;
}

std::vector<std::shared_ptr<syntax::SyntaxTree>> ServerDriver::getDependentTrees(
    std::shared_ptr<syntax::SyntaxTree> tree, bool fullHierarchy, const lsp::RequestContext& ctx) {

    std::vector<std::shared_ptr<syntax::SyntaxTree>> result;
    std::queue<std::shared_ptr<syntax::SyntaxTree>> treesToProcess;
    DependencyNames knownNames;
    flat_hash_set<const syntax::SyntaxTree*> processedTrees{tree.get()};
    std::unordered_set<std::filesystem::path> processedFiles;
    for (auto buffer : tree->getSourceBufferIds())
        processedFiles.insert(sm.getFullPath(buffer));

    treesToProcess.push(tree);
    knownNames.addDeclarations(tree->getMetadata());

    while (!treesToProcess.empty()) {
        ctx.checkpoint("during dependency traversal");
        auto currentTree = treesToProcess.front();
        treesToProcess.pop();

        auto& meta = currentTree->getMetadata();

        auto loadDependency = [&](parsing::Token token, SymbolNamespace space) {
            ctx.checkpoint("before indexed dependency syntax");
            auto name = token.valueText();
            if (name.empty() || knownNames.contains(name, space))
                return;

            const auto& source = sm.getFullPath(sm.getFullyExpandedLoc(token.location()).buffer());
            auto symbolLoc = m_indexer.getNearestSymbolLoc(name, source, space);
            if (!symbolLoc)
                return;
            knownNames.add(name, space);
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
                knownNames.addDeclarations(dependencyTree->getMetadata());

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
        visitDependencies(meta, knownNames, !fullHierarchy, loadDependency);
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

std::optional<DefinitionInfo> ServerDriver::traceNestedMacroDefinitions(
    const ShallowAnalysis& analysis, const parsing::Token& token, const lsp::RequestContext& ctx) {
    if (isFrozenSourcesEnabled() || hasExplorePreincludes() || !sm.isFileLoc(token.location()))
        return {};
    auto context = getMacroTraceContext(analysis, ctx);
    if (!context)
        return {};
    const auto& tree = context->tree;
    const SourceLocation sourceToken(context->buffer, token.location().offset());
    const auto sourceIds = tree->getSourceBufferIds();
    const auto predefineIds = tree->getPredefineBufferIds();
    if (&tree->sourceManager() != &sm ||
        std::ranges::find(sourceIds, sourceToken.buffer()) == sourceIds.end() ||
        tree->getSourceLibrary() || tree->isLibraryUnit ||
        tree->options().get<syntax::PrecompiledUvmSyntax>() ||
        std::ranges::any_of(m_configuredUnits, [&](const auto& unit) {
            return unit->getCachedSyntaxTree() == tree && unit->requiresNativeReplay();
        })) {
        return {};
    }

    auto parseOptions = tree->options();
    auto pp = parseOptions.getOrDefault<parsing::PreprocessorOptions>();
    if (pp.bufferChangeCB || pp.rejectExpandedDirectives || !hasValidBuffers(sm, tree))
        return {};
    if (std::ranges::any_of(sourceIds, [&](BufferID id) {
            return !id.valid() || isFixedSemanticSource(sm.getFullPath(id));
        })) {
        return {};
    }

    // Refuse detached/inherited definitions whose initial environment was not supplied
    // by the ordinary source roots or the recorded command-line predefines.
    std::vector<BufferID> graph(sourceIds.begin(), sourceIds.end());
    graph.insert(graph.end(), predefineIds.begin(), predefineIds.end());
    const flat_hash_set<BufferID> ownBuffers(graph.begin(), graph.end());
    const auto external = [&](const syntax::DefineDirectiveSyntax* definition) {
        if (!definition)
            return false;
        auto location = sm.getFullyOriginalLoc(definition->name.location());
        return location && location != SourceLocation::NoLocation &&
               !ownBuffers.contains(location.buffer());
    };
    if (std::ranges::any_of(tree->getDefinedMacros(), external) ||
        std::ranges::any_of(tree->getMacroRefs(), [&](const auto& ref) {
            return external(ref.definition);
        })) {
        return {};
    }

    try {
        auto cwd = sm.beginFastCwdPhase();
        ctx.checkpoint("before capturing nested macro provenance inputs");
        auto captured = sm.capturePinnedSnapshot(graph);
        SourceManager::ValidatedSnapshot snapshot(std::move(captured.metadata),
                                                  std::move(captured.bytes));
        SourceManager replay;
        replay.loadSnapshot(snapshot);
        const std::span<const uint32_t> fileIds = snapshot.get().graphFileIds;
        std::vector<SourceBuffer> roots;
        // The preprocessor pushes the ordered roots in reverse before reading them.
        for (size_t i = sourceIds.size(); i > 0; --i) {
            const auto id = sourceIds[i - 1];
            if (!sm.getIncludedFrom(id))
                roots.push_back(replay.createRootBuffer(fileIds[i - 1], sm.getSortKey(id)));
        }
        if (roots.empty())
            return {};

        const auto sameUse = [&](SourceLocation actual) {
            auto expected = sourceToken;
            actual = replay.getFullyOriginalLoc(actual);
            while (actual && expected) {
                if (actual.offset() != expected.offset() ||
                    replay.getFullPath(actual.buffer()) != sm.getFullPath(expected.buffer()))
                    return false;
                const auto actualParent = replay.getIncludedFrom(actual.buffer());
                const auto expectedParent = sm.getIncludedFrom(expected.buffer());
                if (!actualParent && !expectedParent)
                    return replay.getSortKey(actual.buffer()) == sm.getSortKey(expected.buffer());
                actual = replay.getFullyExpandedLoc(actualParent);
                expected = sm.getFullyExpandedLoc(expectedParent);
            }
            return false;
        };
        std::vector<const syntax::DefineDirectiveSyntax*> definitions;
        flat_hash_set<const syntax::DefineDirectiveSyntax*> seen;
        pp.trackMacroHistory = false;
        pp.trackMacroAccesses = false;
        pp.captureUvmPrefix = false;
        pp.macroExpansionObserver = [&](parsing::Token use, const auto& definition) {
            if (use.rawText() == token.rawText() && sameUse(use.location()) &&
                seen.insert(&definition).second)
                definitions.push_back(&definition);
        };
        parseOptions.set(std::move(pp));
        DisposableParseRequest request(ctx, true);
        request.apply(parseOptions);
        replay.setSnapshotGeneratedSequence(fileIds.subspan(sourceIds.size()));
        auto parsed = syntax::SyntaxTree::fromBuffers(roots, replay, parseOptions);
        replay.finishSnapshotGeneratedSequence();
        if (!replay.matchesSnapshotSourceGraph(parsed->getSourceBufferIds(),
                                               fileIds.first(sourceIds.size())))
            return {};
        cwd.finish();

        std::vector<DefinitionInfo::Target> targets;
        const auto predefines = parsed->getPredefineBufferIds();
        for (const auto* definition : definitions) {
            ctx.checkpoint("during nested macro provenance rendering");
            const auto name = definition->name;
            const auto location = replay.getFullyExpandedLoc(name.location());
            const auto& path = replay.getFullPath(location.buffer());
            if (!path.empty() && !path.filename().string().starts_with('<')) {
                auto source = DefinitionInfo::SyntaxTarget::fromNode(definition, name, replay);
                for (auto& link : source.getDefinition(replay))
                    targets.emplace_back(DefinitionInfo::NestedMacroTarget{
                        token, std::move(link), definition->toString()});
            }
            else if (std::ranges::find(predefines, location.buffer()) != predefines.end()) {
                if (const auto* origin = driver.getPredefineOrigin(name.valueText());
                    origin && origin->nameRange != SourceRange::NoLocation) {
                    const auto link = toOriginalLocation(origin->nameRange, sm);
                    targets.emplace_back(DefinitionInfo::NestedMacroTarget{
                        token, {.targetUri = link.uri, .targetRange = link.range,
                                .targetSelectionRange = link.range}, definition->toString()});
                }
            }
        }
        if (!targets.empty())
            return DefinitionInfo{sm, std::move(targets)};
    }
    catch (const lsp::RequestCancelled&) {
        throw;
    }
    catch (const std::exception& error) {
        ctx.info("Nested macro provenance unavailable: {}", error.what());
    }
    return {};
}

std::optional<DefinitionInfo> ServerDriver::getMacroDefinitionInfo(
    const ShallowAnalysis& analysis, const parsing::Token& token,
    const syntax::SyntaxNode& referenceSyntax, const lsp::RequestContext& ctx) {
    if (referenceSyntax.kind == syntax::SyntaxKind::DefineDirective &&
        token.directiveKind() == syntax::SyntaxKind::MacroUsage)
        return traceNestedMacroDefinitions(analysis, token, ctx);

    std::vector<const syntax::DefineDirectiveSyntax*> macroDefs;
    auto addMacroDef = [&](const syntax::DefineDirectiveSyntax* definition) {
        if (definition && std::ranges::find(macroDefs, definition) == macroDefs.end())
            macroDefs.push_back(definition);
    };
    if (auto it = analysis.macroUsageDefinitions.find(&referenceSyntax);
        it != analysis.macroUsageDefinitions.end())
        addMacroDef(it->second);

    // Undefined conditional operands have no target at this preprocessing point.
    if (macroDefs.empty() &&
        referenceSyntax.kind == syntax::SyntaxKind::NamedConditionalDirectiveExpression)
        return {};

    // The workspace index can supply ordinary usages with definitions that are not part
    // of the current shallow compilation.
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
            const auto* origin = driver.getPredefineOrigin(nameToken.valueText());
            macroDefinition = DefinitionInfo::CommandLineDefineTarget{
                nameToken, origin ? origin->commandFile.string() : std::string{},
                origin ? origin->nameRange : SourceRange::NoLocation};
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

    const auto* configCell = declSyntax->as_if<syntax::ConfigCellIdentifierSyntax>();
    const bool configLibrary = (configCell && &configCell->library == declTok) ||
                               declSyntax->kind == syntax::SyntaxKind::ConfigLiblist;
    if (configLibrary && declTok->kind == parsing::TokenKind::Identifier) {
        std::vector<DefinitionInfo::Target> targets;
        for (const auto& tree : driver.sourceLoader.getLibraryMaps()) {
            ctx.checkpoint("during configuration library lookup");
            for (auto* member : tree->root().as<syntax::LibraryMapSyntax>().members) {
                auto* library = member->as_if<syntax::LibraryDeclarationSyntax>();
                if (library && library->name.valueText() == declTok->valueText()) {
                    targets.emplace_back(DefinitionInfo::LibraryTarget{
                        DefinitionInfo::SyntaxTarget::fromNode(library, library->name, sm)});
                }
            }
        }
        return targets.empty() ? std::nullopt
                               : std::optional(DefinitionInfo{sm, std::move(targets)});
    }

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

    if (const auto* define = declSyntax->as_if<syntax::DefineDirectiveSyntax>();
        define && define->formalArguments &&
        std::ranges::find(define->body, *declTok) != define->body.end()) {
        for (const auto* formal : define->formalArguments->args) {
            if (formal->name.valueText() == declTok->valueText()) {
                return DefinitionInfo{sm, DefinitionInfo::MacroFormalTarget{
                                              DefinitionInfo::SyntaxTarget{formal, formal->name}}};
            }
        }
    }

    if (auto binding = analysis->getExternFormalBinding(*declTok, *declSyntax)) {
        auto target = DefinitionInfo::SyntaxTarget::fromNode(binding->prototypeDeclaration,
                                                            binding->prototypeName, sm);
        return DefinitionInfo{sm, DefinitionInfo::SymbolTarget{.syntaxes = {std::move(target)},
                                                               .symbol = binding->symbol,
                                                               .analysis = analysis}};
    }

    if (declTok->kind == parsing::TokenKind::NewKeyword &&
        declSyntax->kind == syntax::SyntaxKind::ConstructorName) {
        const auto* parent = declSyntax->parent.get();
        if (parent && parent->kind == syntax::SyntaxKind::ScopedName)
            parent = parent->parent.get();
        if (const auto* constructor = parent ? parent->as_if<syntax::NewClassExpressionSyntax>()
                                             : nullptr) {
            const auto* type = analysis->getConstructedType(*constructor);
            if (type && type->kind == ast::SymbolKind::CovergroupType) {
                return DefinitionInfo{sm, DefinitionInfo::SymbolTarget{.symbol = type,
                                                                       .analysis = analysis}};
            }
        }
    }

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
        auto& compilation = *analysis->getCompilation();
        using Kind = DefinitionInfo::SystemSubroutineTarget::Kind;
        if (knownName == parsing::KnownSystemName::Unknown) {
            const auto* configured = compilation.getSystemSubroutine(declTok->valueText());
            if (!configured || configured->getConfiguredSignature().empty())
                return {};

            const auto label = configured->getConfiguredSignature();
            lsp::SignatureInformation signature{
                .label = std::string(label),
                .parameters = std::vector<lsp::ParameterInformation>{}};
            for (auto& parameter : getSystemParameters(configured->name, label))
                signature.parameters->push_back({.label = std::move(parameter.label)});
            const auto kind = configured->kind == ast::SubroutineKind::Task ? Kind::Task
                                                                          : Kind::Function;
            return DefinitionInfo{sm, DefinitionInfo::SystemSubroutineTarget{
                                          *declTok, nullptr, kind, std::move(signature)}};
        }

        auto* sub = compilation.getSystemSubroutine(knownName);
        auto* sysDoc = analysis->getBuiltinCallDoc(*declTok);
        if (!sub || !sysDoc)
            return {};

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
            sm.getFullyOriginalLoc(getReferenceDeclarationLocation(*left)) !=
                sm.getFullyOriginalLoc(getReferenceDeclarationLocation(*right))) {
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
                    getReferenceDeclarationLocation(*existing.symbol) ==
                        getReferenceDeclarationLocation(*symbol)) ||
                   symbolsEquivalent(existing.symbol, symbol);
        });
        if (duplicate != symbols.end()) {
            duplicate->renderInterfaceConnection |= renderInterfaceConnection;
        }
        else {
            symbols.push_back({symbol, symbolAnalysis, renderInterfaceConnection});
        }
    };

    auto configuredSymbols = analysis->getConfigSymbolsAtToken(*declTok, *declSyntax);
    const auto pathTerminals = analysis->getPathPulseTerminals(*declTok);
    const bool isPathTerminal = std::ranges::any_of(pathTerminals, [&](const auto& terminal) {
        return terminal.range.contains(*loc);
    });
    auto localSymbols = configuredSymbols
                            ? std::move(*configuredSymbols)
                            : analysis->getBoundProviderSymbolsAtToken(*declTok, *declSyntax);
    if (isPathTerminal) {
        localSymbols.clear();
        for (const auto& terminal : pathTerminals) {
            if (terminal.symbol && terminal.range.contains(*loc))
                localSymbols.push_back(terminal.symbol);
        }
        if (localSymbols.empty())
            return {};
    }
    const bool hasBoundProvider = isPathTerminal || configuredSymbols.has_value() ||
                                  !localSymbols.empty();
    if (!hasBoundProvider)
        localSymbols = analysis->getSymbolsAtToken(declTok);
    // Lightweight selector lookup can only see the synthesized class setter.
    // The built-in docs also recognize the getter on a random class variable.
    const bool hasOnlyRandModeSetters =
        declTok->valueText() == "rand_mode" && std::ranges::all_of(localSymbols, [](auto* symbol) {
            return symbol->kind == ast::SymbolKind::Subroutine && !symbol->getSyntax();
        });
    if (localSymbols.empty() || hasOnlyRandModeSetters) {
        std::optional<lsp::SignatureInformation> boundSignature;
        parsing::Token declaration;
        if (const auto* doc = analysis->getBuiltinCallDoc(*declTok, &boundSignature, &declaration)) {
            using Kind = DefinitionInfo::SystemSubroutineTarget::Kind;
            auto kind = declTok->valueText() == "randomize" &&
                                doc == getSystemTaskDoc(parsing::KnownSystemName::Randomize)
                            ? Kind::Function
                            : Kind::Method;
            return DefinitionInfo{sm, DefinitionInfo::SystemSubroutineTarget{
                                          *declTok, doc, kind, std::move(boundSignature),
                                          declaration}};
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
        if (auto* port = symbol->as_if<ast::InterfacePortSymbol>(); port && !hasBoundProvider) {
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
    bool searchIndex = !hasBoundProvider &&
                       (localSymbols.empty() || (hasTopLevelResolution && !hasLocalTopLevelResolution));
    if (searchIndex) {
        const auto* hierarchy = declSyntax->as_if<syntax::HierarchyInstantiationSyntax>();
        const auto* scoped = declSyntax->parent
                                 ? declSyntax->parent->as_if<syntax::ScopedNameSyntax>() : nullptr;
        const auto* importedPackage = declSyntax->as_if<syntax::PackageImportItemSyntax>();
        auto space = SymbolNamespace::Any;
        if (hierarchy && hierarchy->type == *declTok)
            space = SymbolNamespace::DesignUnit;
        else if ((scoped && scoped->left == declSyntax &&
                  scoped->separator.kind == parsing::TokenKind::DoubleColon) ||
                 (importedPackage && importedPackage->package == *declTok))
            space = SymbolNamespace::Package;
        auto matchesResolvedKind = [&](const ast::Symbol* candidate) {
            if (space == SymbolNamespace::DesignUnit && candidate->kind == ast::SymbolKind::Package)
                return false;
            if (space == SymbolNamespace::Package && candidate->kind != ast::SymbolKind::Package)
                return false;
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
                                                      doc->getURI().getPath(), space);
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
        if (auto* port = getExplicitNonAnsiPort(*symbol))
            return DefinitionInfo::SyntaxTarget::fromNode(port, port->name, sm);
        auto* symSyntax = symbol->getSyntax();
        if (symbol->kind == ast::SymbolKind::PrimitivePort && symSyntax) {
            if (auto* output = symSyntax->as_if<syntax::UdpOutputPortDeclSyntax>())
                return DefinitionInfo::SyntaxTarget::fromNode(output, output->name, sm);
        }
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
            const auto* parent = symbol->getParentScope();
            if (hasBuiltinHover && symbol->location.buffer() == symbolAnalysis->getBuffer() &&
                (!parent || parent->asSymbol().kind != ast::SymbolKind::Coverpoint)) {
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
                     kind == ast::SymbolKind::CoverCross || kind == ast::SymbolKind::CoverCrossBody ||
                     kind == ast::SymbolKind::Coverpoint)) {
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
        const auto* parameter = symbol->as_if<ast::ParameterSymbol>();
        const bool iterationValue = parameter && parameter->isFromGenvar() &&
            std::ranges::any_of(localSymbols, [](const auto* local) {
                return local->kind == ast::SymbolKind::Genvar;
            });
        if (!hasBuiltinHover && !iterationValue) {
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
        auto* designSymbol = hasBoundProvider || hasBuiltinHover || iterationValue ||
                                     symbol->kind == ast::SymbolKind::Definition ||
                                     getExplicitNonAnsiPort(*symbol)
                                 ? nullptr
                                 : symbolAnalysis->getDesignSymbol(*symbol);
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
        if (const auto* use = node->as_if<syntax::MacroUsageSyntax>()) {
            const auto* args = use->args;
            if (!args || args->openParen.location() >= *location ||
                (!args->closeParen.isMissing() && args->closeParen.location() < *location)) {
                continue;
            }
            const auto found = analysis->macroUsageDefinitions.find(use);
            if (found == analysis->macroUsageDefinitions.end() || !found->second ||
                !found->second->formalArguments) {
                continue;
            }

            const auto& formals = found->second->formalArguments->args;
            lsp::SignatureInformation signature;
            signature.label = fmt::format("`{}(", found->second->name.rawText());
            auto& parameters = signature.parameters.emplace();
            for (const auto* formal : formals) {
                if (!parameters.empty())
                    signature.label += ", ";
                std::string label(formal->name.rawText());
                if (const auto* value = formal->defaultValue) {
                    label += " =";
                    if (!value->tokens.empty()) {
                        label += ' ';
                        label += sm.getSourceText({value->tokens.front().range().start(),
                                                  value->tokens.back().range().end()});
                    }
                }
                signature.label += label;
                parameters.push_back({.label = std::move(label)});
            }
            signature.label += ')';
            lsp::SignatureHelp help{.activeSignature = 0};
            if (!parameters.empty()) {
                size_t active = 0;
                for (size_t i = 0; i < args->args.getChildCount(); ++i) {
                    auto child = args->args.getChild(i);
                    if (child.isToken() && child.token().kind == parsing::TokenKind::Comma &&
                        child.token().location() < *location) {
                        ++active;
                    }
                }
                help.activeParameter = lsp::uint(std::min(active, parameters.size() - 1));
            }
            help.signatures.push_back(std::move(signature));
            return help;
        }
        else if (const auto* list = node->as_if<syntax::ArgumentListSyntax>()) {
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
            else if (const auto* task = parent ? parent->as_if<syntax::ElabSystemTaskSyntax>()
                                               : nullptr) {
                if (auto help = resolve(task->name, list->parameters,
                                        list->openParen, list->closeParen))
                    return help;
            }
            else if (const auto* item = parent ? parent->as_if<syntax::RsProdItemSyntax>()
                                               : nullptr) {
                if (auto help = resolve(item->name, list->parameters, list->openParen,
                                        list->closeParen)) {
                    return help;
                }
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
void collectTransformedMacroArguments(const syntax::SyntaxTree& tree, std::string_view name,
                                      std::vector<lsp::Location>& otherBindings,
                                      const lsp::RequestContext& ctx) {
    const auto& sources = tree.sourceManager();
    for (const auto& reference : tree.getMacroRefs()) {
        ctx.checkpoint("during rename macro argument checks");
        const auto* use = reference.syntax->as_if<syntax::MacroUsageSyntax>();
        if (!use || !use->args || !reference.definition)
            continue;

        SmallVector<SourceRange, 2> operands;
        for (const auto* argument : use->args->args) {
            for (const auto token : argument->tokens) {
                if (token.kind == parsing::TokenKind::Identifier && token.valueText() == name &&
                    sources.isFileLoc(token.location()))
                    operands.push_back(token.range());
            }
        }
        if (operands.empty())
            continue;

        // The same actual can also form another token or a string. An
        // expansion token's single source location cannot prove which actuals
        // are used by those operations, including in a forwarded invocation.
        const bool transformsArguments = std::ranges::any_of(
            reference.definition->body, [](parsing::Token token) {
                using enum parsing::TokenKind;
                return token.kind == MacroPaste || token.kind == MacroQuote ||
                       token.kind == MacroTripleQuote ||
                       (token.kind == Directive &&
                        token.directiveKind() == syntax::SyntaxKind::MacroUsage);
            });
        if (!transformsArguments)
            continue;

        for (const auto& operand : operands)
            otherBindings.push_back(toOriginalLocation(operand, sources));
    }
}

std::optional<SourceRange> physicalIdentifierRange(SourceLocation start, std::string_view name,
                                                    const SourceManager& sources) {
    if (!start || !sources.isFileLoc(start) || name.empty())
        return std::nullopt;
    const auto text = sources.getSourceText(start.buffer());
    if (start.offset() >= text.size())
        return std::nullopt;

    auto spelling = text.substr(start.offset());
    const bool escaped = spelling.starts_with('\\');
    if (escaped)
        spelling.remove_prefix(1);
    if (!spelling.starts_with(name))
        return std::nullopt;
    auto tail = spelling.substr(name.size());
    if (!tail.empty() && tail.front() != '\0' &&
        (escaped ? !isWhitespace(tail.front())
                 : isValidCIdChar(tail.front()) || tail.front() == '$'))
        return std::nullopt;
    return SourceRange(start, start + name.size() + size_t(escaped));
}

std::optional<lsp::Location> physicalMemberDeclaration(const ast::Symbol& symbol,
                                                       const SourceManager& sources,
                                                       bool includeFormal = false) {
    if (symbol.kind != ast::SymbolKind::Field && symbol.kind != ast::SymbolKind::Subroutine &&
        symbol.kind != ast::SymbolKind::MethodPrototype &&
        !(includeFormal && symbol.kind == ast::SymbolKind::FormalArgument))
        return std::nullopt;

    auto start = sources.getFullyOriginalLoc(symbol.location);
    if (auto syntax = symbol.getSyntax();
        syntax && syntax->kind == syntax::SyntaxKind::Declarator) {
        const auto& name = syntax->as<syntax::DeclaratorSyntax>().name;
        start = sources.getFullyOriginalLoc(name.location());
    }
    // Projected fields and imported functions can lack declarations in the
    // current local token index, especially in an invalid-parameter fallback.
    // Only actual physical spellings can participate in reference / rename edits.
    if (auto range = physicalIdentifierRange(start, symbol.name, sources))
        return toOriginalLocation(*range, sources);
    return std::nullopt;
}

const ast::Symbol* getClassMethod(const ast::Symbol& symbol) {
    const auto* method = &symbol;
    if (symbol.kind == ast::SymbolKind::FormalArgument) {
        const auto* scope = symbol.getParentScope();
        if (!scope)
            return nullptr;
        method = &scope->asSymbol();
    }
    if (method->kind != ast::SymbolKind::Subroutine &&
        method->kind != ast::SymbolKind::MethodPrototype)
        return nullptr;
    const auto* scope = method->getParentScope();
    return scope && scope->asSymbol().kind == ast::SymbolKind::ClassType ? method : nullptr;
}

const ast::ConstraintBlockSymbol& getConstraintRoot(const ast::ConstraintBlockSymbol& constraint) {
    const auto* root = &constraint;
    while (const auto* base = root->getOverride())
        root = base;
    return *root;
}

bool canRenameConstraint(const ast::ConstraintBlockSymbol& constraint, std::string_view newName) {
    const auto* ownerScope = constraint.getParentScope();
    const auto* owner = ownerScope ? ownerScope->asSymbol().as_if<ast::ClassType>() : nullptr;
    if (!owner || owner->find(newName))
        return false;
    const auto* baseClass = owner->getBaseClass();
    const auto* declaration = owner->getSyntax();
    const auto* classSyntax = declaration ? declaration->as_if<syntax::ClassDeclarationSyntax>()
                                          : nullptr;
    if ((baseClass && baseClass->isError()) ||
        (!baseClass && classSyntax && classSyntax->extendsClause)) {
        return false;
    }
    const auto* base = constraint.getOverride();
    using Flags = ast::ConstraintBlockFlags;
    if (!base)
        return !constraint.flags.has(Flags::Extends);
    return !constraint.flags.has(Flags::Initial) && !base->flags.has(Flags::Final) &&
           (!base->flags.has(Flags::Pure) ||
            base->flags.has(Flags::Static) == constraint.flags.has(Flags::Static));
}

const ast::MethodPrototypeSymbol* getExternClassMethodPrototype(const ast::Symbol& method) {
    const auto* prototype = method.as_if<ast::MethodPrototypeSymbol>();
    if (const auto* implementation = method.as_if<ast::SubroutineSymbol>())
        prototype = implementation->getPrototype();
    if (!prototype || !prototype->getSyntax() ||
        prototype->getSyntax()->kind != syntax::SyntaxKind::ClassMethodPrototype ||
        prototype->flags.has(ast::MethodFlags::Pure)) {
        return nullptr;
    }
    return prototype;
}

const ast::Symbol* externClassMethodPartner(const ast::Symbol& symbol) {
    const auto* method = getClassMethod(symbol);
    if (!method)
        return nullptr;
    const auto* prototype = getExternClassMethodPrototype(*method);
    if (!prototype)
        return nullptr;
    const auto* implementation = method->as_if<ast::SubroutineSymbol>();
    if (!implementation)
        implementation = prototype->getSubroutine();
    if (!implementation || implementation->getPrototype() != prototype ||
        !implementation->getSyntax() ||
        !implementation->getSyntax()->as_if<syntax::FunctionDeclarationSyntax>()) {
        return nullptr;
    }

    const bool inPrototype = method == prototype;
    if (&symbol == method) {
        if (inPrototype)
            return implementation;
        return prototype;
    }

    const auto prototypeArguments = prototype->getArguments();
    const auto implementationArguments = implementation->getArguments();
    const auto original = inPrototype ? prototypeArguments : implementationArguments;
    const auto partner = inPrototype ? implementationArguments : prototypeArguments;
    const auto argument = std::ranges::find_if(original, [&](const auto* arg) {
        return arg == &symbol;
    });
    if (argument == original.end() || original.size() != partner.size())
        return nullptr;
    const auto* paired = partner[size_t(argument - original.begin())];
    return paired->name == symbol.name && paired->direction == (*argument)->direction
               ? paired
               : nullptr;
}

const ast::Symbol* classMethodReturnVariableOwner(const ast::Symbol& symbol, bool classFamily) {
    if (symbol.kind != ast::SymbolKind::Variable)
        return nullptr;
    const auto* scope = symbol.getParentScope();
    const auto* method = scope ? scope->asSymbol().as_if<ast::SubroutineSymbol>() : nullptr;
    return method && method->returnValVar == &symbol && getClassMethod(*method) &&
                   (classFamily || externClassMethodPartner(*method))
               ? method
               : nullptr;
}

auto getReferenceCandidateSymbols(const ShallowAnalysis& analysis, const parsing::Token* token,
                                  bool classFamily = false) {
    auto symbols = analysis.getReferenceSymbolsAtToken(token);
    const auto* node = token ? analysis.syntaxes.getTokenParent(token) : nullptr;
    const auto* label = node ? node->as_if<syntax::NamedBlockClauseSyntax>() : nullptr;
    const auto* declaration = label && label->parent
                                  ? label->parent->as_if<syntax::FunctionDeclarationSyntax>()
                                  : nullptr;
    if (declaration && declaration->endBlockName == label && label->name == *token) {
        const auto header = declaration->prototype->name->getLastToken();
        if (header.valueText() == token->valueText()) {
            const auto* headerToken = analysis.syntaxes.getTokenAt(header.location());
            auto owners = analysis.getReferenceSymbolsAtToken(headerToken);
            owners.erase(std::remove_if(owners.begin(), owners.end(), [&](const auto* symbol) {
                             return classFamily ? getClassMethod(*symbol) != symbol
                                                : !externClassMethodPartner(*symbol);
                         }),
                         owners.end());
            if (!owners.empty())
                return owners;
        }
    }
    for (auto*& symbol : symbols) {
        if (const auto* method = classMethodReturnVariableOwner(*symbol, classFamily))
            symbol = method;
    }
    return symbols;
}

bool canRenameClassMethod(const ast::Symbol& symbol, const ast::Symbol& method,
                          std::string_view newName) {
    if (symbol.name == newName)
        return true;

    const auto& owner = method.getParentScope()->asSymbol().as<ast::ClassType>();
    const auto* base = owner.getBaseClass();
    const auto* declaration = owner.getSyntax();
    const auto* classSyntax = declaration ? declaration->as_if<syntax::ClassDeclarationSyntax>()
                                          : nullptr;
    if (owner.isInterface || (base && base->isError()) ||
        (!base && classSyntax && classSyntax->extendsClause))
        return false;

    const auto& changeScope = *symbol.getParentScope();
    if (changeScope.find(newName))
        return false;

    // A source-level rename needs every override and interface implementation.
    // Without a complete class graph, allow a virtual method only when its class
    // is final and the method has no inherited relationship.
    auto canRename = [&](const auto& member) {
        if (&symbol == &method && member.flags.has(ast::MethodFlags::Constructor))
            return false;
        return !member.isVirtual() || (owner.isFinal && !member.getOverride());
    };
    bool independent = method.kind == ast::SymbolKind::Subroutine
                           ? canRename(method.as<ast::SubroutineSymbol>())
                           : canRename(method.as<ast::MethodPrototypeSymbol>());
    if (!independent)
        return false;

    // An implementation can satisfy an interface without a stored override edge.
    return std::ranges::none_of(owner.getImplementedInterfaces(), [&](const ast::Type* type) {
        const auto* interface = type->getCanonicalType().as_if<ast::ClassType>();
        return !interface || interface->find(method.name);
    });
}

const ast::Symbol* normalizeDispatchMethod(const ast::Symbol* symbol) {
    if (!symbol)
        return nullptr;
    if (const auto* subroutine = symbol->as_if<ast::SubroutineSymbol>()) {
        if (const auto* prototype = subroutine->getPrototype();
            prototype && getClassMethod(*prototype)) {
            return prototype;
        }
    }
    return getClassMethod(*symbol) == symbol ? symbol : nullptr;
}

auto dispatchArguments(const ast::Symbol& method) {
    return method.kind == ast::SymbolKind::Subroutine
               ? method.as<ast::SubroutineSymbol>().getArguments()
               : method.as<ast::MethodPrototypeSymbol>().getArguments();
}

using PhysicalDeclarationKey = std::pair<std::filesystem::path, size_t>;

PhysicalDeclarationKey physicalDeclarationKey(SourceLocation location, const SourceManager& sm) {
    const auto source = sm.getFullyOriginalLoc(location);
    return source && source != SourceLocation::NoLocation
               ? PhysicalDeclarationKey(sm.getFullPath(source.buffer()), source.offset())
               : PhysicalDeclarationKey{};
}

class ClassMethodRenameGraph :
    public ast::ASTVisitor<ClassMethodRenameGraph, ast::VisitFlags::Canonical> {
public:
    ClassMethodRenameGraph(const SourceManager& sm, std::string_view name,
                           const lsp::RequestContext& ctx) :
        sm(sm), name(name), ctx(ctx) {}

    void handle(const ast::GenericClassDefSymbol& generic) {
        std::vector<const ast::Type*> specializations;
        for (const auto& type : generic.specializations())
            specializations.push_back(&type);
        for (auto* type : specializations)
            type->visit(*this);
    }

    void handle(const ast::ClassType& type) {
        ctx.checkpoint("while indexing class method dispatch for rename");
        if (type.isUninstantiated || !classes.insert(&type).second)
            return;
        if (type.getSyntax()) {
            auto key = physicalDeclarationKey(type.location, sm);
            if (!classDeclarations.insert(key).second && !type.isInterface)
                ambiguousClasses.insert(std::move(key));
        }

        for (const auto& member : type.members()) {
            if (member.name != name)
                continue;
            const auto* method = normalizeDispatchMethod(&member);
            if (!method)
                continue;
            const auto* override = method->kind == ast::SymbolKind::Subroutine
                                       ? method->as<ast::SubroutineSymbol>().getOverride()
                                       : method->as<ast::MethodPrototypeSymbol>().getOverride();
            addEdge(method, normalizeDispatchMethod(override));
        }

        const auto* implementation = normalizeDispatchMethod(type.find(name));
        if (implementation) {
            // Look up the selected method through each declared interface,
            // including a concrete class that inherits its implementation.
            for (const auto* item : type.getDeclaredInterfaces()) {
                if (const auto* interface = item->getCanonicalType().as_if<ast::ClassType>())
                    addEdge(implementation, normalizeDispatchMethod(interface->find(name)));
            }
        }
        visitDefault(type);
    }

    void handle(const ast::InstanceBodySymbol& body) {
        if (!instanceBodies.insert(&body).second)
            return;
        if (const auto* declaration = body.getDefinition().getSyntax()) {
            auto key = physicalDeclarationKey(declaration->getFirstToken().location(), sm);
            if (!instanceDeclarations.insert(key).second)
                ambiguousInstances.insert(std::move(key));
        }
        visitDefault(body);
    }

    template<typename T>
    void handle(const T& symbol) {
        ctx.checkpoint("while visiting configured dispatch scopes");
        visitDefault(symbol);
    }

    std::vector<const ast::Symbol*> reachable(const ast::Symbol& method) const {
        const auto* source = normalizeDispatchMethod(&method);
        if (!source)
            return {};
        std::set<PhysicalDeclarationKey> seen;
        std::vector<PhysicalDeclarationKey> pending{physicalDeclarationKey(source->location, sm)};
        std::vector<const ast::Symbol*> result;
        while (!pending.empty()) {
            ctx.checkpoint("while closing class method dispatch for rename");
            auto next = std::move(pending.back());
            pending.pop_back();
            if (!seen.insert(next).second)
                continue;
            auto found = methods.find(next);
            if (found == methods.end())
                return {};
            result.insert(result.end(), found->second.begin(), found->second.end());
            const auto [first, last] = edges.equal_range(next);
            for (auto it = first; it != last; ++it)
                pending.push_back(it->second);
        }
        return result;
    }

    std::set<PhysicalDeclarationKey> classDeclarations;
    std::set<PhysicalDeclarationKey> ambiguousClasses;
    std::set<PhysicalDeclarationKey> ambiguousInstances;

private:
    void addEdge(const ast::Symbol* left, const ast::Symbol* right) {
        auto from = physicalDeclarationKey(left->location, sm);
        if (from.first.empty() || !left->getSyntax())
            return;
        methods[from].insert(left);
        if (!right)
            return;
        auto to = physicalDeclarationKey(right->location, sm);
        methods[to].insert(right);
        if (from != to) {
            edges.emplace(from, to);
            edges.emplace(to, from);
        }
    }

    const SourceManager& sm;
    const std::string_view name;
    const lsp::RequestContext& ctx;
    std::set<const ast::ClassType*> classes;
    std::set<const ast::InstanceBodySymbol*> instanceBodies;
    std::set<PhysicalDeclarationKey> instanceDeclarations;
    std::map<PhysicalDeclarationKey, std::set<const ast::Symbol*>> methods;
    std::multimap<PhysicalDeclarationKey, PhysicalDeclarationKey> edges;
};

struct ClassRenameSourceProof : syntax::SyntaxVisitor<ClassRenameSourceProof> {
    ClassRenameSourceProof(const SourceManager& sm, const ClassMethodRenameGraph& graph,
                           std::string_view previous, std::string_view replacement,
                           const lsp::RequestContext& ctx) :
        sm(sm), graph(graph), previous(previous), replacement(replacement), ctx(ctx) {}

    const SourceManager& sm;
    const ClassMethodRenameGraph& graph;
    const std::string_view previous;
    const std::string_view replacement;
    const lsp::RequestContext& ctx;
    bool complete = true;
    bool multipleContexts = false;

    void handle(const syntax::ClassDeclarationSyntax& declaration) {
        // A class in an inactive or unelaborated scope can contain a missing
        // override. A physical declaration must be represented in the graph.
        const auto key = physicalDeclarationKey(declaration.name.location(), sm);
        if (!graph.classDeclarations.contains(key))
            complete = false;
        inspect(declaration, graph.ambiguousClasses.contains(key));
    }

    void handle(const syntax::ModuleDeclarationSyntax& declaration) {
        const auto key = physicalDeclarationKey(declaration.getFirstToken().location(), sm);
        inspect(declaration, graph.ambiguousInstances.contains(key));
    }

    void visitToken(parsing::Token token) {
        ctx.checkpoint("while checking configured class rename tokens");
        if (token.kind == parsing::TokenKind::Identifier &&
            (token.valueText() == replacement ||
             (token.valueText() == previous &&
              (multipleContexts || sm.isMacroLoc(token.location()))))) {
            // Reject both existing destination spellings (possible capture or
            // new override) and old-name expansions (multiple source bindings).
            complete = false;
        }
    }

private:
    void inspect(const syntax::SyntaxNode& declaration, bool ambiguous) {
        if (!complete)
            return;
        const auto saved = multipleContexts;
        multipleContexts |= ambiguous;
        visitDefault(declaration);
        multipleContexts = saved;
    }
};

bool wouldRebindClassMethod(const ShallowAnalysis& analysis, const parsing::Token& token,
                            std::string_view newName) {
    const auto* separator = analysis.syntaxes.getTokenBefore(token.location());
    if (separator && separator->kind == parsing::TokenKind::Dot) {
        const auto* receiver = analysis.getMemberReceiver(*separator, false);
        const auto* scope = receiver ? analysis.getScopeFromSym(receiver->type.get()) : nullptr;
        return !scope || scope->find(newName);
    }
    if (separator && separator->kind == parsing::TokenKind::DoubleColon) {
        const auto* qualifier = analysis.syntaxes.getTokenBefore(separator->location());
        const auto* scope = analysis.getScopeFromSym(analysis.getSymbolAtToken(qualifier));
        return !scope || scope->find(newName);
    }
    const auto* scope = analysis.getScopeAt(token.location());
    return !scope || scope->lookupName(newName);
}

bool isImplicitPortName(const ShallowAnalysis& analysis, const parsing::Token& token) {
    const auto* syntax = analysis.syntaxes.getTokenParent(&token);
    const auto* connection = syntax ? syntax->as_if<syntax::NamedPortConnectionSyntax>() : nullptr;
    return connection && !connection->openParen && connection->name == token;
}

const syntax::DeclaratorSyntax* rangedEnumDeclaration(const ast::Symbol& symbol) {
    if (symbol.kind != ast::SymbolKind::EnumValue)
        return nullptr;
    const auto* node = symbol.getSyntax();
    const auto* decl = node ? node->as_if<syntax::DeclaratorSyntax>() : nullptr;
    return decl && !decl->dimensions.empty() ? decl : nullptr;
}

bool canBeWildcardEndpoint(const ast::Symbol& symbol) {
    if (ast::PortSymbol::isKind(symbol.kind) || ast::MultiPortSymbol::isKind(symbol.kind) ||
        ast::InterfacePortSymbol::isKind(symbol.kind) || ast::InstanceArraySymbol::isKind(symbol.kind))
        return true;
    if (const auto* instance = symbol.as_if<ast::InstanceSymbol>())
        return instance->isInterface();
    if (!ast::ValueSymbol::isKind(symbol.kind))
        return false;
    for (auto* scope = symbol.getParentScope(); scope; scope = scope->asSymbol().getParentScope()) {
        auto kind = scope->asSymbol().kind;
        if (kind != ast::SymbolKind::GenerateBlock && kind != ast::SymbolKind::GenerateBlockArray) {
            return kind == ast::SymbolKind::InstanceBody || kind == ast::SymbolKind::Package ||
                   kind == ast::SymbolKind::CompilationUnit;
        }
    }
    return false;
}

class WildcardInstanceVisitor : public ast::ASTVisitor<WildcardInstanceVisitor> {
public:
    explicit WildcardInstanceVisitor(function_ref<bool(const ast::InstanceSymbol&)> visitInstance) :
        visitInstance(visitInstance) {}

    void handle(const ast::InstanceSymbol& instance) {
        if (complete && visitInstance(instance))
            visitDefault(instance);
        else
            complete = false;
    }
    void handle(const ast::PackageSymbol&) {}
    void handle(const ast::ClassType&) {}
    void handle(const ast::GenericClassDefSymbol&) {}

    bool complete = true;

private:
    function_ref<bool(const ast::InstanceSymbol&)> visitInstance;
};

bool collectWildcardPortEdits(ast::Compilation& compilation, const SourceManager& sources,
                              std::string_view oldName, std::string_view newName,
                              std::string_view replacement,
                              function_ref<bool(const ast::Symbol&)> isTarget,
                              function_ref<bool(const lsp::Location&, std::string)> addEdit,
                              const lsp::RequestContext& ctx) {
    struct WildcardUse {
        lsp::Location location;
        std::string replacement;
    };
    std::map<std::pair<std::filesystem::path, uint32_t>, WildcardUse> uses;
    auto visitInstance = [&](const ast::InstanceSymbol& instance) {
        ctx.checkpoint("while checking wildcard port rename bindings");
        const auto* instanceSyntax = instance.getSyntax();
        const auto* syntax = instanceSyntax
                                 ? instanceSyntax->as_if<syntax::HierarchicalInstanceSyntax>()
                                 : nullptr;
        if (!syntax || instance.body.flags.has(ast::InstanceFlags::Uninstantiated))
            return true;
        const auto wildcard = std::ranges::find_if(syntax->connections, [](const auto* connection) {
            return connection->kind == syntax::SyntaxKind::WildcardPortConnection;
        });
        if (wildcard == syntax->connections.end())
            return true;

        const auto& token = (*wildcard)->as<syntax::WildcardPortConnectionSyntax>();
        const SourceRange range(token.dot.location(), token.star.range().end());
        if (!range.start() || !range.end())
            return true;

        std::string text;
        for (const auto* connection : instance.getPortConnections()) {
            const auto& port = connection->port;
            if (port.name != oldName && port.name != newName)
                continue;
            if (std::ranges::any_of(syntax->connections, [&](const auto* item) {
                    const auto* named = item->template as_if<syntax::NamedPortConnectionSyntax>();
                    return named && named->name.valueText() == port.name;
                }))
                continue;

            const auto* scalar = port.as_if<ast::PortSymbol>();
            const bool formal = isTarget(port) || (scalar && scalar->internalSymbol &&
                                                   !getExplicitNonAnsiPort(port) &&
                                                   isTarget(*scalar->internalSymbol));
            const ast::Symbol* connected = nullptr;
            if (port.kind == ast::SymbolKind::InterfacePort)
                connected = connection->getIfaceConn().first;
            else if (connection->isWildcard) {
                if (const auto* expression = connection->getExpression();
                    expression && !expression->bad())
                    connected = expression->getSymbolReference();
            }
            const bool actual = connected && isTarget(*connected);
            if (!formal && !actual) {
                if (port.name == newName && oldName != newName) {
                    const auto* scope = instance.getParentScope();
                    const auto* previous =
                        scope ? scope->lookupName(oldName, ast::LookupLocation::after(instance))
                              : nullptr;
                    if (previous && isTarget(*previous))
                        return false;
                }
                continue;
            }

            // An input default is not equivalent to an explicit empty connection.
            // Attributes and macro-generated tokens also need a separate source edit proof.
            if (!connected || !token.attributes.empty() || sources.isMacroLoc(range.start()) ||
                sources.isMacroLoc(range.end()))
                return false;

            const auto original = escapeIdentifier(port.name).value_or(std::string(port.name));
            text += fmt::format(".{}({}), ", formal ? replacement : original,
                                actual ? replacement : original);
        }

        const auto location = sources.getFullyOriginalLoc(range.start());
        auto key = std::pair(sources.getFullPath(location.buffer()), location.offset());
        auto [use, inserted] = uses.try_emplace(std::move(key));
        if (!text.empty())
            text += sources.getSourceText(range);
        if (!inserted)
            return use->second.replacement == text;
        use->second = {toOriginalLocation(range, sources), std::move(text)};
        return true;
    };
    WildcardInstanceVisitor visitor(visitInstance);
    compilation.getRoot().visit(visitor);
    if (!visitor.complete)
        return false;
    for (auto& [_, use] : uses) {
        if (!use.replacement.empty() && !addEdit(use.location, std::move(use.replacement)))
            return false;
    }
    return true;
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
    analysis->addLocalReferences(references, getReferenceDeclarationLocation(*symbol),
                                 symbol->name, ctx);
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

    const auto targetLocation = getReferenceDeclarationLocation(targetSymbol);
    auto targetBuffer = sm.getFullyOriginalLoc(targetLocation).buffer();
    auto targetDoc = getDocument(URI::fromFile(sm.getFullPath(targetBuffer)));
    auto targetName = targetSymbol.name;

    auto referencingFiles = m_indexer.getFilesReferencingSymbol(parentSymbol.name);
    for (auto& filePath : referencingFiles) {
        ctx.throwIfCancelled("while finding member references");
        URI fileUri = URI::fromFile(filePath.string());

        // Skip the file where targetSymbol is defined to avoid duplicates
        if (targetDoc && fileUri == targetDoc->getURI()) {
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
                for (const auto* declaration : meta.packageImports) {
                    for (const auto* item : declaration->items) {
                        if (item->package.valueText() == parentSymbol.name &&
                            item->item.valueText() == targetName)
                            references.push_back(toOriginalLocation(item->item.range(), sm));
                    }
                }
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
        fileAnalysis->addLocalReferences(references, targetLocation, targetName, ctx);
    }
}

std::optional<std::vector<lsp::Location>> ServerDriver::getDocReferences(
    const URI& srcUri, const lsp::Position& position, bool includeDeclaration,
    const lsp::RequestContext& ctx, RenameEdits* rename) {
    const bool forRename = rename != nullptr;
    const std::string_view renameTo = rename ? rename->name : std::string_view{};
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

        auto symbolLocation = sm.getFullyOriginalLoc(getReferenceDeclarationLocation(*symbol));
        // Built-in members such as coverpoint option.weight have no source declaration.
        if (!symbolLocation || symbolLocation == SourceLocation::NoLocation ||
            sm.getFullPath(symbolLocation.buffer()).empty())
            return;
        auto duplicate = std::ranges::any_of(targetSymbols, [&](const ReferenceTarget& existing) {
            return existing.symbol == symbol ||
                   (existing.symbol->kind == symbol->kind &&
                    sm.getFullyOriginalLoc(getReferenceDeclarationLocation(*existing.symbol)) ==
                        symbolLocation);
        });
        if (!duplicate)
            targetSymbols.push_back({symbol, symbolAnalysis, symbolAnalysisBuffer});
    };

    auto addTargetsAt = [&](const std::shared_ptr<SlangDoc>& referenceDoc,
                            const std::shared_ptr<ShallowAnalysis>& referenceAnalysis,
                            const parsing::Token* token) {
        if (auto clocking = referenceAnalysis->getImplicitClockingSignals(*token);
            !clocking.empty()) {
            for (const auto& binding : clocking)
                addTargetSymbol(binding.source, referenceAnalysis, referenceDoc->getBuffer());
            return;
        }
        auto symbols = getReferenceCandidateSymbols(*referenceAnalysis, token, true);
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

    auto sameDeclaration = [&](const ast::Symbol& symbol, SourceLocation declaration) {
        const auto source = sm.getFullyOriginalLoc(getReferenceDeclarationLocation(symbol));
        return source == declaration ||
               (source && declaration && source.offset() == declaration.offset() &&
                sm.getFullPath(source.buffer()) == sm.getFullPath(declaration.buffer()));
    };

    auto canRenameInterfaceTypeMember = [&](const ShallowAnalysis& owner,
                                            const parsing::Token& token,
                                            SourceLocation declaration = {}) {
        const auto* node = owner.syntaxes.getTokenParent(&token);
        auto bindings = node ? owner.getInterfaceTypeMemberBindings(token, *node) : std::nullopt;
        if (!bindings)
            return true;
        if (!bindings->complete || bindings->symbols.empty())
            return false;
        if (!declaration) {
            declaration = sm.getFullyOriginalLoc(
                getReferenceDeclarationLocation(*bindings->symbols.front()));
        }
        return std::ranges::all_of(bindings->symbols, [&](const auto* symbol) {
            return sameDeclaration(*symbol, declaration);
        });
    };
    if (forRename && renameTo != declTok->valueText() &&
        !canRenameInterfaceTypeMember(*analysis, *declTok))
        return std::nullopt;

    const auto pathTerminals = analysis->getPathPulseTerminals(*declTok);
    const bool isPathTerminal = std::ranges::any_of(pathTerminals, [&](const auto& terminal) {
        return terminal.range.contains(*loc);
    });
    if (isPathTerminal) {
        for (const auto& terminal : pathTerminals) {
            if (terminal.range.contains(*loc))
                addTargetSymbol(terminal.symbol, analysis, doc->getBuffer());
        }
        if (rename && targetSymbols.size() != 1)
            return std::nullopt;
    }
    else if (rename && isImplicitPortName(*analysis, *declTok)) {
        // A shorthand has two targets for navigation. For rename select the
        // formal, which is the name written after the dot.
        const auto symbols = analysis->getSymbolsAtToken(declTok);
        if (symbols.size() < 2 || symbols.size() % 2)
            return std::nullopt;
        const auto formal = sm.getFullyOriginalLoc(getReferenceDeclarationLocation(*symbols[1]));
        for (size_t i = 3; i < symbols.size(); i += 2) {
            if (!sameDeclaration(*symbols[i], formal))
                return std::nullopt;
        }
        addTargetSymbol(symbols[1], analysis, doc->getBuffer());
    }
    else if (forRename) {
        const auto* node = analysis->syntaxes.getTokenParent(declTok);
        const auto* member = node ? node->as_if<syntax::DeclaratorSyntax>() : nullptr;
        if (member && member->name == *declTok && !member->dimensions.empty() && member->parent &&
            member->parent->kind == syntax::SyntaxKind::EnumType) {
            const auto* scope = analysis->getScopeAt(*loc);
            if (!scope)
                return std::nullopt;
            for (const auto& entry : scope->members()) {
                const auto* wrapper = entry.as_if<ast::TransparentMemberSymbol>();
                const auto& symbol = wrapper ? wrapper->wrapped : entry;
                if (rangedEnumDeclaration(symbol) == member) {
                    addTargetSymbol(&symbol, analysis, doc->getBuffer());
                    break;
                }
            }
        }
        else {
            addTargetsAt(doc, analysis, declTok);
        }
    }
    else {
        addTargetsAt(doc, analysis, declTok);
    }

    if (targetSymbols.empty())
        return std::nullopt;

    std::vector<lsp::Location> references;
    std::vector<lsp::Location> declarations;
    bool hasRenamedClassMethod = false;

    auto addConnectionEdit = [&](const lsp::Location& location, std::string text) {
        auto& edits = rename->connections;
        auto existing = std::ranges::find_if(edits, [&](const auto& edit) {
            return edit.first.uri == location.uri && edit.first.range == location.range;
        });
        if (existing != edits.end())
            return existing->second == text;
        edits.emplace_back(location, std::move(text));
        return true;
    };

    auto preserveDpiLinkage = [&](const parsing::Token& keyword, std::string_view oldName) {
        if (oldName.empty() || !isValidCIdChar(oldName.front()) ||
            isDecimalDigit(oldName.front()) ||
            !std::ranges::all_of(oldName, [](char ch) { return isValidCIdChar(ch); })) {
            return false;
        }
        // A fixed token created by a macro cannot be safely rewritten in place.
        if (!sm.isFileLoc(keyword.location()))
            return false;
        return addConnectionEdit(toOriginalLocation(keyword.range(), sm),
                                 fmt::format("{} = {}", oldName, keyword.rawText()));
    };

    auto targetName = isPathTerminal ? targetSymbols.front().symbol->name : declTok->valueText();

    // Class methods can be used through a derived handle in a document that
    // never names the declaring class or package. The configured syntax inputs
    // provide candidates even when the top-level name index has no edge.
    std::optional<std::map<std::filesystem::path, SmallVector<BufferID, 2>>> configuredSources;
    bool configuredSourcesValid = true;
    const auto snapshotRevision = m_snapshotRevision;
    auto ensureConfiguredReferenceSources = [&] {
        if (!configuredSources) {
            configuredSources.emplace();
            const auto inputs = comp->getCurrentSyntaxTrees(ctx, {});
            for (const auto& tree : inputs.trees) {
                ctx.checkpoint("while collecting configured class reference inputs");
                if (!hasValidBuffers(sm, tree)) {
                    configuredSourcesValid = false;
                    return false;
                }
                auto add = [&](BufferID buffer) {
                    const auto& path = sm.getFullPath(buffer);
                    if (path.empty())
                        return;
                    auto& occurrences = (*configuredSources)[path];
                    if (std::ranges::find(occurrences, buffer) == occurrences.end())
                        occurrences.push_back(buffer);
                };
                for (auto buffer : tree->getSourceBufferIds())
                    add(buffer);
                for (const auto& include : tree->getIncludeDirectives())
                    add(include.buffer.id);
            }
        }

        return configuredSourcesValid;
    };

    if (forRename) {
        const auto* family = rangedEnumDeclaration(*targetSymbols.front().symbol);
        if (family) {
            const auto declaration = sm.getFullyOriginalLoc(family->name.location());
            const auto path = sm.getFullPath(declaration.buffer());
            const auto base = family->name.valueText();
            const auto selected = declTok->valueText();
            auto newBase = renameTo;
            if (selected != base && selected.starts_with(base)) {
                const auto index = selected.substr(base.size());
                if (newBase.ends_with(index))
                    newBase.remove_suffix(index.size());
            }
            if (newBase.empty() || !sm.isFileLoc(family->name.location()) ||
                !std::ranges::all_of(targetSymbols, [&](const auto& endpoint) {
                    return rangedEnumDeclaration(*endpoint.symbol) &&
                           sameDeclaration(*endpoint.symbol, declaration);
                }))
                return std::nullopt;

            const auto spelling = [&](std::string_view name) {
                return rename->spelling.starts_with('\\')
                           ? fmt::format("\\{} ", name)
                           : escapeIdentifier(name).value_or(std::string(name));
            };
            const auto isFamilyValue = [&](const auto* symbol) {
                const auto* member = rangedEnumDeclaration(*symbol);
                return member && sameDeclaration(*symbol, declaration);
            };
            flat_hash_set<const ast::EnumType*> checkedTypes;
            const auto checkFamily = [&](const ast::EnumValueSymbol& value) {
                const auto* type = value.getType().getCanonicalType().as_if<ast::EnumType>();
                const auto* scope = value.getDeclaringScope();
                if (!type || !scope)
                    return false;
                if (!checkedTypes.insert(type).second)
                    return true;
                for (const auto& sibling : type->values()) {
                    if (!isFamilyValue(&sibling))
                        continue;
                    const auto next = fmt::format("{}{}", newBase,
                                                  sibling.name.substr(base.size()));
                    const auto* occupied = scope->find(next);
                    if (occupied && occupied->name != sibling.name)
                        return false;
                }
                return true;
            };
            for (const auto& target : targetSymbols) {
                if (!checkFamily(target.symbol->as<ast::EnumValueSymbol>()))
                    throw lsp::RequestFailed(
                        "Ranged enum rename conflicts with an existing member");
            }

            std::set<std::filesystem::path> paths{path, sm.getFullPath(analysis->getBuffer())};
            if (comp && m_designUsesConfiguredUnits) {
                if (!ensureConfiguredReferenceSources())
                    return std::nullopt;
                for (const auto& [candidate, _] : *configuredSources)
                    paths.insert(candidate);
            }
            else {
                auto indexed = m_indexer.getIndexedFiles();
                paths.insert(indexed.begin(), indexed.end());
            }
            for (const auto& open : m_openDocs)
                paths.emplace(open.getPath());

            const auto familyLocation = toOriginalLocation(family->name.range(), sm);
            references.push_back(familyLocation);
            addConnectionEdit(familyLocation, spelling(newBase));
            for (const auto& candidate : paths) {
                ctx.checkpoint("while searching ranged enum references");
                const auto fileUri = URI::fromFile(candidate);
                auto found = docs.find(fileUri);
                auto file = found == docs.end() ? nullptr : found->second;
                std::string_view text;
                SmallVector<char> diskText;
                if (file)
                    text = file->getText();
                else if (!OS::readFile(candidate, diskText))
                    text = {diskText.data(), diskText.size()};
                else
                    continue;
                const bool written = text.find(base) != std::string_view::npos;
                if (!written && text.find('`') == std::string_view::npos)
                    continue;
                file = file ? file : getDocument(fileUri);
                if (!written &&
                    !ShallowAnalysis::hasExpandedEnumName(*file->getSyntaxTree(ctx), base, ctx))
                    continue;
                auto bound = file->getAnalysis(ctx);
                if (bound->hasExpandedEnumUse(declaration, base, ctx))
                    throw lsp::RequestFailed("Ranged enum use has an ambiguous source spelling");
                checkedTypes.clear();
                bool multipleOccurrences = false;
                if (configuredSources) {
                    auto occurrences = configuredSources->find(candidate);
                    multipleOccurrences = occurrences != configuredSources->end() &&
                                          occurrences->second.size() != 1;
                }
                else if (m_indexer.hasPotentialIncluders(candidate)) {
                    multipleOccurrences = getIncludeContexts(candidate, false, ctx).size() > 1;
                }
                if (multipleOccurrences && candidate == path)
                    throw lsp::RequestFailed("Ranged enum rename has multiple include contexts");

                for (const auto* token : bound->syntaxes.collected) {
                    ctx.checkpoint("while binding ranged enum references");
                    const auto name = token->valueText();
                    if (token->kind != parsing::TokenKind::Identifier || !name.starts_with(base) ||
                        name.size() == base.size() ||
                        !std::ranges::all_of(name.substr(base.size()), isDecimalDigit))
                        continue;
                    auto symbols = bound->getReferenceSymbolsAtToken(token);
                    const bool shorthand = isImplicitPortName(*bound, *token);
                    if (shorthand) {
                        auto endpoints = bound->getSymbolsAtToken(token);
                        if (!endpoints.empty() && endpoints.size() % 2 == 0) {
                            symbols.clear();
                            for (size_t i = 0; i < endpoints.size(); i += 2)
                                symbols.push_back(endpoints[i]);
                        }
                    }
                    auto target = std::ranges::find_if(symbols, isFamilyValue);
                    if (target == symbols.end())
                        continue;
                    if (multipleOccurrences)
                        throw lsp::RequestFailed(
                            "Ranged enum rename has multiple include contexts");
                    if (!sm.isFileLoc(token->location()) ||
                        !std::ranges::all_of(symbols, isFamilyValue))
                        throw lsp::RequestFailed(
                            "Ranged enum use has an ambiguous source spelling");
                    const auto next = fmt::format("{}{}", newBase, name.substr(base.size()));
                    const auto* scope = shorthand ? bound->getScopeAt(token->location()) : nullptr;
                    const bool rebinds = next != name &&
                                         (shorthand ? !scope || scope->lookupName(next)
                                                    : wouldRebindClassMethod(*bound, *token, next));
                    if (rebinds || !checkFamily((*target)->as<ast::EnumValueSymbol>()))
                        throw lsp::RequestFailed(
                            "Ranged enum rename conflicts with an existing member");
                    auto location = toOriginalLocation(token->range(), sm);
                    std::string edit = spelling(next);
                    if (shorthand) {
                        auto original = std::string(token->rawText());
                        if (original.starts_with('\\'))
                            original += ' ';
                        edit = fmt::format("{}({})", original, edit);
                    }
                    if (!addConnectionEdit(location, std::move(edit)))
                        return std::nullopt;
                }
            }
            return references;
        }
    }

    auto scanClassReferenceDocument = [&](const SlangDoc& fileDoc,
                                          const ShallowAnalysis& fileAnalysis,
                                          std::span<const SourceLocation> endpoints,
                                          std::string_view name,
                                          const ast::Symbol* externTarget,
                                          bool requireComplete, bool classFamily = false) {
        const bool methodName = !externTarget || getClassMethod(*externTarget) == externTarget;
        const bool checkExternRename = externTarget && forRename && name != renameTo;
        bool complete = true;
        for (const auto* token : fileAnalysis.syntaxes.collected) {
            ctx.checkpoint("while binding class method references");
            if (token->kind != parsing::TokenKind::Identifier || token->valueText() != name ||
                !sm.isFileLoc(token->location()) ||
                token->location().buffer() != fileAnalysis.getBuffer())
                continue;

            auto symbols = externTarget ? getReferenceCandidateSymbols(fileAnalysis, token,
                                                                        classFamily)
                                        : fileAnalysis.getSymbolsAtToken(token);
            const auto* node = fileAnalysis.syntaxes.getTokenParent(token);
            if (symbols.empty()) {
                // An unresolved selector or call can be a reference from an
                // unavailable elaboration context.
                const auto* parent = node ? node->parent.get() : nullptr;
                const auto* scoped = parent ? parent->as_if<syntax::ScopedNameSyntax>() : nullptr;
                const auto* invocation =
                    parent ? parent->as_if<syntax::InvocationExpressionSyntax>() : nullptr;
                if (requireComplete && methodName &&
                    ((node && node->kind == syntax::SyntaxKind::MemberAccessExpression) ||
                     (scoped && scoped->right == node) ||
                     (invocation && invocation->left == node))) {
                    complete = false;
                }
                if (classFamily && !methodName && node &&
                    node->kind == syntax::SyntaxKind::NamedArgument)
                    complete = false;
                continue;
            }

            auto isTarget = [&](const auto* symbol) {
                return std::ranges::any_of(endpoints, [&](SourceLocation endpoint) {
                    return sameDeclaration(*symbol, endpoint);
                });
            };
            auto match = std::ranges::find_if(symbols, isTarget);
            if (match == symbols.end())
                continue;
            if (checkExternRename && externTarget->kind == ast::SymbolKind::TypeAlias &&
                !canRenameInterfaceTypeMember(fileAnalysis, *token, endpoints.front()))
                return false;
            if (!std::ranges::all_of(symbols, isTarget)) {
                complete = false;
                continue;
            }

            // The virtual-family source proof already established that no
            // destination identifier can capture or introduce a binding.
            if (checkExternRename && !classFamily) {
                auto location = token->location();
                auto isDeclaration = [&](SourceLocation endpoint) {
                    return location == endpoint ||
                           (location.offset() == endpoint.offset() &&
                            sm.getFullPath(location.buffer()) == sm.getFullPath(endpoint.buffer()));
                };
                if (methodName) {
                    if (!(node && node->kind == syntax::SyntaxKind::NamedBlockClause) &&
                        !std::ranges::any_of(endpoints, isDeclaration) &&
                        wouldRebindClassMethod(fileAnalysis, *token, renameTo))
                        return false;
                }
                else if (!(node && node->kind == syntax::SyntaxKind::NamedArgument) &&
                         !std::ranges::any_of(endpoints, isDeclaration)) {
                    const auto* owner = (*match)->getParentScope();
                    for (auto* scope = fileAnalysis.getScopeAt(location);
                         scope && scope != owner; scope = scope->asSymbol().getParentScope()) {
                        if (scope->find(renameTo))
                            return false;
                        // Semantic bindings can come from a separate analysis of this body.
                        if (owner && sameDeclaration(scope->asSymbol(), sm.getFullyOriginalLoc(
                                         getReferenceDeclarationLocation(owner->asSymbol()))))
                            break;
                    }
                }
            }
            references.push_back({.uri = fileDoc.getURI(), .range = toRange(token->range(), sm)});
        }
        return complete;
    };

    auto collectConfiguredMethodReferences = [&](std::span<const SourceLocation> endpoints,
                                                 std::string_view name,
                                                 const ast::Symbol* externTarget = nullptr,
                                                 bool classFamily = false) {
        if (!ensureConfiguredReferenceSources() ||
            !configuredSources->contains(sm.getFullPath(analysis->getBuffer())) ||
            !std::ranges::all_of(endpoints, [&](SourceLocation endpoint) {
                return configuredSources->contains(sm.getFullPath(endpoint.buffer()));
            }))
            return false;
        bool complete = true;
        for (const auto& [path, occurrences] : *configuredSources) {
            ctx.checkpoint("while searching configured class references");
            if (!std::ranges::any_of(occurrences, [&](BufferID buffer) {
                    return sm.getSourceText(buffer).find(name) != std::string_view::npos;
                }))
                continue;

            const URI fileUri = URI::fromFile(path);
            auto fileDoc = tryGetDocument(fileUri);
            if (!fileDoc) {
                complete = false;
                continue;
            }
            getIncludeContext(fileUri, nullptr, ctx);
            if (hasExplicitContextError(fileUri)) {
                complete = false;
                continue;
            }
            auto fileAnalysis = fileDoc->getAnalysis(ctx);
            const auto buffer = fileAnalysis->getBuffer();
            if (occurrences.size() != 1 ||
                sm.getSourceText(buffer) != sm.getSourceText(occurrences.front())) {
                complete = false;
                continue;
            }

            if (!scanClassReferenceDocument(*fileDoc, *fileAnalysis, endpoints, name,
                                            externTarget, true, classFamily))
                complete = false;
        }
        return complete && !m_nativeInputsFailed && snapshotRevision == m_snapshotRevision;
    };

    auto collectLocalExternReferences = [&](std::span<const SourceLocation> endpoints,
                                            const ast::Symbol& target) {
        std::set<std::filesystem::path> paths{sm.getFullPath(analysis->getBuffer())};
        for (auto endpoint : endpoints)
            paths.insert(sm.getFullPath(endpoint.buffer()));
        for (const auto& open : m_openDocs)
            paths.emplace(open.getPath());

        const auto* owner = getClassMethod(target)->getParentScope();
        while (owner) {
            const auto& symbol = owner->asSymbol();
            if (symbol.kind == ast::SymbolKind::Package ||
                symbol.kind == ast::SymbolKind::Definition) {
                auto files = m_indexer.getFilesReferencingSymbol(symbol.name);
                paths.insert(files.begin(), files.end());
                break;
            }
            owner = symbol.getParentScope();
        }
        const auto name = target.name;
        for (const auto& path : paths) {
            ctx.checkpoint("while searching extern method references");
            const auto fileUri = URI::fromFile(path);
            auto fileDoc = tryGetDocument(fileUri);
            if (!fileDoc)
                continue;
            getIncludeContext(fileUri, nullptr, ctx);
            if (hasExplicitContextError(fileUri)) {
                if (forRename)
                    return false;
                continue;
            }
            if (sm.getSourceText(fileDoc->getBuffer()).find(name) == std::string_view::npos)
                continue;
            const auto fileAnalysis = fileDoc->getAnalysis(ctx);
            if (!scanClassReferenceDocument(*fileDoc, *fileAnalysis, endpoints, name, &target,
                                            false) &&
                forRename)
                return false;
        }
        return true;
    };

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

    auto collectConstraintRename = [&](const ast::ConstraintBlockSymbol& target) {
        const auto root = sm.getFullyOriginalLoc(getConstraintRoot(target).location);
        if (!std::ranges::all_of(targetSymbols, [&](const auto& entry) {
                const auto* constraint = entry.symbol->template as_if<ast::ConstraintBlockSymbol>();
                return constraint && sameDeclaration(getConstraintRoot(*constraint), root);
            })) {
            return false;
        }

        const auto name = target.name;
        std::set<std::filesystem::path> paths{std::filesystem::path(doc->getPath())};
        for (const auto& [_, known] : docs)
            paths.emplace(known->getPath());
        for (const auto* edge = &target; edge; edge = edge->getOverride()) {
            paths.emplace(sm.getFullPath(sm.getFullyOriginalLoc(edge->location).buffer()));
            for (auto* scope = edge->getParentScope(); scope;
                 scope = scope->asSymbol().getParentScope()) {
                const auto& owner = scope->asSymbol();
                if (owner.kind == ast::SymbolKind::ClassType ||
                    owner.kind == ast::SymbolKind::Package) {
                    const auto& indexed = m_indexer.getFilesReferencingSymbol(owner.name);
                    paths.insert(indexed.begin(), indexed.end());
                }
            }
        }
        if (comp && m_designUsesConfiguredUnits) {
            if (m_nativeInputsFailed || !ensureConfiguredReferenceSources())
                return false;
            for (const auto& [path, occurrences] : *configuredSources) {
                if (std::ranges::any_of(occurrences, [&](BufferID buffer) {
                        return sm.getSourceText(buffer).find(name) != std::string_view::npos;
                    })) {
                    paths.insert(path);
                }
            }
        }

        std::set<SourceLocation> validated;
        auto addFamily = [&](const ast::ConstraintBlockSymbol& constraint,
                             const std::shared_ptr<ShallowAnalysis>& fileAnalysis) {
            for (auto* edge = &constraint; edge; edge = edge->getOverride()) {
                auto location = sm.getFullyOriginalLoc(edge->location);
                if (!validated.insert(location).second)
                    continue;
                auto range = physicalIdentifierRange(location, name, sm);
                if (!range || !canRenameConstraint(*edge, renameTo) ||
                    (sm.isMacroLoc(edge->location) &&
                     !ShallowAnalysis::editableMacroArgument(edge->location, name, sm))) {
                    return false;
                }
                addTargetSymbol(edge, fileAnalysis, fileAnalysis->getBuffer());
                references.push_back(toOriginalLocation(*range, sm));
            }
            return true;
        };

        if (!addFamily(target, analysis))
            return false;
        for (const auto& path : paths) {
            ctx.checkpoint("while finding inherited constraint references");
            if (path.empty())
                continue;
            const auto uri = URI::fromFile(path);
            auto file = tryGetDocument(uri);
            if (!file)
                return false;
            getIncludeContext(uri, nullptr, ctx);
            if (sm.getSourceText(file->getBuffer()).find(name) == std::string_view::npos)
                continue;
            if (hasExplicitContextError(uri))
                return false;
            auto fileAnalysis = file->getAnalysis(ctx);
            if (configuredSources) {
                auto it = configuredSources->find(path);
                if (it != configuredSources->end() &&
                    (it->second.size() != 1 || sm.getSourceText(fileAnalysis->getBuffer()) !=
                                                   sm.getSourceText(it->second.front()))) {
                    return false;
                }
            }

            for (const auto* token : fileAnalysis->syntaxes.collected) {
                ctx.checkpoint("while binding inherited constraint references");
                const auto location = token->location();
                if (token->kind != parsing::TokenKind::Identifier || token->valueText() != name ||
                    !sm.isFileLoc(location) || location.buffer() != fileAnalysis->getBuffer()) {
                    continue;
                }
                auto symbols = getReferenceCandidateSymbols(*fileAnalysis, token);
                auto inFamily = [&](const auto* symbol) {
                    const auto* constraint = symbol->template as_if<ast::ConstraintBlockSymbol>();
                    return constraint && sameDeclaration(getConstraintRoot(*constraint), root);
                };
                if (!std::ranges::any_of(symbols, inFamily))
                    continue;
                if (!std::ranges::all_of(symbols, inFamily))
                    return false;
                for (const auto* symbol : symbols) {
                    if (!addFamily(symbol->as<ast::ConstraintBlockSymbol>(), fileAnalysis))
                        return false;
                }
                if (!validated.contains(location) &&
                    wouldRebindClassMethod(*fileAnalysis, *token, renameTo)) {
                    return false;
                }
                references.push_back(toOriginalLocation(token->range(), sm));
            }
        }
        return !m_nativeInputsFailed && snapshotRevision == m_snapshotRevision;
    };

    const auto initialTargets = targetSymbols.size();
    size_t firstOrdinaryTarget = 0;
    std::shared_ptr<ast::Compilation> dispatchCompilation;
    if (forRename && std::ranges::any_of(targetSymbols, [&](const auto& target) {
            const auto* method = getClassMethod(*target.symbol);
            return method && !canRenameClassMethod(*target.symbol, *method, renameTo);
        })) {
        // An incomplete design cannot establish reverse edges to every
        // overriding method or interface implementation.
        if (!comp || !m_designUsesConfiguredUnits || m_configuredUnits.empty() ||
            m_nativeInputsFailed ||
            !ensureConfiguredReferenceSources())
            return std::nullopt;
        const auto* selected = targetSymbols.front().symbol;
        const auto* method = getClassMethod(*selected);
        if (!method)
            return std::nullopt;
        const auto args = dispatchArguments(*method);
        const auto slot = std::ranges::find_if(args, [&](const auto* argument) {
            return argument == selected;
        });
        const bool methodName = method == selected;
        if ((!methodName && slot == args.end()) || (methodName && method->name == "new"))
            return std::nullopt;

        dispatchCompilation = comp->createActiveDesignContext(
            {}, ctx, ServerCompilation::InstanceIndexMode::OnDemand).retainCompilation();
        if (!dispatchCompilation || dispatchCompilation->getSourceManager() != &sm ||
            std::ranges::any_of(dispatchCompilation->getAllDiagnostics(),
                                [](const Diagnostic& diag) { return diag.isError(); }))
            return std::nullopt;
        ClassMethodRenameGraph graph(sm, method->name, ctx);
        dispatchCompilation->getRoot().visit(graph);
        const auto family = graph.reachable(*method);
        if (family.empty())
            return std::nullopt;

        ClassRenameSourceProof proof(sm, graph, targetName, renameTo, ctx);
        for (const auto& tree : comp->getCurrentSyntaxTrees(ctx, {}).trees) {
            tree->root().visit(proof);
            if (!proof.complete)
                return std::nullopt;
        }

        std::vector<SourceLocation> endpoints;
        auto addDispatchEndpoint = [&](const ast::Symbol& declaration) {
            auto location = sm.getFullyOriginalLoc(declaration.location);
            if (sm.isMacroLoc(declaration.location) || declaration.name != targetName)
                return false;
            const auto range = physicalMemberDeclaration(declaration, sm, true);
            if (!range)
                return false;
            if (std::ranges::none_of(endpoints, [&](SourceLocation endpoint) {
                    return sameDeclaration(declaration, endpoint);
                })) {
                endpoints.push_back(location);
                declarations.push_back(*range);
                references.push_back(*range);
                addTargetSymbol(&declaration, analysis, analysis->getBuffer());
            }
            return true;
        };
        for (const auto* member : family) {
            const auto* declaration = member;
            if (!methodName) {
                const auto memberArgs = dispatchArguments(*member);
                const auto index = size_t(slot - args.begin());
                if (memberArgs.size() != args.size() ||
                    memberArgs[index]->direction != (*slot)->direction)
                    return std::nullopt;
                declaration = memberArgs[index];
            }
            if (!addDispatchEndpoint(*declaration))
                return std::nullopt;
            if (const auto* externPartner = externClassMethodPartner(*declaration);
                externPartner && !addDispatchEndpoint(*externPartner))
                return std::nullopt;
        }
        if (!std::ranges::all_of(std::span(targetSymbols.data(), initialTargets),
                                 [&](const auto& target) {
            return std::ranges::any_of(endpoints, [&](SourceLocation endpoint) {
                return sameDeclaration(*target.symbol, endpoint);
            });
        }) || !collectConfiguredMethodReferences(endpoints, targetName, selected, true))
            return std::nullopt;
        hasRenamedClassMethod = methodName;
        firstOrdinaryTarget = targetSymbols.size();
    }
    bool renamedConstraintFamily = false;
    SmallVector<SourceLocation, 2> processedExternEndpoints;
    for (size_t targetIndex = firstOrdinaryTarget; targetIndex < targetSymbols.size(); targetIndex++) {
        ctx.throwIfCancelled("while finding references");
        const auto target = targetSymbols[targetIndex];
        const auto* targetSymbol = target.symbol;
        if (forRename && targetSymbol->name != renameTo) {
            if (auto* constraint = targetSymbol->as_if<ast::ConstraintBlockSymbol>()) {
                if (!renamedConstraintFamily && !collectConstraintRename(*constraint))
                    return std::nullopt;
                renamedConstraintFamily = true;
                continue;
            }
        }
        const auto* classMethod = getClassMethod(*targetSymbol);
        if (forRename && classMethod && !canRenameClassMethod(*targetSymbol, *classMethod, renameTo))
            return std::nullopt;
        const bool checkClassMethodUses = forRename && classMethod == targetSymbol &&
                                          targetSymbol->name != renameTo;
        hasRenamedClassMethod |= checkClassMethodUses;
        const auto targetDeclaration = getReferenceDeclarationLocation(*targetSymbol);
        if (forRename && targetSymbol->name != renameTo) {
            const auto* declaration = targetSymbol->getSyntax();
            if (declaration && declaration->kind == syntax::SyntaxKind::FunctionPrototype)
                declaration = declaration->parent;
            const auto* dpiImport = declaration ? declaration->as_if<syntax::DPIImportSyntax>()
                                                : nullptr;
            if (dpiImport && !dpiImport->c_identifier &&
                !preserveDpiLinkage(dpiImport->method->keyword, targetSymbol->name)) {
                return std::nullopt;
            }
        }
        if (forRename && targetSymbol->kind == ast::SymbolKind::ConfigBlock) {
            const auto& topOptions = options.getOrDefault<ast::CompilationOptions>().topModules;
            auto* library = targetSymbol->getSourceLibrary();
            if (topOptions.contains(targetSymbol->name) ||
                (library && topOptions.contains(fmt::format("{}.{}", library->name,
                                                            targetSymbol->name))))
                return std::nullopt;
        }
        // An expansion location can point at fixed macro text or at the start
        // of a pasted token. Neither is an independently editable declaration.
        if (forRename && sm.isMacroLoc(targetDeclaration) &&
            !ShallowAnalysis::editableMacroArgument(targetDeclaration, targetSymbol->name,
                                                   sm))
            return std::nullopt;
        if (const auto* partner = externClassMethodPartner(*targetSymbol)) {
            const auto partnerDeclaration = getReferenceDeclarationLocation(*partner);
            const SourceLocation endpoints[] = {sm.getFullyOriginalLoc(targetDeclaration),
                                                sm.getFullyOriginalLoc(partnerDeclaration)};
            if (std::ranges::any_of(processedExternEndpoints, [&](SourceLocation endpoint) {
                    return sameDeclaration(*targetSymbol, endpoint);
                }))
                continue;

            if (forRename) {
                const auto* partnerMethod = getClassMethod(*partner);
                if (!canRenameClassMethod(*partner, *partnerMethod, renameTo) ||
                    (sm.isMacroLoc(partnerDeclaration) &&
                     !ShallowAnalysis::editableMacroArgument(partnerDeclaration, partner->name,
                                                              sm)))
                    return std::nullopt;
                if (!std::ranges::all_of(std::span(targetSymbols.data(), initialTargets),
                                         [&](const auto& initial) {
                    return sameDeclaration(*initial.symbol, endpoints[0]) ||
                           sameDeclaration(*initial.symbol, endpoints[1]);
                }))
                    return std::nullopt;
            }

            processedExternEndpoints.push_back(endpoints[0]);
            processedExternEndpoints.push_back(endpoints[1]);
            addTargetSymbol(partner, target.analysis, target.analysisBuffer);
            for (const auto* endpoint : {targetSymbol, partner}) {
                if (auto declaration = physicalMemberDeclaration(*endpoint, sm, true)) {
                    declarations.push_back(*declaration);
                    if (includeDeclaration)
                        references.push_back(*declaration);
                }
                else if (forRename) {
                    return std::nullopt;
                }
            }

            bool configured = false;
            if (comp && m_designUsesConfiguredUnits) {
                if (m_nativeInputsFailed || !ensureConfiguredReferenceSources()) {
                    if (forRename)
                        return std::nullopt;
                }
                else {
                    configured =
                        configuredSources->contains(sm.getFullPath(analysis->getBuffer())) &&
                        std::ranges::all_of(endpoints, [&](SourceLocation endpoint) {
                            return configuredSources->contains(sm.getFullPath(endpoint.buffer()));
                        });
                    if (configured) {
                        const auto firstConfiguredReference = references.size();
                        if (!collectConfiguredMethodReferences(endpoints, targetName, targetSymbol)) {
                            if (forRename)
                                return std::nullopt;
                            if (snapshotRevision != m_snapshotRevision)
                                references.resize(firstConfiguredReference);
                        }
                    }
                }
            }
            if (!configured && !collectLocalExternReferences(endpoints, *targetSymbol))
                return std::nullopt;
            continue;
        }
        if (forRename && classMethod && getExternClassMethodPrototype(*classMethod))
            return std::nullopt;
        const auto existingReferenceCount = references.size();
        if (!target.analysis->addConfigReferences(references, targetDeclaration, targetName,
                                                   forRename, ctx))
            return std::nullopt;
        const auto firstBindReference = references.size();
        if (!target.analysis->addBindReferences(references, targetDeclaration, targetName,
                                                forRename, ctx))
            return std::nullopt;
        if (references.size() == firstBindReference && comp && m_designUsesConfiguredUnits) {
            // Package-only analyses do not own the active hierarchy, but a bound expression
            // can name an explicitly imported package member in its target scope.
            for (const auto& source : m_openDocs) {
                if (source == srcUri)
                    continue;
                auto sourceDoc = tryGetDocument(source);
                if (!sourceDoc || !sourceDoc->getSyntaxTree(ctx)->getMetadata().hasBindDirectives)
                    continue;
                auto sourceAnalysis = sourceDoc->getAnalysis(ctx);
                if (!sourceAnalysis->addBindReferences(references, targetDeclaration, targetName,
                                                       forRename, ctx))
                    return std::nullopt;
                if (references.size() != firstBindReference)
                    break;
            }
        }
        auto targetLoc = sm.getFullyOriginalLoc(targetDeclaration);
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

        const auto* targetScope = targetSymbol->getParentScope();
        const auto kind = targetSymbol->kind;
        const bool renameForwardType = forRename && renameTo != targetName &&
                                       getFirstForwardTypedef(*targetSymbol);
        if (renameForwardType && targetScope && targetScope->find(renameTo))
            return std::nullopt;
        if (forRename && renameTo != targetName && kind == ast::SymbolKind::TypeAlias &&
            targetScope && targetScope->asSymbol().kind == ast::SymbolKind::ClassType) {
            // A module can use the class through an interface port without mentioning its package.
            bool configured = false;
            if (comp && m_designUsesConfiguredUnits) {
                if (m_nativeInputsFailed || !ensureConfiguredReferenceSources())
                    return std::nullopt;
                configured = configuredSources->contains(sm.getFullPath(targetLoc.buffer())) &&
                    configuredSources->contains(sm.getFullPath(analysis->getBuffer()));
                if (configured && !collectConfiguredMethodReferences(std::span(&targetLoc, 1),
                                                                     targetName, targetSymbol))
                    return std::nullopt;
            }
            if (!configured) {
                for (const auto& openUri : m_openDocs) {
                    ctx.checkpoint("while finding class typedef references");
                    auto file = getDocument(openUri);
                    if (!file || sm.getSourceText(file->getBuffer()).find(targetName) ==
                                     std::string_view::npos)
                        continue;
                    auto fileAnalysis = file->getAnalysis(ctx);
                    if (!scanClassReferenceDocument(*file, *fileAnalysis, std::span(&targetLoc, 1),
                                                    targetName, targetSymbol, false)) {
                        return std::nullopt;
                    }
                }
            }
        }
        const bool unitMember = targetScope &&
            targetScope->asSymbol().kind == ast::SymbolKind::CompilationUnit &&
            kind != ast::SymbolKind::Definition && kind != ast::SymbolKind::Package &&
            kind != ast::SymbolKind::ConfigBlock;
        const bool collectedUnit = unitMember && addCompilationUnitReferences(
            references, *target.analysis, *targetScope, targetDeclaration, targetName, forRename,
            ctx);
        if (forRename && unitMember && !collectedUnit)
            return std::nullopt;

        // Add refs in declaration file, and remove declaration if requested
        for (auto* forward = getFirstForwardTypedef(*targetSymbol); forward;
             forward = forward->getNextForwardDecl()) {
            if (auto range = physicalIdentifierRange(forward->location, forward->name, sm)) {
                const auto declaration = toOriginalLocation(*range, sm);
                declarations.push_back(declaration);
                if (includeDeclaration)
                    references.push_back(declaration);
            }
        }
        if (targetDoc) {
            if (!collectedUnit) {
                auto targetAnalysis = targetDoc->getAnalysis(ctx);
                targetAnalysis->addLocalReferences(references, targetDeclaration, targetName, ctx);
            }
            if (auto declaration = physicalMemberDeclaration(*targetSymbol, sm)) {
                declarations.push_back(*declaration);
                if (includeDeclaration && std::ranges::none_of(references, [&](const auto& r) {
                        return r.uri == declaration->uri && r.range == declaration->range;
                    }))
                    references.insert(references.begin() + existingReferenceCount, *declaration);
            }
            if (!includeDeclaration) {
                if (auto range = physicalIdentifierRange(targetLoc, targetSymbol->name, sm)) {
                    auto declaration = toOriginalLocation(*range, sm);
                    declarations.push_back(declaration);
                    std::erase_if(references, [&](const lsp::Location& loc) {
                        return loc.uri == declaration.uri && loc.range == declaration.range;
                    });
                }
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
                // A nested definition is visible only in its declaring lexical scope. Its
                // references were already resolved above, against their actual declarations.
                if (targetScope && targetScope->asSymbol().kind != ast::SymbolKind::CompilationUnit &&
                    targetScope->asSymbol().kind != ast::SymbolKind::Root)
                    break;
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
                if (unitMember)
                    break;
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
                         (ast::Type::isKind(parentSymbol.kind) ||
                          targetSymbol->kind == ast::SymbolKind::AssertionPort)) {
                    // Resolve nested members and assertion formals after finding package references.
                    addMemberReferences(references, gParentSymbol, *targetSymbol, true, ctx);
                }
                else if (targetLoc.buffer() != target.analysisBuffer) {
                    target.analysis->addLocalReferences(references, targetDeclaration,
                                                        targetName, ctx);
                }
            }
        }

        if (const auto* method = classMethod == targetSymbol
                                     ? targetSymbol->as_if<ast::SubroutineSymbol>()
                                     : nullptr;
            comp && m_designUsesConfiguredUnits && method &&
            !method->isVirtual() && !method->flags.has(ast::MethodFlags::Constructor)) {
            const auto firstConfiguredReference = references.size();
            if (m_nativeInputsFailed) {
                if (forRename)
                    return std::nullopt;
            }
            else if (!collectConfiguredMethodReferences(std::span(&targetLoc, 1), targetName)) {
                const bool configuredTarget =
                    configuredSources->contains(sm.getFullPath(targetLoc.buffer())) &&
                    configuredSources->contains(sm.getFullPath(analysis->getBuffer()));
                if (forRename && (!configuredSourcesValid || configuredTarget))
                    return std::nullopt;
                if (snapshotRevision != m_snapshotRevision)
                    references.resize(firstConfiguredReference);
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
            if (!referenceDoc || !referenceDoc->hasAnalysis()) {
                if (checkClassMethodUses)
                    return std::nullopt;
                continue;
            }

            auto referenceAnalysis = referenceDoc->getAnalysis(ctx);
            auto referenceLoc = toSourceLocation(referenceAnalysis->getBuffer(),
                                                 references[i].range.start, sm);
            if (!referenceLoc) {
                if (checkClassMethodUses)
                    return std::nullopt;
                continue;
            }

            auto* referenceToken = referenceAnalysis->syntaxes.getWordTokenAt(*referenceLoc);
            if (!referenceToken) {
                if (checkClassMethodUses)
                    return std::nullopt;
                continue;
            }

            if (auto terminals = referenceAnalysis->getPathPulseTerminals(*referenceToken);
                std::ranges::any_of(terminals, [&](const auto& terminal) {
                    return toRange(terminal.range, sm) == references[i].range;
                })) {
                if (rename && (rename->spelling != renameTo ||
                               renameTo.find('$') != std::string_view::npos ||
                               !std::ranges::all_of(terminals, [&](const auto& terminal) {
                                   return toRange(terminal.range, sm) != references[i].range ||
                                          (terminal.symbol &&
                                           sameDeclaration(*terminal.symbol, targetLoc));
                               }))) {
                    return std::nullopt;
                }
                continue;
            }

            if (renameForwardType) {
                const auto* node = referenceAnalysis->syntaxes.getTokenParent(referenceToken);
                const auto* qualified = node && node->parent
                                            ? node->parent->as_if<syntax::ScopedNameSyntax>()
                                            : nullptr;
                const bool isQualified = qualified && qualified->right == node;
                const bool isEndLabel = node && node->kind == syntax::SyntaxKind::NamedBlockClause;
                if (!isQualified && !isEndLabel) {
                    const auto ownerLocation = targetScope ? sm.getFullyOriginalLoc(
                        targetScope->asSymbol().location) : SourceLocation{};
                    for (auto* scope = referenceAnalysis->getScopeAt(*referenceLoc); scope;
                         scope = scope->asSymbol().getParentScope()) {
                        if (scope == targetScope ||
                            (ownerLocation && sameDeclaration(scope->asSymbol(), ownerLocation)))
                            break;
                        if (scope->find(renameTo))
                            return std::nullopt;
                    }
                }
            }

            if (!includeDeclaration && targetScope &&
                targetScope->asSymbol().kind == ast::SymbolKind::InstanceBody) {
                const auto* node = referenceAnalysis->syntaxes.getTokenParent(referenceToken);
                if (node) {
                    auto binding = referenceAnalysis->getExternFormalBinding(*referenceToken,
                                                                                *node);
                    if (binding && binding->prototypeName == *referenceToken &&
                        sameDeclaration(*binding->symbol, targetLoc)) {
                        declarations.push_back(references[i]);
                        continue;
                    }
                }
            }

            if (checkClassMethodUses &&
                sm.getFullyOriginalLoc(referenceToken->location()) != targetLoc &&
                wouldRebindClassMethod(*referenceAnalysis, *referenceToken, renameTo))
                return std::nullopt;

            if (forRename && targetSymbol->name != renameTo &&
                !canRenameInterfaceTypeMember(*referenceAnalysis, *referenceToken, targetLoc))
                return std::nullopt;

            if (forRename && targetSymbol->kind == ast::SymbolKind::Subroutine &&
                targetSymbol->name != renameTo) {
                const auto* owner = referenceAnalysis->syntaxes.getTokenParent(referenceToken);
                const auto* dpiExport = owner ? owner->as_if<syntax::DPIExportSyntax>() : nullptr;
                if (dpiExport && dpiExport->name == *referenceToken &&
                    !dpiExport->c_identifier &&
                    !preserveDpiLinkage(dpiExport->functionOrTask, targetSymbol->name)) {
                    return std::nullopt;
                }
            }

            if (auto clocking = referenceAnalysis->getImplicitClockingSignals(*referenceToken);
                !clocking.empty()) {
                if (rename && targetSymbol->name != renameTo) {
                    const bool source = sameDeclaration(*clocking.front().source, targetLoc);
                    const bool clockvar = sameDeclaration(*clocking.front().clockvar, targetLoc);
                    if (source == clockvar ||
                        !std::ranges::all_of(clocking, [&](const auto& binding) {
                            return source == sameDeclaration(*binding.source, targetLoc) &&
                                   clockvar == sameDeclaration(*binding.clockvar, targetLoc);
                        })) {
                        return std::nullopt;
                    }
                    auto original = std::string(referenceToken->rawText());
                    if (original.starts_with('\\'))
                        original += ' ';
                    auto text = fmt::format("{} = {}", clockvar ? rename->spelling : original,
                                            source ? rename->spelling : original);
                    if (!addConnectionEdit(references[i], std::move(text)))
                        return std::nullopt;
                }
                continue;
            }

            if (isImplicitPortName(*referenceAnalysis, *referenceToken)) {
                // A shorthand is a use of both endpoints, without tying their identities.
                // Expanding references from one side must leave the other side independent.
                if (!rename)
                    continue;
                const auto symbols = referenceAnalysis->getSymbolsAtToken(referenceToken);
                if (symbols.size() < 2 || symbols.size() % 2)
                    return std::nullopt;
                const bool actual = sameDeclaration(*symbols[0], targetLoc);
                const bool formal = sameDeclaration(*symbols[1], targetLoc);
                if (!actual && !formal)
                    return std::nullopt;
                for (size_t j = 2; j < symbols.size(); j += 2) {
                    if (sameDeclaration(*symbols[j], targetLoc) != actual ||
                        sameDeclaration(*symbols[j + 1], targetLoc) != formal)
                        return std::nullopt;
                }
                std::string original(referenceToken->rawText());
                if (original.starts_with('\\'))
                    original += ' ';
                if (actual != formal) {
                    auto text = fmt::format("{}({})", formal ? rename->spelling : original,
                                            actual ? rename->spelling : original);
                    if (!addConnectionEdit(references[i], std::move(text)))
                        return std::nullopt;
                }
                continue;
            }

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

    if (forRename) {
        SmallVector<SourceLocation, 2> targets;
        for (const auto& target : targetSymbols)
            targets.push_back(getReferenceDeclarationLocation(*target.symbol));

        if (renameTo != targetName && std::ranges::any_of(targetSymbols, [](const auto& target) {
                return canBeWildcardEndpoint(*target.symbol);
            })) {
            auto compilation = analysis->getCompilation();
            if (comp && m_designUsesConfiguredUnits && !m_nativeInputsFailed) {
                compilation = comp->createActiveDesignContext(
                    {}, ctx, ServerCompilation::InstanceIndexMode::OnDemand).retainCompilation();
            }
            auto isTarget = [&](const ast::Symbol& symbol) {
                return std::ranges::any_of(targets, [&](SourceLocation loc) {
                    return sameDeclaration(symbol, sm.getFullyOriginalLoc(loc));
                });
            };
            if (compilation->getSourceManager() != &sm ||
                !collectWildcardPortEdits(*compilation, sm, targetName, renameTo, rename->spelling,
                                          isTarget, addConnectionEdit, ctx))
                return std::nullopt;
        }

        // A macro can mention a member without its source file appearing in the
        // name index used for ordinary references. Filter syntax before binding
        // documents for this proof. Looking up a document can extend docs.
        std::vector<std::shared_ptr<SlangDoc>> candidates;
        candidates.reserve(docs.size());
        for (const auto& [_, candidate] : docs)
            candidates.push_back(candidate);

        std::vector<lsp::Location> macroEdits;
        std::vector<lsp::Location> otherBindings;
        const auto name = targetName;
        for (const auto& candidate : candidates) {
            ctx.checkpoint("before checking macro rename uses");
            auto tree = candidate->getSyntaxTree(ctx);
            if (!tree)
                continue;
            collectTransformedMacroArguments(*tree, name, otherBindings, ctx);
            if (!ShallowAnalysis::hasExpandedName(*tree, name, ctx))
                continue;
            auto bound = candidate->getAnalysis(ctx);
            if (!bound->collectMacroRenameUses(targets, name, macroEdits, otherBindings, ctx))
                return std::nullopt;
        }

        // A macro argument can be emitted with unrelated receiver types. Without
        // rebinding its expansions under the new name, do not edit that method.
        if ((hasRenamedClassMethod || renamedConstraintFamily) && !macroEdits.empty())
            return std::nullopt;
        references.insert(references.end(), macroEdits.begin(), macroEdits.end());
        for (const auto& other : otherBindings) {
            if (std::ranges::any_of(references, [&](const lsp::Location& edit) {
                    return edit.uri == other.uri && edit.range == other.range;
                }))
                return std::nullopt;
        }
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
    if (newName.empty())
        return std::nullopt;

    std::string replacement;
    if (newName.front() == '\\') {
        // The trailing delimiter is not part of the identifier. Supply it
        // even when this edit is immediately followed by a dot or punctuation.
        newName.remove_prefix(1);
        while (!newName.empty() && isTabOrSpace(newName.back()))
            newName.remove_suffix(1);
        if (newName.empty() || !std::ranges::all_of(newName, [](char c) {
                return isPrintableASCII(c) && !isWhitespace(c);
            }))
            return std::nullopt;
        replacement = fmt::format("\\{} ", newName);
    }
    else {
        if (!isValidCIdChar(newName.front()) || isDecimalDigit(newName.front()) ||
            !std::ranges::all_of(newName.substr(1),
                                 [](char c) { return isValidCIdChar(c) || c == '$'; }))
            return std::nullopt;
        replacement = escapeIdentifier(newName).value_or(std::string(newName));
    }

    // Reuse getDocReferences to find all locations (including declaration)
    RenameEdits rename{.name = newName, .spelling = replacement, .connections = {}};
    auto references = getDocReferences(uri, position, /* includeDeclaration */ true, ctx, &rename);
    if (!references || references->empty()) {
        return std::nullopt;
    }

    // Group edits by URI
    std::unordered_map<std::string, std::vector<lsp::TextEdit>> changes;

    for (auto& [location, text] : rename.connections) {
        requireFixedScopeQueryCoordinates(location.uri);
        changes[location.uri.str()].push_back({.range = location.range, .newText = std::move(text)});
    }

    for (const auto& loc : *references) {
        ctx.checkpoint("during rename edit collection");
        if (std::ranges::any_of(rename.connections, [&](const auto& edit) {
                return edit.first.uri == loc.uri && edit.first.range == loc.range;
            }))
            continue;
        requireFixedScopeQueryCoordinates(loc.uri);
        lsp::TextEdit edit{
            .range = loc.range,
            .newText = replacement,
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
