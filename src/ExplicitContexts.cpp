// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
#include "ServerDriver.h"
#include "document/SlangDoc.h"
#include "util/Converters.h"
#include "util/DisposableParseRequest.h"
#include "util/SlangExtensions.h"
#include "util/SyntaxSourceLease.h"
#include "util/UvmPhaseTrace.h"
#include <algorithm>
#include <iterator>
#include <ranges>
#include <set>
#include <unordered_set>

#include "slang/driver/SourceLoader.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxVisitor.h"

namespace server {
namespace {
std::filesystem::path normalized(const std::filesystem::path& path) {
    std::error_code error;
    auto result = std::filesystem::weakly_canonical(path, error);
    return error ? path.lexically_normal() : result;
}
bool containsPath(const SourceManager& sm, const syntax::SyntaxTree& tree,
                  const std::filesystem::path& path) {
    for (auto id : tree.getSourceBufferIds())
        if (sm.getFullPath(id) == path)
            return true;
    return false;
}
struct PackageIncludeMetadata {
    SmallVector<SourceRange> ranges;
    flat_hash_set<BufferID> declarations;
};

std::vector<BufferID> packageIncludes(const SourceManager& sm, const syntax::SyntaxTree& tree,
                                      auto&& includes,
                                      BufferID* unitDeclaration = nullptr,
                                      bool firstOnly = false,
                                      std::optional<PackageIncludeMetadata>* cached = nullptr,
                                      const lsp::RequestContext* ctx = nullptr) {
    std::vector<BufferID> result;
    std::optional<PackageIncludeMetadata> local;
    auto& metadata = cached ? *cached : local;
    for (auto id : includes) {
        if (ctx)
            ctx->checkpoint("during configured include occurrence");
        if (!metadata) {
            if (ctx)
                ctx->checkpoint("before indexing configured package include ranges");
            PackageIncludeMetadata collected;
            for (const auto& [node, _] : tree.getMetadata().nodeMeta) {
                if (cached || (unitDeclaration && !unitDeclaration->valid()))
                    collected.declarations.insert(
                        sm.getFullyExpandedLoc(node->header->name.location()).buffer());
                if (node->kind == syntax::SyntaxKind::PackageDeclaration)
                    collected.ranges.push_back(sm.getFullyExpandedRange(node->sourceRange()));
            }
            metadata.emplace(std::move(collected));
        }
        if (unitDeclaration && !unitDeclaration->valid() && metadata->declarations.contains(id))
            *unitDeclaration = id;
        if (metadata->ranges.empty())
            continue;
        for (auto location = sm.getIncludedFrom(id); location.valid();
             location = sm.getIncludedFrom(location.buffer())) {
            if (!std::ranges::any_of(metadata->ranges, [&](auto range) {
                    return range.contains(location);
                }))
                continue;
            if (std::ranges::find(result, id) == result.end())
                result.push_back(id);
            if (firstOnly)
                return result;
            break;
        }
    }
    return result;
}

auto matchingIncludes(const SourceManager& sm, const syntax::SyntaxTree& tree,
                      const std::filesystem::path& path) {
    return tree.getIncludeDirectives() | std::views::filter([&](const auto& include) {
               return include.buffer.id.valid() && sm.getFullPath(include.buffer.id) == path;
           }) | std::views::transform([](const auto& include) { return include.buffer.id; });
}
bool hasDirectDesignDeclaration(const SourceManager& sm, const syntax::SyntaxTree& tree,
                                const std::filesystem::path& path) {
    for (const auto& [node, _] : tree.getMetadata().nodeMeta) {
        if (node->kind == syntax::SyntaxKind::PackageDeclaration)
            continue;
        auto location = sm.getFullyExpandedLoc(node->header->name.location());
        if (location.valid() && sm.getFullPath(location.buffer()) == path)
            return true;
    }
    return false;
}
// A package view must not replace the actual specializations supplied by the design.
// Generic headers and out-of-block methods without a proven ordinary owner keep it.
bool needsPackageDesignContext(const SourceManager& sm, const syntax::SyntaxTree& tree,
                               const std::filesystem::path& path, auto&& includes) {
    auto target = [&](SourceLocation location) {
        location = sm.getFullyExpandedLoc(location);
        return location.valid() && sm.getFullPath(location.buffer()) == path;
    };
    std::vector<SourceLocation> includeSites;
    for (auto buffer : includes) {
        for (auto loc = sm.getIncludedFrom(buffer); loc.valid();
             loc = sm.getIncludedFrom(loc.buffer()))
            includeSites.push_back(loc);
    }
    auto containsTarget = [&](const syntax::SyntaxNode& node) {
        if (target(node.getFirstToken().location()) || target(node.getLastToken().location()))
            return true;
        auto range = sm.getFullyExpandedRange(node.sourceRange());
        return std::ranges::any_of(includeSites, [&](auto loc) { return range.contains(loc); });
    };
    for (auto* cls : tree.getMetadata().classDecls)
        if (cls->parameters && containsTarget(*cls))
            return true;
    bool needsDesign = false, inPackage = false;
    auto visitor = syntax::makeSyntaxVisitor(
        [&](auto& visitor, const syntax::FunctionDeclarationSyntax& node) {
            if (!inPackage)
                return;
            auto& name = *node.prototype->name;
            if (target(name.getFirstToken().location()) &&
                name.kind != syntax::SyntaxKind::IdentifierName &&
                name.kind != syntax::SyntaxKind::ConstructorName) {
                // Only a proven ordinary owner can discard design specializations.
                auto scoped = name.as_if<syntax::ScopedNameSyntax>();
                auto owner = scoped ? scoped->left->as_if<syntax::IdentifierNameSyntax>() : nullptr;
                const bool ordinaryOwner =
                    owner && std::ranges::any_of(tree.getMetadata().classDecls, [&](auto cls) {
                        return cls->parent == node.parent && !cls->parameters &&
                               cls->name.valueText() == owner->identifier.valueText();
                    });
                needsDesign |= !ordinaryOwner;
            }
            visitor.visitDefault(node);
        },
        [&](auto&, const syntax::KeywordNameSyntax& node) {
            // Preserve explicit RTL hierarchy lookups, including macro expansions
            // and package helpers on which the edited class can depend.
            needsDesign |= inPackage && node.kind == syntax::SyntaxKind::RootScope;
        },
        [&](auto& visitor, const syntax::ClassDeclarationSyntax& node) {
            if (inPackage)
                visitor.visitDefault(node);
        },
        [&](auto& visitor, const syntax::ModuleDeclarationSyntax& node) {
            if (node.kind != syntax::SyntaxKind::PackageDeclaration || !containsTarget(node))
                return;
            const auto previous = inPackage;
            inPackage = true;
            visitor.visitDefault(node);
            inPackage = previous;
        });
    tree.root().visit(visitor);
    return needsDesign;
}

bool isDirectPackageQuery(const SourceManager& sm, const syntax::SyntaxTree& tree,
                          BufferID buffer, const lsp::RequestContext& ctx) {
    const auto* unit = tree.root().as_if<syntax::CompilationUnitSyntax>();
    if (!unit || sm.getIncludedFrom(buffer))
        return false;
    auto owningRoot = [&](SourceLocation loc) {
        auto id = sm.getFullyExpandedLoc(loc).buffer();
        while (auto from = sm.getIncludedFrom(id))
            id = sm.getFullyExpandedLoc(from).buffer();
        return id;
    };
    bool hierarchicalName = false;
    auto inspect = syntax::makeSyntaxVisitor([&](auto& visitor, const syntax::ScopedNameSyntax& name) {
        // A dotted name can resolve through the design even without $root.
        hierarchicalName |= name.separator.kind == parsing::TokenKind::Dot;
        if (!hierarchicalName)
            visitor.visitDefault(name);
    });
    bool declaredPackage = false;
    for (auto* member : unit->members) {
        ctx.throwIfCancelled("during direct package query admission");
        const auto first = owningRoot(member->getFirstToken().location());
        const auto last = owningRoot(member->getLastToken().location());
        if (first != buffer && last != buffer)
            continue;
        if (first != last)
            return false;
        if (member->kind == syntax::SyntaxKind::EmptyMember)
            continue;
        if (member->kind != syntax::SyntaxKind::PackageDeclaration)
            return false;
        const auto& package = member->as<syntax::ModuleDeclarationSyntax>();
        declaredPackage |= sm.getFullyExpandedLoc(package.header->name.location()).buffer() == buffer;
        package.visit(inspect);
        if (hierarchicalName)
            return false;
    }
    return declaredPackage &&
           !needsPackageDesignContext(sm, tree, sm.getFullPath(buffer), std::span<const BufferID>{});
}

bool declaresPackageFrom(const SourceManager& sm, const syntax::SyntaxTree& tree,
                         std::string_view name, const std::filesystem::path& path) {
    for (const auto& [node, _] : tree.getMetadata().nodeMeta) {
        if (node->kind != syntax::SyntaxKind::PackageDeclaration ||
            node->header->name.valueText() != name)
            continue;
        for (auto location = sm.getFullyExpandedLoc(node->header->name.location());
             location.valid(); location = sm.getIncludedFrom(location.buffer()))
            if (sm.getFullPath(location.buffer()) == path)
                return true;
    }
    return false;
}
} // namespace

std::optional<BufferID> ServerDriver::findPackageInclude(
    const syntax::SyntaxTree& tree, const std::filesystem::path& target) const {
    auto includes = matchingIncludes(sm, tree, target);
    auto matches = packageIncludes(sm, tree, includes, nullptr, true);
    return matches.empty() ? std::nullopt : std::optional{matches.front()};
}

void ServerDriver::installConfiguredUnits(std::vector<std::shared_ptr<syntax::SyntaxTree>> trees) {
    ++m_configuredUnitInstallRevision;
    // Native CST tokens borrow source bytes. Published units and rollback recipes
    // can outlive a document edit, which retires the manager's old FileData.
    // Tie storage to each published tree rather than the current document or an
    // editing generation, so cancellation cannot leave a live CST with freed text.
    for (auto& tree : trees)
        tree = retainSyntaxSourceStorage(sm, std::move(tree));
    configureFrozenSources(trees);
    driver.syntaxTrees = trees;
    auto previous = std::move(m_configuredUnits);
    m_configuredUnits.clear();
    m_configuredUnits.reserve(trees.size());
    m_configuredPackageIndex.reset();
    m_configuredSourceIndex.reset();
    m_currentConfiguredTrees = trees;
    flat_hash_map<URI, std::shared_ptr<SlangDoc>> previousByUri;
    previousByUri.reserve(previous.size());
    for (const auto& document : previous)
        previousByUri.try_emplace(document->getURI(), document);
    // Distinct editor URIs can refer to the same physical root. Keep each
    // open document and its own version when installing its new native recipe.
    flat_hash_map<std::filesystem::path, SmallVector<SlangDoc*, 2>> openByPath;
    openByPath.reserve(m_openDocs.size());
    for (const auto& uri : m_openDocs) {
        if (auto open = docs.find(uri); open != docs.end())
            openByPath[sm.getFullPath(open->second->getBuffer())].push_back(open->second.get());
    }
    const bool inherited = driver.options.singleUnit.value_or(false) && trees.size() > 1;
    for (auto& tree : trees) {
        auto unit = SlangDoc::fromTree(*this, tree, inherited);
        // Full designs and include contexts can still hold these documents.
        // Rebind their native recipes without leaving stale document objects
        // pointing at a previous parse of the same input unit.
        if (auto existing = previousByUri.find(unit->getURI()); existing != previousByUri.end()) {
            existing->second->adoptNativeCompilationUnit(*unit);
            unit = existing->second;
        }
        m_configuredUnits.push_back(unit);
        if (auto open = openByPath.find(sm.getFullPath(unit->getBuffer())); open != openByPath.end())
            for (auto* document : open->second)
                document->adoptNativeCompilationUnit(*unit);
        if (!m_openDocs.contains(unit->getURI()))
            docs[unit->getURI()] = unit;
        for (auto buffer : tree->getSourceBufferIds()) {
            auto path = sm.getFullPath(buffer);
            if (!path.empty())
                m_buildSourceUris.emplace(URI::fromFile(path));
        }
    }
    m_configuredUnitRevision = m_snapshotRevision;
}

bool ServerDriver::refreshConfiguredUnits(const lsp::RequestContext& ctx, bool forceNative) {
    if (m_configuredUnits.empty() ||
        (!forceNative && m_configuredUnitRevision == m_snapshotRevision))
        return false;
    const bool previousReplay = m_nativeReplayInProgress;
    m_nativeReplayInProgress = true;
    auto restoreReplay = slang::ScopeGuard([&] { m_nativeReplayInProgress = previousReplay; });
    bool replay = forceNative;
    if (!replay && std::ranges::any_of(m_configuredUnits, [](const auto& unit) {
            return unit->requiresNativeReplay();
        })) {
        ctx.checkpoint("before validating refreshed inherited inputs");
        bool unchanged = m_currentConfiguredTrees.size() == m_configuredUnits.size();
        for (size_t i = 0; i < m_configuredUnits.size(); ++i) {
            ctx.throwIfCancelled("while validating refreshed inherited inputs");
            const auto& unit = m_configuredUnits[i];
            const auto tree = unit->getCachedSyntaxTree();
            if (!hasValidBuffers(sm, tree)) {
                replay = true;
                break;
            }
            // Documents with a shallow include view still go through normal lookup
            // so it can discard that view if its package context was deferred.
            unchanged = unchanged && tree == m_currentConfiguredTrees[i] &&
                        !unit->m_includeCompilation;
        }
        if (unchanged && !replay) {
            // The ordered graph is current. Per-document lookup would validate
            // each of these same buffers again.
            m_configuredUnitRevision = m_snapshotRevision;
            return true;
        }
    }
    if (replay) {
        ctx.checkpoint("before configured syntax parsing");
        DisposableParseRequest request(ctx, isCooperativeAnalysisEnabled());
        auto previousCheckpoint = std::move(driver.options.parseCheckpoint);
        auto restore = slang::ScopeGuard(
            [&] { driver.options.parseCheckpoint = std::move(previousCheckpoint); });
        driver.options.parseCheckpoint = request.callback();
        auto previousTrees = driver.syntaxTrees;
        bool installed = false;
        auto rollbackTrees = slang::ScopeGuard([&] {
            if (!installed)
                driver.syntaxTrees = std::move(previousTrees);
        });
        const bool parsed = driver.parseAllSources();
        ctx.checkpoint("after configured syntax parsing");
        request.finish(); // Installing complete units is an atomic state transition.
        m_nativeInputsFailed = m_configurationInputsFailed || !parsed;
        installConfiguredUnits(driver.syntaxTrees);
        installed = true;
    }
    else {
        std::vector<std::shared_ptr<syntax::SyntaxTree>> trees;
        trees.reserve(m_configuredUnits.size());
        // A shared include can invalidate several units. Publish frozen plans
        // only after all those units have reached the same configured graph.
        auto batchPlans = slang::ScopeGuard([&] { m_batchFrozenPlanUpdates = false; });
        m_batchFrozenPlanUpdates = true;
        for (const auto& unit : m_configuredUnits)
            trees.push_back(unit->getSyntaxTree(ctx));
        ctx.checkpoint("after configured syntax parsing");
        replanFrozenSources(trees);
        if (m_currentConfiguredTrees != trees) {
            m_configuredPackageIndex.reset();
            m_configuredSourceIndex.reset();
        }
        m_currentConfiguredTrees = std::move(trees);
        m_configuredUnitRevision = m_snapshotRevision;
    }
    return true;
}

bool ServerDriver::refreshNativeUnits(const lsp::RequestContext& ctx, bool force,
                                      const slang::syntax::SyntaxTree* validatedTree) {
    if (m_nativeReplayInProgress)
        return false;
    if (!force) {
        const bool native = std::ranges::any_of(m_configuredUnits, [](const auto& unit) {
            return unit->requiresNativeReplay();
        });
        if (!native)
            return false;
        if (m_configuredUnitRevision == m_snapshotRevision) {
            // Direct buffer replacement need not advance the protocol revision.
            // A pending revision already checks the inputs in refreshConfiguredUnits.
            // A checkpoint observer can replace buffers after the caller's check.
            if (ctx.hasCheckpointObserver())
                validatedTree = nullptr;
            ctx.checkpoint("before checking configured replay inputs");
            force = std::ranges::any_of(m_currentConfiguredTrees, [&](const auto& tree) {
                return (!validatedTree || tree.get() != validatedTree) && !hasValidBuffers(sm, tree);
            });
        }
    }
    if (!force && m_configuredUnitRevision == m_snapshotRevision)
        return false;
    m_nativeReplayInProgress = true;
    auto restore = slang::ScopeGuard([&] { m_nativeReplayInProgress = false; });
    refreshConfiguredUnits(ctx, force);
    if (m_nativeInputsFailed)
        throw std::runtime_error("Native SourceLoader replay failed to load configured inputs");
    if (comp)
        comp->invalidate();
    return true;
}

bool ServerDriver::refreshNativeCompilationUnit(SlangDoc& document,
                                               const lsp::RequestContext& ctx) {
    const bool requiresReplay = document.requiresNativeReplay();
    const auto tree = requiresReplay ? document.getCachedSyntaxTree() : nullptr;
    const bool current = requiresReplay && hasValidBuffers(sm, tree);
    const bool refreshed = refreshNativeUnits(ctx, requiresReplay && !current,
                                              current ? tree.get() : nullptr);
    if (!document.requiresNativeReplay())
        return false;
    if ((!refreshed && current) || hasValidBuffers(sm, document.getCachedSyntaxTree()))
        return true;
    auto unit = std::ranges::find_if(m_configuredUnits, [&](const auto& candidate) {
        return sm.getFullPath(candidate->getBuffer()) == sm.getFullPath(document.getBuffer());
    });
    if (unit == m_configuredUnits.end())
        throw std::runtime_error("Native compilation unit has no configured SourceLoader recipe");
    document.adoptNativeCompilationUnit(**unit);
    return hasValidBuffers(sm, document.getCachedSyntaxTree());
}

std::optional<std::vector<std::shared_ptr<SlangDoc>>>
ServerDriver::getNativeDesignCompilationUnits(const lsp::RequestContext& ctx,
                                                 bool& cachedTreesValidated) {
    cachedTreesValidated = false;
    if (m_nativeReplayInProgress)
        return std::nullopt;
    const bool refreshed = refreshNativeUnits(ctx, false);
    if (m_nativeInputsFailed || !m_designUsesConfiguredUnits ||
        !std::ranges::any_of(m_configuredUnits, [](const auto& unit) {
            return unit->requiresNativeReplay();
        }))
        return std::nullopt;
    // With no refresh, admission checked every tree in this exact ordered graph.
    // Replay crosses a callback before installing the result, so its caller must
    // verify the installed buffers before using them.
    cachedTreesValidated =
        !refreshed &&
        std::ranges::equal(m_configuredUnits, m_currentConfiguredTrees, {},
                           &SlangDoc::getCachedSyntaxTree);
    return m_configuredUnits;
}

SourceContextHints ServerDriver::getSourceHints(BufferID buffer, const lsp::RequestContext& ctx) {
    ctx.throwIfCancelled("before source hint lookup");
    auto text = sm.getSourceText(buffer);
    auto path = sm.getFullPath(buffer).string();
    auto found = m_sourceHints.find(path);
    if (found == m_sourceHints.end() || found->second.owner.expired() ||
        found->second.data != text.data() || found->second.size != text.size()) {
        auto pins = sm.retainBuffers({&buffer, 1});
        CachedSourceHints candidate;
        if (!pins.empty())
            candidate.owner = pins.front();
        candidate.data = text.data();
        candidate.size = text.size();
        if (text.find("slang-server:") != std::string_view::npos)
            candidate.hints = parseSourceContextHints({.data = text, .id = buffer}, sm, [&] {
                ctx.checkpoint("during source hint lexing");
            });
        ctx.checkpoint("before source hint cache commit");
        found = m_sourceHints.insert_or_assign(std::move(path), std::move(candidate)).first;
    }
    auto result = found->second.hints;
    result.bufferId = buffer.getId();
    if (result.owner)
        result.owner->range.bufferId = buffer.getId();
    for (auto& comment : result.sourceComments)
        comment.range.bufferId = buffer.getId();
    for (auto& issue : result.issues)
        issue.range.bufferId = buffer.getId();
    return result;
}

const SourceContextImportHints& ServerDriver::getImportHints(
    const std::shared_ptr<syntax::SyntaxTree>& tree, const lsp::RequestContext& ctx) {
    ctx.throwIfCancelled("before bound source hint lookup");
    if (m_boundHintsRevision != m_snapshotRevision) {
        std::erase_if(m_boundSourceHints, [](const auto& item) { return item.first.expired(); });
        m_boundHintsRevision = m_snapshotRevision;
    }
    auto found = m_boundSourceHints.find(tree);
    if (found == m_boundSourceHints.end()) {
        SourceContextImportHints candidate;
        for (auto id : tree->getSourceBufferIds()) {
            auto hints = getSourceHints(id, ctx);
            if (hints.sourceComments.empty())
                continue;
            auto bound = bindSourceImportHints(*tree, hints, [&] {
                ctx.checkpoint("during source import binding");
            });
            candidate.imports.insert(candidate.imports.end(), bound.imports.begin(),
                                     bound.imports.end());
            candidate.issues.insert(candidate.issues.end(), bound.issues.begin(),
                                    bound.issues.end());
        }
        ctx.checkpoint("before import hint cache commit");
        found = m_boundSourceHints.emplace(tree, std::move(candidate)).first;
    }
    return found->second;
}

void ServerDriver::addExplicitContextError(const URI& target, std::string message,
                                           std::optional<SourceContextHintRange> hint) {
    m_explicitContexts.insert(target);
    lsp::Diagnostic diagnostic{.range = {{0, 0}, {0, 0}},
                               .severity = lsp::DiagnosticSeverity::Error,
                               .code = std::string("context-unavailable"),
                               .source = "slang-server",
                               .message =
                                   std::move(message) +
                                   "; semantic diagnostics are not available for this context."};
    std::vector<lsp::DiagnosticRelatedInformation> related;
    if (hint) {
        auto location = toLocation(SourceLocation{BufferID{hint->bufferId, ""}, hint->begin}, sm);
        if (location.uri == target)
            diagnostic.range = location.range;
        related.push_back({.location = location, .message = "Source context directive"});
    }
    else {
        if (m_config.compilationFilelist.value()) {
            auto path = std::filesystem::path(*m_config.compilationFilelist.value());
            if (path.is_relative())
                path = std::filesystem::path(m_workspacePathPrefix) / path;
            related.push_back(
                {.location = {.uri = URI::fromFile(normalized(path)), .range = {{0, 0}, {0, 0}}},
                 .message = "Configured compilation filelist"});
        }
        for (const auto& source : m_config.flagsByFile.value())
            related.push_back(
                {.location = {.uri = URI::fromFile(source.filePath), .range = {{0, 0}, {0, 0}}},
                 .message = "Configured compilation input"});
    }
    if (!related.empty())
        diagnostic.relatedInformation = std::move(related);
    auto& errors = m_explicitContextErrors[target];
    if (std::none_of(errors.begin(), errors.end(), [&](const auto& old) {
            return old.message == diagnostic.message && old.range == diagnostic.range;
        }))
        errors.push_back(std::move(diagnostic));
}
bool ServerDriver::hasExplicitContextError(const URI& uri) const {
    auto found = m_explicitContextErrors.find(uri);
    return found != m_explicitContextErrors.end() && !found->second.empty();
}
void ServerDriver::requireExplicitContext(const URI& uri) const {
    if (hasExplicitContextError(uri))
        throw lsp::RequestFailed(m_explicitContextErrors.at(uri).front().message);
}
void ServerDriver::issueExplicitContextDiagnostics(const URI& uri) {
    auto found = m_explicitContextErrors.find(uri);
    if (found == m_explicitContextErrors.end())
        return;
    std::vector<lsp::Diagnostic> result;
    if (auto old = diagClient->renderedDiagnostics().find(uri);
        old != diagClient->renderedDiagnostics().end())
        result = old->second.values();
    result.insert(result.end(), found->second.begin(), found->second.end());
    diagClient->replaceRendered(uri, std::move(result));
}
bool ServerDriver::isPackageOnlyContext(const URI& uri) const {
    return !comp && m_packageOnlyContexts.contains(uri);
}
bool ServerDriver::isPackageQueryContext(const URI& uri) const {
    return (!comp || isCooperativeAnalysisEnabled()) && m_packageOnlyContexts.contains(uri);
}
uint64_t ServerDriver::getExplicitContextRevision(const URI& uri) const {
    return m_explicitContexts.contains(uri) || hasConfiguredCompilationInputs() ? m_snapshotRevision
                                                                                : 0;
}

std::vector<std::filesystem::path> ServerDriver::collectContextWatchPathInputs() const {
    if (!isFrozenSourcesEnabled() && (comp || !hasConfiguredCompilationInputs()) &&
        !hasSourceContextHints() && !m_config.uvm.value())
        return {};
    UvmPhaseTrace phases;
    std::vector<std::filesystem::path> paths(m_uvmWatchPaths.begin(), m_uvmWatchPaths.end());
    for (const auto& [path, _] : driver.getCommandFileMetadata())
        paths.push_back(path);
    for (const auto& path : driver.sourceLoader.getFailedLiteralPaths())
        paths.push_back(path);
    if (m_config.compilationFilelist.value()) {
        auto path = std::filesystem::path(*m_config.compilationFilelist.value());
        if (path.is_relative())
            path = std::filesystem::path(m_workspacePathPrefix) / path;
        paths.push_back(normalized(path));
    }
    phases.mark("watch-path-seeds");
    // Included documents commonly retain the same configured syntax tree.
    // The result is a set union: resolve each tree and BufferID once in this
    // call, while rebuilding the union on the next input revision as before.
    std::unordered_set<const syntax::SyntaxTree*> visitedTrees;
    std::unordered_set<BufferID> visitedBuffers;
    auto collectBuffer = [&](BufferID buffer) {
        if (visitedBuffers.insert(buffer).second) {
            const auto& path = sm.getFullPath(buffer);
            if (!path.empty())
                paths.push_back(path);
        }
    };
    auto collect = [&](const std::shared_ptr<syntax::SyntaxTree>& tree) {
        if (tree && visitedTrees.insert(tree.get()).second)
            for (auto buffer : tree->getSourceBufferIds())
                collectBuffer(buffer);
    };
    if (hasConfiguredCompilationInputs() || hasSourceContextHints()) {
        for (const auto& tree : m_currentConfiguredTrees)
            collect(tree);
        for (const auto& [uri, doc] : docs) {
            collectBuffer(doc->getBuffer());
            collect(doc->getCachedSyntaxTree());
            collect(doc->getCachedAnalysisTree());
        }
    }
    phases.mark("watch-path-tree-union");
    // Failed literal targets must remain watched so recreation can repair context.
    // Only current physical owner metadata and active import bindings participate.
    for (const auto& [source, cached] : m_sourceHints) {
        const auto& hints = cached.hints;
        if (hints.owner && sm.isLatestData(BufferID{hints.bufferId, ""}))
            paths.push_back(
                normalized(std::filesystem::path(source).parent_path() / hints.owner->path));
    }
    for (const auto& [weakTree, hints] : m_boundSourceHints) {
        auto tree = weakTree.lock();
        if (!tree || !hasValidBuffers(sm, tree))
            continue;
        for (const auto& hint : hints.imports)
            paths.push_back(normalized(
                sm.getFullPath(BufferID{hint.range.bufferId, ""}).parent_path() / hint.path));
    }
    phases.mark("watch-path-hints");
    return paths;
}

namespace {
bool sameNativeWatchPaths(const std::vector<std::filesystem::path>& a,
                          const std::vector<std::filesystem::path>& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](const auto& left, const auto& right) {
               return left.native() == right.native();
           });
}
std::vector<std::filesystem::path> normalizeWatchPaths(std::vector<std::filesystem::path> paths) {
    UvmPhaseTrace phases;
    for (auto& path : paths)
        path = path.lexically_normal();
    std::erase(paths, std::filesystem::path{});
    // Watch registrations have no path-component ordering requirement. Compare
    // the normalized native spelling directly instead of walking components
    // again for every comparison in this sort.
    std::sort(paths.begin(), paths.end(),
              [](const auto& left, const auto& right) { return left.native() < right.native(); });
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    phases.mark("watch-path-normalize-sort");
    return paths;
}
} // namespace

