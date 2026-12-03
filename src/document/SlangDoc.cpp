//------------------------------------------------------------------------------
// SlangDoc.cpp
// Implementation of SlangDoc class
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "document/SlangDoc.h"
#include "document/DocumentEdits.h"

#include "ServerDriver.h"
#include "ast/TrustedUvmLibrary.h"
#include "document/ShallowAnalysis.h"
#include "lsp/RequestContext.h"
#include "lsp/URI.h"
#include "util/Converters.h"
#include "util/DisposableParseRequest.h"
#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include "util/SyntaxSourceLease.h"
#include "util/UvmPhaseTrace.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>

#include "slang/ast/Compilation.h"
#include "slang/diagnostics/CompilationDiags.h"
#include "slang/diagnostics/DeclarationsDiags.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/diagnostics/ExpressionsDiags.h"
#include "slang/diagnostics/LookupDiags.h"
#include "slang/driver/SourceLoader.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/FlatMap.h"
#include "slang/util/OS.h"
#include "slang/util/String.h"
namespace server {

using namespace slang;

// Match DiagnosticEngine attribution: macro bodies report at the call site,
// while substituted arguments report at the argument's original location.
static SourceLocation diagnosticLocation(const SourceManager& sm, SourceLocation loc) {
    while (sm.isMacroLoc(loc))
        loc = sm.isMacroArgLoc(loc) ? sm.getOriginalLoc(loc) : sm.getExpansionLoc(loc);
    return loc;
}

namespace {
// Reject directive state not captured by SyntaxTree prefix checkpoints.
struct PrefixDirectives : syntax::SyntaxVisitor<PrefixDirectives> {
    bool unsupported = false;
    void visitToken(parsing::Token token) {
        for (auto t : token.trivia())
            if (t.kind == parsing::TriviaKind::Directive) {
                using K = syntax::SyntaxKind;
                switch (t.syntax()->kind) {
                    case K::BeginKeywordsDirective:
                    case K::EndKeywordsDirective:
                    case K::PragmaDirective:
                        unsupported = true;
                        break;
                    default:
                        break;
                }
            }
    }
};
bool prefixResumeSafe(const syntax::SyntaxTree& tree) {
    if (auto recorded = tree.isPrefixResumeSafe())
        return *recorded;
    PrefixDirectives directives;
    tree.root().visit(directives);
    return !directives.unsupported;
}
void cacheTrace(const char* event) {
    if (const char* path = std::getenv("SLANG_UVM_CACHE_TRACE"))
        if (auto* f = std::fopen(path, "a")) {
            std::fprintf(f, "%ld\t%s\n", long(slang::OS::getpid()), event);
            std::fclose(f);
        }
}
void prepareUvmPrefix(std::shared_ptr<syntax::SyntaxTree>& prefix, const SourceBuffer& buffer,
                      SourceManager& sm, const Bag& options) {
    auto pp = options.getOrDefault<parsing::PreprocessorOptions>();
    if (!pp.matchesUvmPrefixRoot(sm.getFullPath(buffer.id)))
        throw std::runtime_error("first root is not the selected UVM entry");
    if (pp.bufferChangeCB || !pp.keywordMapping.empty())
        throw std::runtime_error("callback / keyword mapping unsupported");
    if (!prefix || !hasValidBuffers(sm, prefix)) {
        prefix = syntax::SyntaxTree::fromBuffer(buffer, sm, options);
        cacheTrace("prefix-built");
    }
    auto& root = prefix->root().as<syntax::CompilationUnitSyntax>();
    if (root.members.size() != 1 ||
        root.members[0]->kind != syntax::SyntaxKind::PackageDeclaration ||
        root.members[0]->as<syntax::ModuleDeclarationSyntax>().header->name.valueText() !=
            "uvm_pkg")
        throw std::runtime_error("prefix must contain only uvm_pkg");
    if (!prefixResumeSafe(*prefix))
        throw std::runtime_error("prefix directive state unsupported");
}
std::shared_ptr<syntax::SyntaxTree> cachedUvmTree(std::shared_ptr<syntax::SyntaxTree>& prefix,
                                                  std::span<const SourceBuffer> buffers,
                                                  SourceManager& sm, const Bag& options,
                                                  bool trustedSemantics,
                                                  std::optional<std::string>& refusal) {
    if (buffers.size() < 2)
        throw std::runtime_error("multiple ordered roots required");
    prepareUvmPrefix(prefix, buffers[0], sm, options);
    auto pp = options.getOrDefault<parsing::PreprocessorOptions>();
    Bag suffixOptions = options;
    pp.predefines.clear();
    suffixOptions.set(pp);
    auto suffix = syntax::SyntaxTree::afterCachedPrefix(prefix, buffers.subspan(1), suffixOptions);
    if (!trustedSemantics) {
        try {
            validateUvmMacroEnvironment(*prefix, *suffix);
        }
        catch (const std::runtime_error& error) {
            // The suffix used ordinary preprocessing. Its exact syntax is
            // also the native result when the extra UVM macro contract fails.
            refusal = error.what();
        }
    }
    if (refusal) {
        auto nativeOptions = prefix->options();
        nativeOptions.insertOrGet<parsing::PreprocessorOptions>().captureUvmPrefix = false;
        return syntax::SyntaxTree::withCachedPrefixOwnedSuffix(prefix, std::move(suffix),
                                                               nativeOptions);
    }
    cacheTrace("prefix-reused");
    return syntax::SyntaxTree::withCachedPrefixOwnedSuffix(prefix, std::move(suffix));
}
} // namespace

namespace {
std::atomic<uint64_t> completionTextIdentity{1};
void replaceCompletionSourceBuffer(SourceBuffer& current, SourceBuffer next, uint64_t& identity) {
    if ((current.data.data() != next.data.data() || current.data.size() != next.data.size()) &&
        current.data != next.data)
        identity = completionTextIdentity.fetch_add(1, std::memory_order_relaxed);
    current = next;
}
} // namespace

SlangDoc::SlangDoc(ServerDriver& driver, URI uri, SourceBuffer buffer) :
    m_driver(driver), m_sourceManager(driver.sm), m_options(driver.options), m_uri(uri),
    m_wsRelativePathOffset(driver.getWsRelativePathOffset(m_uri.getPath())), m_buffer(buffer),
    m_completionTextIdentity(completionTextIdentity.fetch_add(1, std::memory_order_relaxed)) {
}

void SlangDoc::inheritCompletionTextIdentity(const SlangDoc& previous) {
    if (m_uri == previous.m_uri && m_version && m_version == previous.m_version &&
        getText() == previous.getText())
        m_completionTextIdentity = previous.m_completionTextIdentity;
}

std::optional<SourceLocation> SlangDoc::getLocation(const lsp::Position& position,
                                                    const lsp::RequestContext& ctx) {
    return toSourceLocation(getAnalysis(ctx)->getBuffer(), position, m_sourceManager);
}

std::shared_ptr<SlangDoc> SlangDoc::fromTree(ServerDriver& driver,
                                             std::shared_ptr<syntax::SyntaxTree> tree,
                                             bool requiresNativeReplay) {
    if (tree->getSourceBufferIds().empty())
        throw std::invalid_argument("Native compilation unit has no source buffers");
    auto buffer = SourceBuffer{
        .data = driver.sm.getSourceText(tree->getSourceBufferIds()[0]),
        .library = tree->getSourceLibrary(),
        .id = tree->getSourceBufferIds()[0],
    };
    auto uri = URI::fromFile(driver.sm.getFullPath(tree->getSourceBufferIds()[0]));
    auto ret = std::make_shared<SlangDoc>(driver, uri, buffer);
    NativeCompilationUnit unit;
    unit.options = tree->options();
    unit.library = tree->getSourceLibrary();
    unit.isLibraryUnit = tree->isLibraryUnit;
    unit.requiresNativeReplay = requiresNativeReplay;
    // SyntaxTree pushes roots in reverse order before preprocessing them. Included
    // buffers follow those roots and must never become separately parsed roots.
    for (auto id : tree->getSourceBufferIds()) {
        if (!driver.sm.getIncludedFrom(id).valid()) {
            unit.rootPaths.push_back(driver.sm.getFullPath(id));
            unit.rootSortKeys.push_back(driver.sm.getSortKey(id));
        }
    }
    std::reverse(unit.rootPaths.begin(), unit.rootPaths.end());
    std::reverse(unit.rootSortKeys.begin(), unit.rootSortKeys.end());
    if (unit.rootPaths.empty())
        throw std::invalid_argument("Native compilation unit has no source roots");

    auto sourceOptions = unit.options.getOrDefault<slang::driver::SourceOptions>();
    unit.requiresNativeReplay |= sourceOptions.singleUnit &&
                                 (unit.library ||
                                  (unit.isLibraryUnit && sourceOptions.librariesInheritMacros));
    // Driver callbacks can refer to one parse invocation's stack. They cannot
    // safely be retained for a later local replay of the options bag.
    if (auto* ppOptions = unit.options.get<parsing::PreprocessorOptions>())
        unit.requiresNativeReplay |= bool(ppOptions->bufferChangeCB);
    // Also recognize observed inherited definitions even for callers that did
    // not obtain the tree from Driver. This cannot recover overwritten inputs;
    // callers must explicitly mark other native consumers such as -C units.
    flat_hash_set<BufferID> ownBuffers;
    for (auto id : tree->getSourceBufferIds())
        ownBuffers.insert(id);
    for (auto id : tree->getPredefineBufferIds())
        ownBuffers.insert(id);
    auto externalDefinition = [&](const syntax::DefineDirectiveSyntax* definition) {
        if (!definition)
            return false;
        auto location = driver.sm.getFullyOriginalLoc(definition->name.location());
        if (!location.valid() || location == SourceLocation::NoLocation)
            return false;
        return !ownBuffers.contains(location.buffer());
    };
    for (auto definition : tree->getDefinedMacros())
        unit.requiresNativeReplay |= externalDefinition(definition);
    for (const auto& reference : tree->getMacroRefs()) {
        if (unit.requiresNativeReplay)
            break;
        unit.requiresNativeReplay |= externalDefinition(reference.definition);
    }
    ret->m_nativeCompilationUnit = std::move(unit);
    ret->m_tree = tree;
    if (driver.isUvmPrefixCacheEnabled() && !ret->m_nativeCompilationUnit->rootPaths.empty() &&
        !ret->requiresNativeReplay()) {
        try {
            auto buffer = driver.sm.readSource(ret->m_nativeCompilationUnit->rootPaths[0],
                                               ret->m_nativeCompilationUnit->library,
                                               ret->m_nativeCompilationUnit->rootSortKeys[0]);
            if (!buffer)
                throw std::runtime_error("missing UVM prefix root");
            auto prepared = syntax::SyntaxTree::preparedUvmPrefix(tree);
            if (prepared) {
                auto& root = prepared->root().as<syntax::CompilationUnitSyntax>();
                if (root.members.size() != 1 ||
                    root.members[0]->kind != syntax::SyntaxKind::PackageDeclaration ||
                    root.members[0]
                            ->as<syntax::ModuleDeclarationSyntax>()
                            .header->name.valueText() != "uvm_pkg")
                    throw std::runtime_error("captured prefix must contain only uvm_pkg");
                if (!prefixResumeSafe(*prepared))
                    throw std::runtime_error("captured prefix directive state unsupported");
                ret->m_uvmPrefixTree = std::move(prepared);
                cacheTrace("prefix-captured");
                cacheTrace("prefix-built");
            }
            else {
                if (ret->m_nativeCompilationUnit->rootPaths.size() == 1)
                    ret->m_uvmPrefixTree = tree;
                prepareUvmPrefix(ret->m_uvmPrefixTree, *buffer, driver.sm,
                                 ret->m_nativeCompilationUnit->options);
            }
        }
        catch (const std::exception& error) {
            ret->m_uvmPrefixDisabled = true;
            cacheTrace(error.what());
        }
    }
    return ret;
}

std::shared_ptr<SlangDoc> SlangDoc::fromText(ServerDriver& driver, const URI& uri,
                                             std::string_view text) {
    auto path = std::filesystem::weakly_canonical(uri.getPath()).string();
    SourceBuffer buffer;

    // Includes can cache either successful reads or failed lookups. An editor
    // buffer can supply a file before it has ever existed on disk.
    std::optional<SourceBuffer> existingBuffer;
    if (driver.sm.isCached(path)) {
        auto cached = driver.sm.readSource(path, nullptr);
        if (cached)
            existingBuffer = *cached;
    }
    if (existingBuffer) {
        if (existingBuffer->data.size() == text.size() + 1 &&
            existingBuffer->data.substr(0, text.size()) == text)
            return std::make_shared<SlangDoc>(driver, uri, *existingBuffer);
        SmallVector<char> newBuffer;
        newBuffer.insert(newBuffer.end(), text.begin(), text.end());
        if (newBuffer.empty() || newBuffer.back() != '\0')
            newBuffer.push_back('\0');
        buffer = driver.sm.replaceBuffer(existingBuffer->id, std::move(newBuffer));
    }
    else {
        // assignText preserves its path verbatim; use the same cache key as readSource
        // so dependency invalidation cannot replace editor text with disk contents.
        buffer = driver.sm.assignText(getU8Str(std::filesystem::weakly_canonical(path)), text);
    }

    return std::make_shared<SlangDoc>(driver, uri, buffer);
}

void SlangDoc::adoptNativeCompilationUnit(const SlangDoc& unit) {
    if (!unit.m_nativeCompilationUnit || !unit.m_tree ||
        m_sourceManager.getFullPath(m_buffer.id) != m_sourceManager.getFullPath(unit.m_buffer.id))
        throw std::invalid_argument("Native unit does not match editor document");
    m_nativeCompilationUnit = unit.m_nativeCompilationUnit;
    m_uvmPrefixTree = unit.m_uvmPrefixTree;
    m_uvmPrefixDisabled = unit.m_uvmPrefixDisabled;
    m_tree = unit.m_tree;
    replaceCompletionSourceBuffer(m_buffer, unit.m_buffer, m_completionTextIdentity);
    m_options = unit.m_options;
    invalidateAnalysis();
}

std::shared_ptr<SlangDoc> SlangDoc::open(ServerDriver& driver, const URI& uri) {
    auto buffer = driver.sm.readSource(uri.getPath(), nullptr);
    if (!buffer)
        return nullptr;
    return std::make_shared<SlangDoc>(driver, uri, *buffer);
}

std::optional<std::vector<std::shared_ptr<SlangDoc>>>
SlangDoc::getNativeDesignCompilationUnits(const lsp::RequestContext& ctx, bool& cachedTreesValidated) {
    return m_driver.getNativeDesignCompilationUnits(ctx, cachedTreesValidated);
}

const std::string_view SlangDoc::getText() const {
    // null terminator is included in data
    return m_sourceManager.getSourceText(m_buffer.id);
}

bool SlangDoc::isMacroOnly() {
    auto current = m_sourceManager.readSource(m_uri.getPath(), nullptr);
    if (!current)
        return false;
    auto buffer = *current;
    if (m_macroOnlyBuffer != buffer.id) {
        auto options = m_driver.options;
        auto ppOptions = options.getOrDefault<parsing::PreprocessorOptions>();
        ppOptions.maxIncludeDepth = 0;
        options.set(ppOptions);
        auto tree = syntax::SyntaxTree::fromBuffer(buffer, m_sourceManager, options);
        m_macroOnly = tree->root().as<syntax::CompilationUnitSyntax>().members.empty() &&
                      tree->getIncludeDirectives().empty() && tree->diagnostics().empty() &&
                      std::ranges::any_of(tree->getDefinedMacros(), [&](const auto* macro) {
                          return macro->name.location().buffer() == buffer.id;
                      });
        m_macroOnlyBuffer = buffer.id;
    }
    return m_macroOnly;
}

std::shared_ptr<syntax::SyntaxTree> SlangDoc::getSyntaxTree(const lsp::RequestContext& ctx,
                                                            bool syntaxOnly) {
    auto cwdPhase = m_sourceManager.beginFastCwdPhase();
    ctx.throwIfCancelled("before syntax tree");
    bool nativeSyntaxCurrent = false;
    if (isNativeCompilationUnit()) {
        ctx.checkpoint("before native compilation-unit syntax lookup");
        nativeSyntaxCurrent = m_driver.refreshNativeCompilationUnit(*this, ctx);
    }
    if (m_includeCompilation && m_driver.isPackageContextDeferred(m_uri)) {
        m_includeCompilation.reset();
        m_tree.reset();
        invalidateAnalysis();
        nativeSyntaxCurrent = false;
    }
    if (!isNativeCompilationUnit() && !m_driver.isPackageContextDeferred(m_uri) &&
        !m_driver.hasConfiguredCompilationInputs() && !m_driver.hasSourceContextHints() &&
        m_driver.getExplorePreincludeBuffers(m_buffer.id).empty()) {
        const auto& path = m_sourceManager.getFullPath(m_buffer.id);
        if (auto contexts = m_driver.getIncludeContexts(path, true, ctx); !contexts.empty()) {
            const auto& context = contexts.front();
            // Dependency discovery needs the owner CST before its semantics exist.
            if (syntaxOnly)
                return context.source->getSyntaxTree(ctx, true);
            auto compilation = context.source->getAnalysis(ctx)->getShallowCompilation();
            auto tree = compilation->getSyntaxTree();
            if (m_includeCompilation != compilation || m_tree != tree ||
                m_buffer.id != context.buffer) {
                invalidateAnalysis();
                m_tree = tree;
                replaceCompletionSourceBuffer(
                    m_buffer,
                    SourceBuffer{.data = m_sourceManager.getSourceText(context.buffer),
                                 .library = m_sourceManager.getLibraryFor(context.buffer),
                                 .id = context.buffer},
                    m_completionTextIdentity);
                m_options = tree->options();
                m_includeCompilation = std::move(compilation);
            }
            cwdPhase.finish();
            return m_tree;
        }
        if (m_includeCompilation) {
            m_includeCompilation.reset();
            m_tree.reset();
            invalidateAnalysis();
        }
    }
    if (!nativeSyntaxCurrent && !hasValidBuffers(m_sourceManager, m_tree)) {
        if (requiresNativeReplay())
            throw std::runtime_error("Native compilation unit requires SourceLoader replay to "
                                     "preserve preprocessing context");
        if (!m_sourceManager.isLatestData(m_buffer.id)) {
            auto current = m_sourceManager.readSource(m_uri.getPath(), nullptr);
            if (!current)
                throw lsp::RequestFailed(fmt::format("Cannot refresh document {}", m_uri.getPath()));
            replaceCompletionSourceBuffer(m_buffer, *current, m_completionTextIdentity);
        }
        ctx.checkpoint("before syntax parsing");
        DisposableParseRequest parseRequest(ctx, m_driver.isCooperativeAnalysisEnabled());
        if (m_nativeCompilationUnit) {
            const auto& unit = *m_nativeCompilationUnit;
            auto parseOptions = unit.options;
            parseRequest.apply(parseOptions);
            std::vector<SourceBuffer> buffers;
            buffers.reserve(unit.rootPaths.size());
            const std::filesystem::path documentPath(m_uri.getPath());
            for (size_t i = 0; i < unit.rootPaths.size(); ++i) {
                ctx.throwIfCancelled("before compilation-unit root");
                auto buffer = m_sourceManager.readSource(unit.rootPaths[i], unit.library,
                                                         unit.rootSortKeys[i]);
                if (!buffer)
                    throw std::runtime_error(
                        fmt::format("Cannot reload compilation-unit root {}: {}",
                                    unit.rootPaths[i].string(), buffer.error().message()));
                buffers.push_back(*buffer);
                if (unit.rootPaths[i] == documentPath)
                    replaceCompletionSourceBuffer(m_buffer, *buffer, m_completionTextIdentity);
            }
            std::shared_ptr<syntax::SyntaxTree> tree;
            bool nativeArchiveParse = false;
            tree = m_driver.resumeScopeLibrary(unit.rootPaths, buffers, parseOptions,
                                               unit.requiresNativeReplay, ctx,
                                               /*frozenFallback=*/false, &nativeArchiveParse);
            if (!tree && m_driver.isFrozenSourcesEnabled())
                tree = m_driver.resumeFrozenSources(unit.rootPaths, buffers, parseOptions,
                                                    unit.requiresNativeReplay, m_tree.get(), ctx);
            const bool allowUvmPrefix = m_driver.isUvmPrefixCacheEnabled() && !m_uvmPrefixDisabled;
            const auto* archive = parseOptions.get<syntax::PrecompiledUvmSyntax>();
            const bool nativeArchive =
                allowUvmPrefix && archive && archive->tree &&
                buffers.size() > 1 && &archive->tree->sourceManager() == &m_sourceManager &&
                unit.rootPaths.front() ==
                    (archive->entry.empty() ? archive->root / "uvm_pkg.sv" : archive->entry) &&
                // The native archive parser removes every occurrence of its entry.
                // Preserve the optional custom parse's root order for a repeated entry.
                (archive->forbidSourceParsing ||
                 std::ranges::count(unit.rootPaths, unit.rootPaths.front()) == 1);
            const bool trustedUvm = bool(m_driver.options.get<TrustedUvmImport>());
            auto declineUvmPrefix = [&](const char* reason) {
                m_uvmPrefixTree.reset();
                m_uvmPrefixDisabled = true;
                cacheTrace(reason);
            };
            if (!tree && allowUvmPrefix && !nativeArchive) {
                try {
                    std::optional<std::string> refusal;
                    tree = cachedUvmTree(m_uvmPrefixTree, buffers, m_sourceManager, parseOptions,
                                         trustedUvm, refusal);
                    if (refusal) {
                        declineUvmPrefix(refusal->c_str());
                        cacheTrace("native-prefix-result");
                    }
                }
                catch (const lsp::RequestCancelled&) {
                    throw;
                }
                catch (const std::exception& error) {
                    declineUvmPrefix(error.what());
                }
            }
            if (!tree) {
                // A declined prefix stays native for this document context. Do not keep
                // capturing checkpoints that cannot be consumed by later edits.
                if (unit.options.getOrDefault<parsing::PreprocessorOptions>().captureUvmPrefix) {
                    auto nativeOptions = parseOptions;
                    auto pp = nativeOptions.getOrDefault<parsing::PreprocessorOptions>();
                    pp.captureUvmPrefix = false;
                    nativeOptions.set(pp);
                    tree = syntax::SyntaxTree::fromBuffers(buffers, m_sourceManager, nativeOptions);
                }
                else
                    tree = syntax::SyntaxTree::fromBuffers(buffers, m_sourceManager, parseOptions);
                nativeArchiveParse = nativeArchive;
            }
            if (nativeArchive && nativeArchiveParse) {
                // A macro refusal disables optional UVM prefix consumers. The
                // completed native tree remains available to bind.
                cacheTrace("archive-native-parse");
                try {
                    if (!trustedUvm)
                        validateUvmMacroEnvironment(*archive->tree, *tree, true);
                    cacheTrace("prefix-reused");
                }
                catch (const std::exception& error) {
                    declineUvmPrefix(error.what());
                }
            }
            tree->isLibraryUnit = unit.isLibraryUnit;
            m_tree = std::move(tree);
            m_driver.updateFrozenSourcePlans(unit.rootPaths, m_tree);
        }
        else {
            auto parseOptions = m_options;
            parseRequest.apply(parseOptions);
            auto buffers = m_driver.getExplorePreincludeBuffers(m_buffer.id);
            if (buffers.empty()) {
                m_tree = m_driver.parseShallowTree(m_buffer, parseOptions, ctx);
            }
            else {
                buffers.push_back(m_buffer);
                // fromBuffers preprocesses in this order, while pushSource registers
                // buffers in reverse. The document remains sourceBufferIds.front(),
                // and every preinclude/nested include participates in normal validity checks.
                m_tree = syntax::SyntaxTree::fromBuffers(buffers, m_sourceManager, parseOptions);
            }
        }
        m_tree = retainSyntaxSourceStorage(m_sourceManager, std::move(m_tree));
        // A complete parse remains reusable even if its caller was cancelled.
        ctx.checkpoint("after syntax parsing");
    }
    cwdPhase.finish();
    return m_tree;
}

void SlangDoc::releaseSemanticCaches() {
    invalidateAnalysis();
    m_includeCompilation.reset();
}

void SlangDoc::releaseUnborrowedDesignAnalysis() {
    if (!m_analysis || m_analysis.use_count() != 1 ||
        !m_analysis->getShallowCompilation()->hasActiveDesign())
        return;
    if (m_version)
        m_releasedDesignAnalysisTree = m_analysis->getSyntaxTree();
    m_analysis.reset();
}

SlangDoc::AnalysisInputs SlangDoc::getAnalysisInputs(const lsp::RequestContext& ctx) {
    UvmPhaseTrace phases;
    auto cwdPhase = m_sourceManager.beginFastCwdPhase();
    ctx.throwIfCancelled("before analysis");
    auto indexRevision = m_driver.getDependencyIndexRevision();
    if (auto fixed = m_driver.trustedLibrarySourceContext(m_uri)) {
        // A prior rejected namespace can have left an explicit context error.
        // Re-resolve it against this edit before taking the owner shortcut.
        if (m_driver.hasExplicitContextError(m_uri)) {
            (void)m_driver.getIncludeContext(m_uri, nullptr, ctx);
            m_driver.requireExplicitContext(m_uri);
        }
        cwdPhase.finish();
        return {fixed->buffer, fixed->tree, {fixed->tree}, indexRevision};
    }
    ctx.checkpoint("before owner resolution");
    phases.mark("analysis-input-fixed-context");
    auto previousAnalysis = m_analysis;
    auto context = m_driver.getIncludeContext(
        m_uri, previousAnalysis ? previousAnalysis->getSyntaxTree().get() : nullptr, ctx);
    ctx.checkpoint("after owner resolution");
    phases.mark("analysis-input-owner");
    m_driver.requireExplicitContext(m_uri);
    const bool legacy = !m_driver.hasConfiguredCompilationInputs() &&
                        !m_driver.hasSourceContextHints() &&
                        m_driver.getExplorePreincludeBuffers(m_buffer.id).empty() &&
                        !m_driver.isPackageContextDeferred(m_uri);
    if (legacy && !(context && context->configuredUnitDeclaration)) {
        auto selected = getSyntaxTree(ctx);
        if (m_includeCompilation)
            context = ServerDriver::PackageIncludeContext{selected, m_buffer.id};
    }
    auto tree = context ? context->tree : getSyntaxTree(ctx);
    auto buffer = context ? context->buffer : m_buffer.id;
    ctx.checkpoint("before dependency resolution");
    auto trees = m_driver.getDependentTrees(tree, &m_uri, ctx);
    ctx.checkpoint("after dependency resolution");
    phases.mark("analysis-input-dependencies");
    // Resolving an explicit package reference can discover the owner for the first time.
    // Do not retain a standalone copy of the header alongside that package's include.
    if (!context) {
        ctx.checkpoint("before owner recheck");
        context = m_driver.getIncludeContext(m_uri, nullptr, ctx);
        ctx.checkpoint("after owner recheck");
        if (context) {
            tree = context->tree;
            buffer = context->buffer;
            ctx.checkpoint("before dependency resolution");
            trees = m_driver.getDependentTrees(tree, &m_uri, ctx);
            ctx.checkpoint("after dependency resolution");
        }
    }
    if (std::find(trees.begin(), trees.end(), tree) == trees.end())
        trees.insert(trees.begin(), tree);
    m_driver.requireExplicitContext(m_uri);
    m_driver.updatePackageContextKind(m_uri, tree);
    cwdPhase.finish();
    phases.mark("analysis-input-owner-recheck");
    return {buffer, std::move(tree), std::move(trees), indexRevision};
}

std::shared_ptr<ShallowAnalysis> SlangDoc::refreshAnalysis(const lsp::RequestContext& ctx) {
    auto cwdPhase = m_sourceManager.beginFastCwdPhase();
    auto inputs = getAnalysisInputs(ctx);
    auto analysis = buildAnalysis(inputs, ctx);
    cwdPhase.finish();
    m_analysis = analysis;
    m_analysisIndexRevision = inputs.indexRevision;
    m_analysisContextRevision = m_driver.getExplicitContextRevision(m_uri);
    return analysis;
}

std::shared_ptr<ShallowAnalysis> SlangDoc::buildAnalysis(const AnalysisInputs& inputs,
                                                       const lsp::RequestContext& ctx,
                                                       const lsp::Position* queryPosition) {
    const auto& [buffer, tree, trees, indexRevision] = inputs;
    (void)indexRevision;
    ctx.checkpoint("before analysis construction");
    auto analysisOptions = m_options;
    analysisOptions.set(ShallowQueryViewOptions{m_driver.isCooperativeAnalysisEnabled()});
    if (auto trusted = m_driver.options.get<TrustedUvmImport>()) {
        auto import = *trusted;
        import.enabled = m_driver.hasCompatibleTrustedNamespace();
        if (!import.enabled)
            ++import.library->namespaceDeclines;
        analysisOptions.set(std::move(import));
    }
    const auto queryLocation = queryPosition
        ? toSourceLocation(buffer, *queryPosition, m_sourceManager)
        : std::nullopt;
    auto analysis = m_includeCompilation && m_includeCompilation->getSyntaxTree() == tree
                        ? std::make_shared<ShallowAnalysis>(buffer, m_includeCompilation, ctx)
                        : std::make_shared<ShallowAnalysis>(m_sourceManager, buffer, tree,
                                                            analysisOptions, trees,
                                                            m_driver.comp.get(), ctx,
                                                            m_driver.isPackageQueryContext(m_uri),
                                                            queryLocation);
    auto topNames = analysis->getCompilation()->getRoot().topInstances |
                    std::views::transform([](const auto& top) { return top->name; });
    ctx.info("Analyzed {} with tops: {}", getWsRelativePath(), fmt::join(topNames, ", "));
    // Never publish a partially constructed or explicitly cancelled analysis.
    ctx.checkpoint("before analysis publication");
    return analysis;
}

std::pair<SlangDoc::AnalysisInputs, std::shared_ptr<ShallowAnalysis>> SlangDoc::
    getAnalysisAndInputs(const lsp::RequestContext& ctx, const lsp::Position* queryPosition) {
    UvmPhaseTrace phases;
    auto cwdPhase = m_sourceManager.beginFastCwdPhase();
    auto& cached = m_driver.m_scopedQueryView;
    if (cached && (!queryPosition || cached->uri != m_uri ||
                   cached->position != *queryPosition ||
                   cached->snapshotRevision != m_driver.getContextInputRevision() ||
                   !m_driver.comp || !m_driver.comp->hasCurrentModel()))
        cached.reset();
    auto inputs = getAnalysisInputs(ctx);
    phases.mark("analysis-resolved-graph");
    ctx.checkpoint("before resolved analysis reuse");
    const auto snapshot = m_driver.getContextInputRevision();
    const auto context = m_driver.getExplicitContextRevision(m_uri);
    const auto currentModel = [&] {
        return m_driver.comp->createActiveDesignContext({}, ctx).retainCompilation();
    };
    if (queryPosition && cached) {
        if (cached->uri == m_uri && cached->position == *queryPosition &&
            cached->snapshotRevision == snapshot && cached->indexRevision == inputs.indexRevision &&
            cached->indexRevision == m_driver.getDependencyIndexRevision() &&
            cached->contextRevision == context && cached->analysis->getBuffer() == inputs.buffer &&
            cached->analysis->getSyntaxTree() == inputs.tree && cached->inputs == inputs.trees &&
            cached->analysis->hasValidBuffers() && m_driver.comp && m_driver.comp->hasCurrentModel() &&
            cached->analysis->getShallowCompilation()->usesActiveDesign(*currentModel())) {
            m_driver.requireExplicitContext(m_uri);
            ctx.throwIfCancelled("before scoped query view reuse");
            phases.mark("scoped-query-view-reused");
            cwdPhase.finish();
            return {std::move(inputs), cached->analysis};
        }
        cached.reset();
    }
    auto analysis = m_analysis;
    if (!hasAnalysis() || m_analysisIndexRevision != inputs.indexRevision ||
        m_analysisIndexRevision != m_driver.getDependencyIndexRevision() ||
        m_analysisContextRevision != m_driver.getExplicitContextRevision(m_uri) ||
        m_analysis->getBuffer() != inputs.buffer || m_analysis->getSyntaxTree() != inputs.tree)
        analysis = buildAnalysis(inputs, ctx, queryPosition);
    phases.mark("analysis-resolved-reuse");
    m_driver.requireExplicitContext(m_uri);
    ctx.checkpoint("after resolved analysis reuse");
    cwdPhase.finish();
    if (!analysis->getShallowCompilation()->isRequestScoped()) {
        m_analysis = analysis;
        m_analysisIndexRevision = inputs.indexRevision;
        m_analysisContextRevision = m_driver.getExplicitContextRevision(m_uri);
    }
    else if (queryPosition && snapshot == m_driver.getContextInputRevision() &&
             context == m_driver.getExplicitContextRevision(m_uri) &&
             inputs.indexRevision == m_driver.getDependencyIndexRevision() && m_driver.comp &&
             m_driver.comp->hasCurrentModel() &&
             analysis->getShallowCompilation()->usesActiveDesign(*currentModel())) {
        cached.emplace(ServerDriver::ScopedQueryView{m_uri, *queryPosition, snapshot,
            inputs.indexRevision, context, analysis, inputs.trees});
    }
    return {std::move(inputs), std::move(analysis)};
}

bool SlangDoc::hasAnalysis() const {
    return m_analysis && m_analysis->hasValidBuffers();
}

std::shared_ptr<ShallowAnalysis> SlangDoc::getQueryAnalysis(const lsp::Position& position,
                                                         const lsp::RequestContext& ctx) {
    if (hasAnalysis() || !m_driver.isCooperativeAnalysisEnabled() || !m_driver.comp)
        return getAnalysis(ctx);

    return getAnalysisAndInputs(ctx, &position).second;
}

bool SlangDoc::hasMethodBodyQueryContext() const {
    if (hasAnalysis())
        return true;
    // An edit may restore a released view only after full diagnostics have
    // completed on the current root. Never do that for a dirty or partial model.
    return m_version && m_driver.comp && !m_driver.comp->needsDiagnosticPreparation() &&
           hasValidBuffers(m_sourceManager, m_releasedDesignAnalysisTree.lock());
}

std::shared_ptr<ShallowAnalysis> SlangDoc::getAnalysis(const lsp::RequestContext& ctx) {
    auto cwdPhase = m_sourceManager.beginFastCwdPhase();
    ctx.throwIfCancelled("before analysis");
    if (!hasAnalysis() || m_analysisIndexRevision != m_driver.getDependencyIndexRevision() ||
        m_analysisContextRevision != m_driver.getExplicitContextRevision(m_uri)) {
        refreshAnalysis(ctx);
    }
    else if (auto fixed = m_driver.trustedLibrarySourceContext(m_uri)) {
        // Construction selects the certified provider's projected source tree.
        // Validating it against the native include tree would rebuild the same
        // view on every query (and on every reference within a single request).
        // Resolve prior context errors and retain the same namespace / overlay
        // checks as getAnalysisInputs before accepting this immutable owner.
        if (m_driver.hasExplicitContextError(m_uri)) {
            (void)m_driver.getIncludeContext(m_uri, nullptr, ctx);
            m_driver.requireExplicitContext(m_uri);
        }
        if (m_analysis->getSyntaxTree() != fixed->tree ||
            m_analysis->getBuffer() != fixed->buffer)
            refreshAnalysis(ctx);
    }
    else {
        ctx.checkpoint("before cached owner resolution");
        auto previousAnalysis = m_analysis;
        auto context = m_driver.getIncludeContext(m_uri, previousAnalysis->getSyntaxTree().get(),
                                                  ctx);
        ctx.checkpoint("after cached owner resolution");
        auto expectedTree = context ? context->tree : getSyntaxTree(ctx);
        if (!(context && context->configuredUnitDeclaration) &&
            !m_driver.hasConfiguredCompilationInputs() && !m_driver.hasSourceContextHints() &&
            m_driver.getExplorePreincludeBuffers(m_buffer.id).empty() &&
            !m_driver.isPackageContextDeferred(m_uri))
            expectedTree = getSyntaxTree(ctx);
        if (!m_analysis || expectedTree != m_analysis->getSyntaxTree())
            refreshAnalysis(ctx);
    }
    m_driver.requireExplicitContext(m_uri);
    cwdPhase.finish();
    return m_analysis;
}

bool SlangDoc::textMatches(std::string_view text) {
    // Just compute line offsets to validate UTF-8
    auto bufText = getText();
    if (bufText.size() != text.size() + 1) {
        ERROR("Text size mismatch: have {}, expected {}", bufText.size(), text.size() + 1);
        return false;
    }
    if (std::memcmp(bufText.data(), text.data(), bufText.size()) != 0) {
        ERROR("Text content mismatch");
        return false;
    }
    return true;
}

SmallVector<char> applyDocumentChanges(
    std::string_view currentText, std::span<const lsp::TextDocumentContentChangeEvent> contentChanges,
    bool utf8Cols) {
    // From the LSP spec:
    //
    // The actual content changes. The content changes describe single state changes to the
    // document. So if there are two content changes c1 (at array index 0) and c2 (at array
    // index 1) for a document in state S then c1 moves the document from S to S' and c2 from
    // S' to S''. So c1 is computed on the state S and c2 is computed on the state S'.
    //
    // To mirror the content of a document using change events use the following approach:
    // - start with the same initial content
    // - apply the 'textDocument/didChange' notifications in the order you receive them.
    // - apply the `TextDocumentContentChangeEvent`s in a single notification in the order you
    //   receive them.
    //
    // Partial is defined in the variant first, so it will match first iff range and text are both
    // present. WholeDocument will match if text is present, but only be tried second. Less specific
    // cases are tried later.
    SmallVector<char> buffer;
    std::string_view textView = currentText;

    if (contentChanges.size() == 0) {
        throw std::invalid_argument("Empty document change list");
    }

    // LSP Position.character is UTF-16 code units unless the client negotiated utf-8

    auto getOffsets = [&](const lsp::Range& range) {
        const auto& start = range.start;
        const auto& end = range.end;
        size_t startLine = 0;
        size_t endLine = 0;
        size_t cursor = 0;
        const auto lastLine = std::max(start.line, end.line);
        // The edit needs two line starts. Do not scan or index the suffix
        // after the later line. Match SourceManager's paired-newline rules.
        for (size_t line = 0; line < lastLine;) {
            const auto newline = textView.find_first_of("\r\n", cursor);
            if (newline == std::string_view::npos)
                throw std::runtime_error(fmt::format("Range out of bounds: {},{} / {}", start.line,
                                                     end.line, line + 1));
            cursor = newline + 1;
            if (cursor < textView.size() && textView[cursor] != textView[newline] &&
                (textView[cursor] == '\r' || textView[cursor] == '\n'))
                ++cursor;
            ++line;
            if (line == start.line)
                startLine = cursor;
            if (line == end.line)
                endLine = cursor;
        }
        auto colToOffset = [&](size_t lineStart, lsp::uint character) -> size_t {
            if (utf8Cols)
                return lineStart + character;
            return lineStart + utf16ColumnToByte(textView.substr(lineStart), character);
        };
        auto startOffset = colToOffset(startLine, start.character);
        auto endOffset = startLine == endLine && start.character == end.character
                             ? startOffset
                             : colToOffset(endLine, end.character);
        if (startOffset > endOffset || endOffset >= textView.size()) {
            throw std::runtime_error(fmt::format("Range out of bounds: {}:{}-{}:{} / {} bytes",
                                                 start.line, start.character, end.line,
                                                 end.character, textView.size()));
        }
        return std::make_pair(startOffset, endOffset);
    };

    auto ensureNullTerminated = [&]() {
        if (buffer.empty() || buffer.back() != '\0')
            buffer.push_back('\0');
    };

    // Single change (most common)
    rfl::visit(
        [&](const auto& change) {
            using T = std::decay_t<decltype(change)>;
            if constexpr (std::is_same_v<T, lsp::TextDocumentContentChangePartial>) {
                auto offsets = getOffsets(change.range);
                buffer.append(textView.begin(), textView.begin() + offsets.first);
                buffer.append(change.text.begin(), change.text.end());
                buffer.append(textView.begin() + offsets.second, textView.end());
            }
            else {
                buffer.append(change.text.begin(), change.text.end());
            }
        },
        contentChanges[0]);
    ensureNullTerminated();

    // More than one change is rare- typically things like rename actions, or if there's some lag.
    for (size_t i = 1; i < contentChanges.size(); i++) {
        textView = std::string_view{buffer.data(), buffer.size()};
        rfl::visit(
            [&](const auto& change) {
                using T = std::decay_t<decltype(change)>;
                if constexpr (std::is_same_v<T, lsp::TextDocumentContentChangePartial>) {
                    auto offsets = getOffsets(change.range);
                    // handle deletes
                    if (offsets.second > offsets.first) {
                        buffer.erase(buffer.begin() + offsets.first,
                                     buffer.begin() + offsets.second);
                    }
                    // handle inserts
                    buffer.insert(buffer.begin() + offsets.first, change.text.begin(),
                                  change.text.end());
                }
                else {
                    // WholeDocument collapses all prior changes
                    buffer.clear();
                    buffer.append(change.text.begin(), change.text.end());
                    ensureNullTerminated();
                }
            },
            contentChanges[i]);
    }
    return buffer;
}

void SlangDoc::onChange(const std::vector<lsp::TextDocumentContentChangeEvent>& contentChanges,
                        SmallVector<char>* prepared) {
    if (contentChanges.empty()) {
        ERROR("Empty onChange event");
        return;
    }
    auto buffer = prepared ? std::move(*prepared)
                           : applyDocumentChanges(getText(), contentChanges,
                                                  m_driver.client.capabilities.utf8Positions);
    m_buffer = m_sourceManager.replaceBuffer(m_buffer.id, std::move(buffer));
    m_completionTextIdentity = completionTextIdentity.fetch_add(1, std::memory_order_relaxed);

    // Invalidate pointers to old buffer
    m_tree.reset();
    invalidateAnalysis();
    m_includeCompilation.reset();
}
bool SlangDoc::reloadBuffer() {
    auto result = m_sourceManager.reloadBuffer(m_buffer.id);
    if (!result) {
        ERROR("Failed to re-read buffer for {}: {}", m_uri.getPath(), result.error().message());
        return false;
    }
    m_buffer = *result;
    m_completionTextIdentity = completionTextIdentity.fetch_add(1, std::memory_order_relaxed);
    m_version.reset();
    m_tree.reset();
    invalidateAnalysis();
    m_includeCompilation.reset();
    return true;
}

void SlangDoc::issueParseDiagnostics(DiagnosticEngine& diagEngine) {
    for (auto& diag : getSyntaxTree()->diagnostics()) {
        if (m_includeCompilation &&
            m_sourceManager.getFullyOriginalLoc(diag.location).buffer() != m_buffer.id)
            continue;
        diagEngine.issue(diag);
    }
}

std::shared_ptr<ShallowAnalysis> SlangDoc::issueDiagnosticsTo(
    DiagnosticEngine& diagEngine, const lsp::RequestContext& ctx, SemanticDiagnosticBatch* batch,
    const AnalysisInputs* inputs) {
    std::shared_ptr<ShallowAnalysis> analysis;
    try {
        if (inputs && !hasAnalysis()) {
            m_driver.requireExplicitContext(m_uri);
            analysis = buildAnalysis(*inputs, ctx);
            m_analysis = analysis;
            m_analysisIndexRevision = inputs->indexRevision;
            m_analysisContextRevision = m_driver.getExplicitContextRevision(m_uri);
        }
        else
            analysis = getAnalysis(ctx);
    }
    catch (const lsp::RequestFailed&) {
        if (!m_driver.hasExplicitContextError(m_uri))
            throw;
        // Invalid explicit context never constructs or binds a Compilation.
        // Preserve the syntax/preprocessor evidence available in the selected
        // owner, or in the document alone when no owner can be selected.
        auto context = m_driver.getIncludeContext(m_uri, nullptr, ctx);
        auto tree = context ? context->tree : getSyntaxTree(ctx);
        auto buffer = context ? context->buffer : m_buffer.id;
        m_driver.issueExplorePreincludeDiagnostics(buffer);
        diagEngine.setMappingsFromPragmas(buffer);
        for (const auto& diag : tree->diagnostics())
            if (diagnosticLocation(m_sourceManager, diag.location).buffer() == buffer)
                diagEngine.issue(diag);
        return {};
    }
    m_driver.issueExplorePreincludeDiagnostics(analysis->getBuffer());
    // Without a uniquely validated automatic owner, context-dependent macro/type
    // diagnostics would be misleading. The driver emits a one-time selection warning.
    if (m_driver.isPackageContextDeferred(m_uri))
        return analysis;

    // Included documents must use their owner's preprocessing context, not a standalone parse.
    auto analysisBuffer = analysis->getBuffer();
    diagEngine.setMappingsFromPragmas(analysisBuffer);
    bool included = analysisBuffer != analysis->getSyntaxTree()->getSourceBufferIds().front();
    const bool hasPreincludes = m_driver.hasExplorePreincludes();
    flat_hash_map<BufferID, bool> preincludeBuffers;
    for (auto& diag : analysis->getSyntaxTree()->diagnostics()) {
        if (included || hasPreincludes) {
            auto location = diagnosticLocation(m_sourceManager, diag.location);
            if (included && location.buffer() != analysisBuffer)
                continue;
            if (hasPreincludes && location.valid()) {
                auto [entry, inserted] = preincludeBuffers.try_emplace(location.buffer(), false);
                if (inserted) {
                    const auto& path = m_sourceManager.getFullPath(location.buffer());
                    entry->second = !path.empty() && m_driver.isExplorePreinclude(URI::fromFile(path));
                }
                if (entry->second)
                    continue; // Shared preinclude diagnostics were issued once above.
            }
        }
        diagEngine.issue(diag);
    }

    // Parse and shallow compilation diagnostics
    // There will be many diags outside the buffer, like unknown modules.
    ctx.throwIfCancelled("before collecting semantic diagnostics");
    if (ctx.method() == "background/diagnostics")
        ctx.info("Collecting semantic diagnostics for {}", getWsRelativePath());
    auto semantic = batch ? batch->collect(analysis)
                          : SemanticDiagnosticBatch::Result{analysis->getSemanticDiagnostics(),
                                                            false};
    ctx.throwIfCancelled("before publishing semantic diagnostics");
    semantic.issueForBuffer(diagEngine, m_sourceManager, analysisBuffer);

    // Analysis on the shallow compilation (unused, multidriven, etc)
    // Eligible reuse requires no top instances, so the producer and recipient have
    // no driver-analysis diagnostics. Avoid triggering private semantic work again.
    static const Diagnostics emptyAnalysisDiagnostics;
    const auto& analysisDiagnostics =
        semantic.reused ? emptyAnalysisDiagnostics : analysis->getAnalysisDiags();
    ctx.throwIfCancelled("before publishing analysis diagnostics");
    for (auto& diag : analysisDiagnostics) {
        if (diagnosticLocation(m_sourceManager, diag.location).buffer() != analysisBuffer) {
            continue;
        }
        diagEngine.issue(diag);
    }
    return analysis;
}

std::vector<lsp::Range> SlangDoc::getInactiveRegions(const lsp::RequestContext& ctx,
                                                   std::shared_ptr<ShallowAnalysis> analysis) {
    ctx.throwIfCancelled("before collecting inactive regions");
    std::vector<lsp::Range> result;
    std::vector<SourceRange> syntaxRegions;
    try {
        // The publishing pass just resolved the owner. Reuse its preprocessing
        // view while inputs and context still match.
        if (!analysis || analysis != m_analysis || !analysis->hasValidBuffers() ||
            m_analysisIndexRevision != m_driver.getDependencyIndexRevision() ||
            m_analysisContextRevision != m_driver.getExplicitContextRevision(m_uri) ||
            m_driver.hasExplicitContextError(m_uri)) {
            if (m_driver.comp && m_driver.hasConfiguredCompilationInputs()) {
                // The configured source graph establishes the preprocessing
                // occurrence. Publishing its disabled text needs no symbols.
                auto inputs = getAnalysisInputs(ctx);
                analysis = m_analysis;
                if (!analysis || analysis->getSyntaxTree() != inputs.tree ||
                    analysis->getBuffer() != inputs.buffer) {
                    analysis.reset();
                    syntaxRegions = SyntaxIndexer::collectInactiveRegions(*inputs.tree,
                                                                         inputs.buffer);
                    ctx.checkpoint("after collecting syntax-only inactive regions");
                }
            }
            else
                analysis = getAnalysis(ctx);
        }
    }
    catch (const lsp::RequestFailed&) {
        if (!m_driver.hasExplicitContextError(m_uri))
            throw;
        return result;
    }
    const auto& regions = analysis ? analysis->syntaxes.disabledRegions : syntaxRegions;
    result.reserve(regions.size());

    for (const auto& region : regions) {
        result.push_back(toRange(region, m_sourceManager));
    }

    return result;
}

} // namespace server