std::vector<std::filesystem::path> ServerDriver::getContextWatchPaths() const {
    return normalizeWatchPaths(collectContextWatchPathInputs());
}

std::shared_ptr<const std::vector<std::filesystem::path>> ServerDriver::getContextWatchCatalogue()
    const {
    if (!m_config.experimentalMethodBodyQueries.value() ||
        !m_config.experimentalMethodBodyCertification.value())
        return std::make_shared<const std::vector<std::filesystem::path>>(getContextWatchPaths());
    // Collect every current input as before. Only the pure lexical transform
    // is memoized, by exact owned path values, without syntax/model owners or
    // any successful filesystem/content/version witness.
    auto paths = collectContextWatchPathInputs();
    if (m_contextWatchCatalogue && sameNativeWatchPaths(paths, m_contextWatchRawPaths)) {
        UvmPhaseTrace phases;
        phases.mark("watch-path-catalogue-reuse");
        return m_contextWatchCatalogue;
    }
    auto rawPaths = paths;
    auto normalizedPaths = normalizeWatchPaths(std::move(paths));
    auto catalogue = m_contextWatchCatalogue;
    if (!catalogue || !sameNativeWatchPaths(normalizedPaths, *catalogue))
        catalogue = std::make_shared<const std::vector<std::filesystem::path>>(
            std::move(normalizedPaths));
    // Publish the exact key only after its complete value is ready. Allocation
    // failure must never associate new inputs with an older sorted catalogue.
    m_contextWatchRawPaths = std::move(rawPaths);
    m_contextWatchCatalogue = std::move(catalogue);
    return m_contextWatchCatalogue;
}

struct ServerDriver::ConfiguredSourceIndex {
    struct Occurrences {
        size_t unit;
        SmallVector<BufferID, 2> sources, includes;
    };
    flat_hash_map<std::filesystem::path, SmallVector<Occurrences, 2>> byPath;
    std::vector<std::shared_ptr<syntax::SyntaxTree>> trees;
    // Container references must remain valid if a checkpoint resolves another unit.
    std::map<const syntax::SyntaxTree*, std::optional<PackageIncludeMetadata>> packageMetadata;
    // Each classification covers all occurrences of a path in the same tree.
    // Key it by the first include buffer to avoid storing a second copy of the path.
    flat_hash_map<const syntax::SyntaxTree*, flat_hash_map<BufferID, bool>> designRequirements;
};

void ServerDriver::updatePackageContextKind(const URI& uri,
                                            const std::shared_ptr<syntax::SyntaxTree>& tree) {
    if ((comp && !isCooperativeAnalysisEnabled()) || !m_packageOnlyContexts.contains(uri))
        return;
    auto document = docs.find(uri);
    if (document == docs.end())
        return;
    const auto& path = sm.getFullPath(document->second->getBuffer());
    const auto applyKind = [&](bool needsDesign) {
        if (needsDesign)
            m_packageOnlyContexts.erase(uri);
        else
            m_packageOnlyContexts.insert(uri);
    };
    const auto index = m_configuredSourceIndex;
    if (comp && index) {
        if (auto targets = index->byPath.find(path); targets != index->byPath.end()) {
            auto occurrence = std::ranges::find_if(targets->second, [&](const auto& candidate) {
                return index->trees[candidate.unit] == tree && !candidate.includes.empty();
            });
            if (occurrence != targets->second.end()) {
                auto& classifications = index->designRequirements[tree.get()];
                auto key = occurrence->includes.front();
                auto cached = classifications.find(key);
                if (cached == classifications.end()) {
                    const bool needsDesign = hasDirectDesignDeclaration(sm, *tree, path) ||
                                             needsPackageDesignContext(sm, *tree, path,
                                                                       occurrence->includes);
                    cached = classifications.emplace(key, needsDesign).first;
                }
                applyKind(cached->second);
                return;
            }
        }
    }
    const bool cacheKind = isCooperativeAnalysisEnabled();
    if (cacheKind && m_packageContextKind && m_packageContextKind->tree.lock() == tree &&
        m_packageContextKind->path == path && m_packageContextKind->fullDesign == bool(comp)) {
        applyKind(m_packageContextKind->needsDesign);
        return;
    }
    const bool needsDesign =
        hasDirectDesignDeclaration(sm, *tree, path) ||
        (comp && needsPackageDesignContext(sm, *tree, path, matchingIncludes(sm, *tree, path)));
    if (cacheKind)
        m_packageContextKind = PackageContextKind{tree, path, bool(comp), needsDesign};
    applyKind(needsDesign);
}

std::shared_ptr<ServerDriver::ConfiguredSourceIndex> ServerDriver::getConfiguredSourceIndex(
    const lsp::RequestContext& ctx) {
    if (!m_configuredSourceIndex) {
        auto candidate = std::make_shared<ConfiguredSourceIndex>();
        auto& trees = candidate->trees;
        trees = m_currentConfiguredTrees;
        for (size_t unit = 0; unit < trees.size(); ++unit) {
            ctx.checkpoint("during configured source owner indexing");
            const auto add = [&](BufferID buffer, bool include) {
                if (!buffer.valid())
                    return;
                auto& units = candidate->byPath[sm.getFullPath(buffer)];
                if (units.empty() || units.back().unit != unit)
                    units.push_back({unit, {}, {}});
                auto& buffers = include ? units.back().includes : units.back().sources;
                buffers.push_back(buffer);
            };
            for (auto id : trees[unit]->getSourceBufferIds())
                add(id, false);
            for (const auto& include : trees[unit]->getIncludeDirectives())
                add(include.buffer.id, true);
        }
        if (trees != m_currentConfiguredTrees)
            throw lsp::RequestFailed("Configured syntax changed during source owner indexing");
        m_configuredSourceIndex = std::move(candidate);
    }
    return m_configuredSourceIndex;
}

std::optional<ServerDriver::PackageIncludeContext> ServerDriver::getMacroTraceContext(
    const ShallowAnalysis& analysis, const lsp::RequestContext& ctx) {
    PackageIncludeContext current{analysis.getSyntaxTree(), analysis.getBuffer()};
    if (m_configuredUnits.empty() || (comp && !m_designUsesConfiguredUnits))
        return current;

    refreshConfiguredUnits(ctx);
    if (m_nativeInputsFailed)
        return {};
    const auto index = getConfiguredSourceIndex(ctx);
    auto entries = index->byPath.find(sm.getFullPath(current.buffer));
    if (entries == index->byPath.end())
        return current;

    std::optional<PackageIncludeContext> only;
    bool ambiguous = false;
    for (const auto& entry : entries->second) {
        ctx.checkpoint("during nested macro source occurrence lookup");
        const auto& tree = index->trees[entry.unit];
        for (auto buffers : {std::span<const BufferID>(entry.sources),
                             std::span<const BufferID>(entry.includes)}) {
            for (auto id : buffers) {
                if (tree == current.tree && id == current.buffer)
                    return current;
                if (!only)
                    only = PackageIncludeContext{tree, id};
                else if (only->tree != tree || only->buffer != id)
                    ambiguous = true;
            }
        }
    }
    if (ambiguous || !only || sm.getSourceText(only->buffer) != sm.getSourceText(current.buffer))
        return {};
    return only;
}

bool ServerDriver::addCompilationUnitReferences(std::vector<lsp::Location>& references,
                                               const ShallowAnalysis& analysis,
                                               const ast::Scope& unit,
                                               SourceLocation declaration,
                                               std::string_view name,
                                               bool forRename,
                                               const lsp::RequestContext& ctx) {
    auto isOwningTree = [&](const std::shared_ptr<syntax::SyntaxTree>& tree) {
        const auto* root = &tree->root();
        while (root->parent)
            root = root->parent;
        return root == unit.asSymbol().getSyntax();
    };
    const auto trees = unit.getCompilation().getSyntaxTrees();
    auto owning = std::ranges::find_if(trees, isOwningTree);
    auto tree = owning == trees.end() ? nullptr : *owning;

    std::shared_ptr<ConfiguredSourceIndex> index;
    if (!m_configuredUnits.empty() && (!comp || m_designUsesConfiguredUnits)) {
        refreshConfiguredUnits(ctx);
        if (m_nativeInputsFailed)
            return false;
        index = getConfiguredSourceIndex(ctx);
        const auto buffer = sm.getFullyExpandedLoc(declaration).buffer();
        if (auto candidates = index->byPath.find(sm.getFullPath(buffer));
            candidates != index->byPath.end()) {
            auto exact = std::ranges::find_if(candidates->second, [&](const auto& entry) {
                return isOwningTree(index->trees[entry.unit]);
            });
            if (exact != candidates->second.end())
                tree = index->trees[exact->unit];
            else if (candidates->second.size() == 1)
                tree = index->trees[candidates->second.front().unit];
            else
                return false;
        }
    }
    if (!hasValidBuffers(sm, tree))
        return false;

    std::shared_ptr<ShallowCompilation> owner;
    if (analysis.getSyntaxTree() == tree)
        owner = analysis.getShallowCompilation();

    // Index only buffers in this unit that actually spell the requested name. The local
    // collector considers physical tokens, so expansion-only names need no extra scan here.
    std::vector<lsp::Location> matches;
    auto collect = [&](const ShallowAnalysis& source) {
        const auto first = matches.size();
        source.addLocalReferences(matches, declaration, name, ctx);
        if (!forRename || !index || first == matches.size())
            return true;

        // Editing a header shared by distinct units can affect a different same-name
        // declaration. An exact reference in this unit is insufficient to edit that file.
        const auto occurrences = index->byPath.find(sm.getFullPath(source.getBuffer()));
        return occurrences == index->byPath.end() || occurrences->second.size() == 1;
    };
    for (auto buffer : tree->getSourceBufferIds()) {
        ctx.checkpoint("during compilation-unit reference collection");
        if (sm.getSourceText(buffer).find(name) == std::string_view::npos)
            continue;
        if (analysis.getSyntaxTree() == tree && analysis.getBuffer() == buffer) {
            if (!collect(analysis))
                return false;
            continue;
        }
        if (auto document = docs.find(URI::fromFile(sm.getFullPath(buffer)));
            document != docs.end() && document->second->getCachedAnalysisTree() == tree) {
            auto other = document->second->getAnalysis(ctx);
            if (other->getSyntaxTree() == tree && other->getBuffer() == buffer) {
                if (!collect(*other))
                    return false;
                continue;
            }
        }
        if (!owner) {
            auto root = URI::fromFile(sm.getFullPath(tree->getSourceBufferIds().front()));
            if (auto document = tryGetDocument(root)) {
                auto rootAnalysis = document->getAnalysis(ctx);
                if (rootAnalysis->getSyntaxTree() == tree)
                    owner = rootAnalysis->getShallowCompilation();
            }
            if (!owner) {
                owner = std::make_shared<ShallowCompilation>(sm, tree, tree->options(),
                    getDependentTrees(tree, &root, ctx), comp.get(), ctx);
            }
        }
        ShallowAnalysis other(buffer, owner, ctx);
        if (!collect(other))
            return false;
    }
    if (!hasValidBuffers(sm, tree))
        return false;
    const auto key = [](const lsp::Location& match) {
        return std::pair{match.uri.getPath(), match.range};
    };
    std::ranges::sort(matches, {}, key);
    auto duplicates = std::ranges::unique(matches, {}, key);
    references.insert(references.end(), std::make_move_iterator(matches.begin()),
                      std::make_move_iterator(duplicates.begin()));
    return true;
}

std::optional<ServerDriver::PackageIncludeContext> ServerDriver::getExplicitIncludeContext(
    const URI& uri, bool& handled, const lsp::RequestContext& ctx) {
    handled = false;
    if (comp) {
        refreshConfiguredUnits(ctx);
        m_packageOnlyContexts.erase(uri);
        // A configured package inclusion is authoritative. Cached standalone documents can
        // otherwise select a different, nearer package with the same name after an edit.
        if (m_designUsesConfiguredUnits) {
            auto document = docs.find(uri);
            if (document == docs.end())
                return {};
            auto target = sm.getFullPath(document->second->getBuffer());
            std::optional<PackageIncludeContext> firstInclude;
            const auto index = getConfiguredSourceIndex(ctx);
            auto candidates = index->byPath.find(target);
            if (candidates == index->byPath.end())
                return {};
            for (const auto& candidate : candidates->second) {
                ctx.checkpoint("during configured source owner candidate");
                const auto& tree = index->trees[candidate.unit];
                BufferID included;
                auto matches = packageIncludes(sm, *tree, candidate.includes, &included, true,
                                              &index->packageMetadata[tree.get()], &ctx);
                if (!matches.empty()) {
                    // Full-design source views use the first package occurrence.
                    handled = true;
                    m_packageOnlyContexts.insert(uri);
                    updatePackageContextKind(uri, tree);
                    return PackageIncludeContext{tree, matches.front()};
                }
                if (!firstInclude && !candidate.includes.empty()) {
                    firstInclude = PackageIncludeContext{
                        tree, included.valid() ? included : candidate.includes.front(), true};
                }
            }
            // Reuse the ordinary document input and its indexes. Only query
            // binding changes here; switching to the entire configured CST
            // would index unrelated RTL and duplicate work before diagnostics.
            if (!firstInclude && isCooperativeAnalysisEnabled() &&
                !m_includeSelections.contains(target) && candidates->second.size() == 1) {
                const auto& candidate = candidates->second.front();
                if (candidate.includes.empty() && candidate.sources.size() == 1) {
                    const auto& tree = index->trees[candidate.unit];
                    const auto buffer = candidate.sources.front();
                    auto& classifications = index->designRequirements[tree.get()];
                    auto cached = classifications.find(buffer);
                    if (cached == classifications.end()) {
                        const bool needsDesign = !isDirectPackageQuery(sm, *tree, buffer, ctx);
                        cached = classifications.emplace(buffer, needsDesign).first;
                    }
                    if (!cached->second)
                        m_packageOnlyContexts.insert(uri);
                }
            }
            // An interface or module header also belongs to its configured compilation
            // unit. Use the actual occurrence so queries retain its preprocessing state.
            if (firstInclude && !m_includeSelections.contains(target)) {
                handled = true;
                return firstInclude;
            }
        }
        return {};
    }
    auto document = docs.find(uri);
    if (document == docs.end())
        return {};
    if (m_explicitResolutionRevision[uri] != m_snapshotRevision) {
        m_explicitContextErrors.erase(uri);
        m_packageOnlyContexts.erase(uri);
        m_explicitResolutionRevision[uri] = m_snapshotRevision;
    }
    auto targetPath = sm.getFullPath(document->second->getBuffer());
    auto hints = getSourceHints(document->second->getBuffer(), ctx);
    for (const auto& issue : hints.issues)
        addExplicitContextError(uri, issue.message, issue.range);
    if (hints.invalidOwner) {
        handled = true;
        return {};
    }
    refreshConfiguredUnits(ctx);
    if (m_nativeInputsFailed && (hasConfiguredCompilationInputs() || hints.owner)) {
        handled = true;
        addExplicitContextError(uri, "Configured compilation inputs could not be loaded");
        return {};
    }
    std::vector<std::filesystem::path> ownerChain;
    std::optional<SourceContextPathHint> hint = hints.owner;
    SourceContextHintRange firstRange{};
    if (hint)
        firstRange = hint->range;
    std::set<std::filesystem::path> seen{targetPath};
    std::shared_ptr<SlangDoc> hintedRoot;
    while (hint) {
        ctx.checkpoint("during explicit owner chain");
        handled = true;
        m_explicitContexts.insert(uri);
        auto base = sm.getFullPath(BufferID{hint->range.bufferId, ""}).parent_path();
        auto path = normalized(base / hint->path);
        if (ownerChain.size() == 8 || !seen.insert(path).second) {
            addExplicitContextError(uri, "Owner directive cycle or depth limit (8)", hint->range);
            return {};
        }
        ownerChain.push_back(path);
        try {
            hintedRoot = getDocument(URI::fromFile(path));
        }
        catch (const std::exception&) {
            addExplicitContextError(uri, "Owner source is unavailable: " + path.string(),
                                    hint->range);
            return {};
        }
        auto next = getSourceHints(hintedRoot->getBuffer(), ctx);
        for (const auto& issue : next.issues)
            addExplicitContextError(uri, issue.message, issue.range);
        if (next.invalidOwner)
            return {};
        hint = next.owner;
    }
    const auto index = m_currentConfiguredTrees.empty() ? nullptr : getConfiguredSourceIndex(ctx);
    if (!index && (!hintedRoot || hasConfiguredCompilationInputs())) {
        if (hasConfiguredCompilationInputs()) {
            handled = true;
            addExplicitContextError(uri, "Configured compilation contains no source context");
        }
        return {};
    }
    std::vector<PackageIncludeContext> matches;
    auto collectMatches = [&](const std::shared_ptr<syntax::SyntaxTree>& tree,
                              auto&& includes,
                              std::span<const BufferID> sources,
                              std::optional<PackageIncludeMetadata>* metadata) {
        for (auto buffer : packageIncludes(sm, *tree, includes, nullptr, false, metadata, &ctx)) {
            bool chainMatches = true;
            auto location = sm.getIncludedFrom(buffer);
            for (const auto& ownerPath : ownerChain) {
                while (location.valid() && sm.getFullPath(location.buffer()) != ownerPath)
                    location = sm.getIncludedFrom(location.buffer());
                if (!location.valid()) {
                    chainMatches = false;
                    break;
                }
                location = sm.getIncludedFrom(location.buffer());
            }
            if (chainMatches)
                matches.push_back({tree, buffer});
        }
        if (!ownerChain.empty())
            return;
        for (auto buffer : sources)
            if (sm.getFullPath(buffer) == targetPath &&
                std::none_of(matches.begin(), matches.end(), [&](const auto& match) {
                    return match.tree == tree && match.buffer == buffer;
                }))
                matches.push_back({tree, buffer});
    };
    if (index) {
        std::span<const ConfiguredSourceIndex::Occurrences> ownerUnits;
        if (!ownerChain.empty()) {
            if (auto owner = index->byPath.find(ownerChain.back()); owner != index->byPath.end())
                ownerUnits = owner->second;
        }
        if (auto candidates = index->byPath.find(targetPath); candidates != index->byPath.end()) {
            for (const auto& candidate : candidates->second) {
                ctx.checkpoint("during configured source owner candidate");
                if (!ownerChain.empty()) {
                    auto owner = std::ranges::lower_bound(
                        ownerUnits, candidate.unit, {}, &ConfiguredSourceIndex::Occurrences::unit);
                    if (owner == ownerUnits.end() || owner->unit != candidate.unit ||
                        owner->sources.empty())
                        continue;
                }
                const auto& tree = index->trees[candidate.unit];
                collectMatches(tree, candidate.includes, candidate.sources,
                               &index->packageMetadata[tree.get()]);
            }
        }
    }
    else {
        auto tree = hintedRoot->getSyntaxTree(ctx);
        ctx.checkpoint("during configured source owner candidate");
        if (ownerChain.empty() || containsPath(sm, *tree, ownerChain.back())) {
            auto includes = matchingIncludes(sm, *tree, targetPath);
            collectMatches(tree, includes, tree->getSourceBufferIds(), nullptr);
        }
    }
    if (matches.size() > 1) {
        handled = true;
        addExplicitContextError(uri, "Multiple configured source contexts include this file",
                                hints.owner ? std::optional{firstRange} : std::nullopt);
        return {};
    }
    if (matches.empty()) {
        if (hints.owner) {
            addExplicitContextError(
                uri, "Owner directive does not identify a configured, actual package inclusion",
                firstRange);
            handled = true;
        }
        else if (hasConfiguredCompilationInputs() && !m_uvmLibraryOnly) {
            handled = true;
            addExplicitContextError(
                uri, "Document has no source context in the configured compilation inputs");
        }
        return {};
    }
    handled = true;
    m_explicitContexts.insert(uri);
    auto selected = matches.front();
    if (!hasDirectDesignDeclaration(sm, *selected.tree, targetPath))
        m_packageOnlyContexts.insert(uri);
    return selected;
}

struct ServerDriver::ConfiguredPackageIndex {
    struct Declaration {
        SourceLocation location;
        size_t unit;
    };
    struct Providers {
        size_t count = 0;
        size_t lastUnit = 0;
    };
    struct PackageSources {
        SmallVector<Declaration, 2> declarations;
        std::optional<flat_hash_map<std::filesystem::path, Providers>> paths;
    };
    struct ContextUnit {
        const SourceContextImportHints* hints;
        std::vector<std::string_view> duplicateReferences;
    };
    flat_hash_map<std::string_view, PackageSources> packages;
    // Declaration names borrow from these exact ordered trees.
    std::vector<std::shared_ptr<syntax::SyntaxTree>> trees;
    // Bound hints live in the driver's weak-keyed cache. The trees above
    // keep the corresponding entries alive until this index is released.
    std::vector<ContextUnit> contextUnits;
};

std::vector<std::shared_ptr<syntax::SyntaxTree>> ServerDriver::getExplicitDependencies(
    const std::shared_ptr<syntax::SyntaxTree>&, const URI& target, bool& handled,
    const lsp::RequestContext& ctx) {
    handled = !comp && hasConfiguredCompilationInputs();
    if (!handled)
        return {};
    refreshConfiguredUnits(ctx);
    if (!m_configuredPackageIndex) {
        auto index = std::make_shared<ConfiguredPackageIndex>();
        index->trees = m_currentConfiguredTrees;
        bool hasDuplicate = false;
        for (size_t unit = 0; unit < index->trees.size(); ++unit) {
            ctx.checkpoint("during configured package declaration indexing");
            for (const auto& [node, _] : index->trees[unit]->getMetadata().nodeMeta) {
                if (node->kind != syntax::SyntaxKind::PackageDeclaration)
                    continue;
                auto& declarations =
                    index->packages[node->header->name.valueText()].declarations;
                hasDuplicate |= !declarations.empty();
                declarations.push_back({node->header->name.location(), unit});
            }
        }
        flat_hash_set<std::string_view> seen;
        for (const auto& tree : index->trees) {
            ctx.checkpoint("during configured source hint indexing");
            std::vector<std::string_view> duplicates;
            if (hasDuplicate) {
                tree->getMetadata().visitReferencedSymbols([&](auto name) {
                    auto package = index->packages.find(name);
                    if (package != index->packages.end() && package->second.declarations.size() > 1 &&
                        seen.insert(name).second)
                        duplicates.push_back(name);
                });
            }
            const auto& hints = getImportHints(tree, ctx);
            if (!duplicates.empty() || !hints.imports.empty() || !hints.issues.empty())
                index->contextUnits.push_back({&hints, std::move(duplicates)});
        }
        if (index->trees == m_currentConfiguredTrees)
            m_configuredPackageIndex = std::move(index);
        else
            throw lsp::RequestFailed("Configured syntax changed during dependency discovery");
    }
    const auto index = m_configuredPackageIndex;
    flat_hash_map<std::string_view, std::filesystem::path> packageHints;
    flat_hash_map<std::filesystem::path, std::filesystem::path> resolvedPaths;
    auto countProviders = [&](std::string_view name, const std::filesystem::path& path) -> size_t {
        auto found = index->packages.find(name);
        if (found == index->packages.end())
            return 0;
        auto& package = found->second;
        if (!package.paths) {
            ctx.checkpoint("before indexing configured package source paths");
            flat_hash_map<std::filesystem::path, ConfiguredPackageIndex::Providers> paths;
            for (const auto& declaration : package.declarations) {
                ctx.throwIfCancelled("during configured package source ancestry");
                for (auto location = sm.getFullyExpandedLoc(declaration.location); location.valid();
                     location = sm.getIncludedFrom(location.buffer())) {
                    auto& providers = paths[sm.getFullPath(location.buffer())];
                    // A unit counts once even if several declarations or
                    // include ancestors in it produce the same provider path.
                    if (!providers.count || providers.lastUnit != declaration.unit) {
                        ++providers.count;
                        providers.lastUnit = declaration.unit;
                    }
                }
            }
            package.paths.emplace(std::move(paths));
        }
        auto providers = package.paths->find(path);
        return providers == package.paths->end() ? 0 : providers->second.count;
    };
    for (const auto& unit : index->contextUnits) {
        ctx.checkpoint("during configured dependency traversal");
        for (auto name : unit.duplicateReferences)
            addExplicitContextError(target,
                                    "Configured compilation declares multiple packages named " +
                                        std::string(name));
        const auto& imports = *unit.hints;
        for (const auto& issue : imports.issues)
            addExplicitContextError(target, issue.message, issue.range);
        for (const auto& item : imports.imports) {
            auto requested = sm.getFullPath(BufferID{item.range.bufferId, ""}).parent_path() /
                             item.path;
            auto [resolved, newPath] = resolvedPaths.try_emplace(std::move(requested));
            if (newPath) {
                ctx.checkpoint("before configured package source path resolution");
                resolved->second = normalized(resolved->first);
            }
            const auto& path = resolved->second;
            auto [entry, inserted] = packageHints.emplace(item.packageName, path);
            if (!inserted && entry->second != path)
                addExplicitContextError(
                    target, "Conflicting package source directives for " + item.packageName,
                    item.range);
            if (countProviders(item.packageName, path) != 1)
                addExplicitContextError(target,
                                        "Package source directive is outside or ambiguous in the "
                                        "configured compilation: " +
                                            item.packageName + " at " + path.string(),
                                        item.range);
        }
    }
    if (m_configuredPackageIndex != index)
        throw lsp::RequestFailed("Configured syntax changed during dependency discovery");
    return index->trees;
}

std::shared_ptr<syntax::SyntaxTree> ServerDriver::getHintedPackageTree(
    const std::shared_ptr<syntax::SyntaxTree>& tree, const SourceContextImportHints& imports,
    std::string_view name, const URI& target, bool& handled, const lsp::RequestContext& ctx) {
    handled = false;
    std::optional<std::filesystem::path> selected;
    std::optional<SourceContextHintRange> range;
    for (const auto& item : imports.imports) {
        if (item.packageName != name)
            continue;
        handled = true;
        m_explicitContexts.insert(target);
        if (m_nativeInputsFailed) {
            addExplicitContextError(target, "Configured options could not be loaded", item.range);
            return {};
        }
        m_packageOnlyContexts.insert(target);
        auto path = normalized(sm.getFullPath(BufferID{item.range.bufferId, ""}).parent_path() /
                               item.path);
        if (selected && *selected != path) {
            addExplicitContextError(
                target, "Conflicting package source directives for " + std::string(name),
                item.range);
            return {};
        }
        selected = std::move(path);
        range = item.range;
    }
    if (!selected)
        return {};
    if (declaresPackageFrom(sm, *tree, name, *selected))
        return tree;
    try {
        ctx.checkpoint("before hinted package syntax");
        auto result = getDocument(URI::fromFile(*selected))->getSyntaxTree(ctx);
        if (declaresPackageFrom(sm, *result, name, *selected))
            return result;
    }
    catch (const lsp::RequestCancelled&) {
        throw;
    }
    catch (const std::exception&) {
    }
    addExplicitContextError(
        target, "Package source does not declare " + std::string(name) + ": " + selected->string(),
        range);
    return {};
}
} // namespace server
