#include "ServerDriver.h"
#include "diagnostics/DiagnosticProcess.h"
#include "diagnostics/DiagnosticSnapshotCodec.h"
#include "document/SlangDoc.h"
#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include <algorithm>
#include <rfl/json.hpp>
#include <unordered_map>
#include <unordered_set>

#include "slang/syntax/AllSyntax.h"
#include "slang/util/OS.h"

namespace server {
namespace {
bool suffixUndefinesFixedMacro(const syntax::SyntaxTree& tree,
                             std::span<const DiagnosticRootInput> roots,
                             std::span<const BufferID> buffers, size_t fixedRoots) {
    const auto& sm = tree.sourceManager();
    const auto sourceRoot = [&](SourceLocation location) {
        if (!location.valid() || location == SourceLocation::NoLocation)
            return BufferID{};
        location = sm.getFullyExpandedLoc(location);
        while (auto includedFrom = sm.getIncludedFrom(location.buffer()))
            location = sm.getFullyExpandedLoc(includedFrom);
        return location.buffer();
    };
    flat_hash_map<BufferID, bool> fixedByRoot;
    for (const auto& ref : tree.getMacroRefs()) {
        if (!ref.syntax || ref.syntax->kind != syntax::SyntaxKind::UndefDirective ||
            !ref.definition)
            continue;
        // An active undef points to the definition it removed. Use buffer
        // occurrences, since one physical include can belong to several roots.
        if (fixedByRoot.empty()) {
            fixedByRoot.reserve(roots.size());
            for (size_t i = 0; i < roots.size(); ++i)
                fixedByRoot.emplace(buffers[roots[i].file], i < fixedRoots);
        }
        const auto definition = fixedByRoot.find(sourceRoot(ref.definition->name.location()));
        if (definition == fixedByRoot.end() || !definition->second)
            continue;
        const auto use = fixedByRoot.find(sourceRoot(ref.syntax->getFirstToken().location()));
        if (use != fixedByRoot.end() && !use->second)
            return true;
    }
    return false;
}
} // namespace

std::optional<ServerDriver::DiagnosticSnapshot> ServerDriver::captureDiagnosticSnapshot(
    const lsp::RequestContext& ctx, SequentialDiagnosticInputs* sequential,
    bool pinSourceBytes) {
    // Trusted semantics are owned by the parent process. Keep diagnostics on
    // that same owner instead of re-elaborating UVM in a one-shot child or
    // transferring live compiler pointers through the value-only protocol.
    if (m_trustedScopes || m_trustedUvm || driver.precompiledUvm)
        return std::nullopt;
    if (comp || m_pendingIncludedDiagnostics.empty())
        return std::nullopt;
    auto cwdPhase = sm.beginFastCwdPhase();
    const SlangDoc* firstSequentialDocument = nullptr;
    std::optional<URI> firstSequentialUri;
    uint64_t firstGeneration = 0;
    // Discover edited owners before resolving any target, independent of URI
    // sort order. This includes open owners that newly adopt an earlier-sorted
    // header, and closed owners retained for pending include discovery.
    for (const auto& [uri, generation] : m_pendingIncludedDiagnostics) {
        ctx.throwIfCancelled("before discovering snapshot owners");
        auto found = docs.find(uri);
        if (found != docs.end()) {
            if (sequential && m_openDocs.contains(uri) &&
                (!firstSequentialDocument || generation > firstGeneration)) {
                firstSequentialDocument = found->second.get();
                firstSequentialUri = uri;
                firstGeneration = generation;
            }
            bool explicitContext = false;
            getExplicitIncludeContext(uri, explicitContext, ctx);
            if (!explicitContext)
                found->second->getSyntaxTree(ctx);
        }
    }
    const auto indexAtStart = m_indexer.getRevision();
    DiagnosticSnapshot snapshot;
    snapshot.owner = m_snapshotOwner;
    snapshot.revision = m_snapshotRevision;
    snapshot.diagnosticGeneration = m_diagnosticGeneration;
    snapshot.metadata.parentPid = slang::OS::getpid();
    snapshot.metadata.utf8Positions = client.capabilities.utf8Positions;
    std::vector<std::shared_ptr<syntax::SyntaxTree>> trees;
    struct TargetOccurrence {
        BufferID buffer;
        size_t target;
    };
    struct CapturedTree {
        std::optional<uint32_t> index;
        bool checkedForDirectDesign = false;
        SmallVector<TargetOccurrence, 2> targets;
    };
    std::unordered_map<const syntax::SyntaxTree*, CapturedTree> capturedTrees;
    std::optional<uint64_t> indexedInstallRevision;
    std::unordered_multimap<const syntax::SyntaxTree*, const SlangDoc*> inheritedTrees;
    auto addTree = [&](const std::shared_ptr<syntax::SyntaxTree>& tree,
                       bool checkForDirectDesign = false) -> uint32_t {
        auto& capture = capturedTrees[tree.get()];
        // Package-only targets can share a tree containing other declarations.
        if (checkForDirectDesign && !capture.checkedForDirectDesign) {
            const auto isDirectDesign = [](const auto& entry) {
                const auto kind = entry.first->kind;
                return kind == syntax::SyntaxKind::ModuleDeclaration ||
                       kind == syntax::SyntaxKind::InterfaceDeclaration ||
                       kind == syntax::SyntaxKind::ProgramDeclaration;
            };
            if (std::ranges::any_of(tree->getMetadata().nodeMeta, isDirectDesign))
                throw std::runtime_error("isolated diagnostics do not support direct design targets");
            capture.checkedForDirectDesign = true;
        }
        // Resolving a later target can replay the native SourceLoader. The
        // next tree must use the newly installed units for its admission test.
        if (indexedInstallRevision != m_configuredUnitInstallRevision) {
            ctx.checkpoint("before indexing inherited diagnostic trees");
            inheritedTrees.clear();
            for (const auto& unit : m_configuredUnits) {
                if (unit->requiresNativeReplay())
                    if (auto cached = unit->getCachedSyntaxTree())
                        inheritedTrees.emplace(cached.get(), unit.get());
            }
            indexedInstallRevision = m_configuredUnitInstallRevision;
        }
        const auto [first, last] = inheritedTrees.equal_range(tree.get());
        for (auto it = first; it != last; ++it)
            if (it->second->getCachedSyntaxTree() == tree)
                throw std::runtime_error(
                    "isolated diagnostics do not yet encode native inherited macro units");
        if (capture.index)
            return *capture.index;
        if (&tree->sourceManager() != &sm || tree->isLibraryUnit || tree->getSourceLibrary())
            throw std::runtime_error("isolated diagnostics require ordinary local syntax trees");
        const auto index = uint32_t(trees.size());
        trees.push_back(tree);
        capture.index = index;
        return index;
    };

    // Capture the complete open exploration set. A newly parsed owner can adopt
    // a header during this pass; each target independently resolves its current
    // owner/dependency graph. No workspace rescan occurs in the child.
    std::vector<URI> open(m_openDocs.begin(), m_openDocs.end());
    const auto byPath = [](const URI& a, const URI& b) { return a.getPath() < b.getPath(); };
    std::sort(open.begin(), open.end(), byPath);
    // Resolve the first native job before a less recent target can reject
    // isolation. The helper still renders targets in URI order.
    bool reordered = false;
    if (firstSequentialUri) {
        auto first = std::ranges::find(open, *firstSequentialUri);
        if (first != open.end() && first != open.begin()) {
            std::rotate(open.begin(), first, std::next(first));
            reordered = true;
        }
    }
    std::unordered_set<std::string> targetPaths;
    for (const auto& uri : open) {
        ctx.throwIfCancelled("before capturing diagnostic target");
        auto found = docs.find(uri);
        if (found == docs.end())
            continue;
        auto resolved = found->second->getAnalysisInputs(ctx);
        const auto* inputs = &resolved;
        if (sequential && found->second.get() == firstSequentialDocument) {
            *sequential = {std::make_shared<DocumentAnalysisInputs>(std::move(resolved)),
                           firstSequentialDocument, m_snapshotRevision, m_ownerEpoch,
                           sm.getSourceLocationEntryCount()};
            inputs = sequential->graph.get();
        }
        const auto& graph = *inputs;
        if (!targetPaths.insert(sm.getFullPath(graph.buffer).string()).second)
            throw std::runtime_error("multiple editor URIs name the same snapshot source");
        if (isPackageContextDeferred(uri))
            throw std::runtime_error("isolated diagnostics require a resolved package context");
        // The first prototype isolates package/class exploration. Full design and
        // direct module/interface/program targets retain the sequential path.
        const bool packageOnly = isPackageOnlyContext(uri);
        DiagnosticTargetInput target{uri, found->second->getVersion(),
                                     addTree(graph.tree, !packageOnly), 0, {}};
        target.packageOnly = packageOnly;
        capturedTrees.at(graph.tree.get()).targets.push_back(
            {graph.buffer, snapshot.metadata.targets.size()});
        for (const auto& tree : graph.trees)
            target.trees.push_back(addTree(tree));
        snapshot.metadata.targets.push_back(std::move(target));
    }
    if (snapshot.metadata.targets.empty()) {
        cwdPhase.finish();
        return std::nullopt;
    }
    if (m_explorePreincludeTree)
        snapshot.metadata.preincludeTree = addTree(m_explorePreincludeTree);
    snapshot.metadata.preincludeUris.assign(m_explorePreincludeUris.begin(),
                                            m_explorePreincludeUris.end());
    snapshot.metadata.clearUris.assign(m_publishedPreincludeUris.begin(),
                                       m_publishedPreincludeUris.end());
    for (const auto& uri : m_explorePreincludeUris)
        snapshot.metadata.clearUris.push_back(uri);

    // Native-only graphs can stop above, before copying diagnostic mappings
    // and parse / binding options for transport to the helper.
    ctx.checkpoint("before copying isolated diagnostic options");
    auto input = std::make_shared<diagnostic_snapshot::Input>();
    input->options = diagnostic_snapshot::captureOptions(options);
    if (input->options.preprocessor)
        input->options.preprocessor->captureUvmPrefix &= isUvmPrefixCacheEnabled();
    input->settings = diagEngine.captureSettings();

    // Metadata indices temporarily address the capture buffer vector. Convert
    // them to frozen file identities only after the single consistent capture.
    for (const auto& tree : trees) {
        ctx.throwIfCancelled("before capturing diagnostic tree");
        DiagnosticTreeInput spec;
        const auto& targets = capturedTrees.at(tree.get()).targets;
        std::optional<TargetOccurrence> single;
        flat_hash_map<BufferID, size_t> remaining;
        if (targets.size() == 1)
            single = targets.front();
        else
            for (auto occurrence : targets)
                remaining.emplace(occurrence.buffer, occurrence.target);
        for (auto id : tree->getSourceBufferIds()) {
            const auto ordinal = uint32_t(spec.sources.size());
            if (single && single->buffer == id) {
                snapshot.metadata.targets[single->target].bufferOrdinal = ordinal;
                single.reset();
            }
            if (!remaining.empty()) {
                auto found = remaining.find(id);
                if (found != remaining.end()) {
                    snapshot.metadata.targets[found->second].bufferOrdinal = ordinal;
                    remaining.erase(found);
                }
            }
            auto index = uint32_t(snapshot.buffers.size());
            snapshot.buffers.push_back(id);
            spec.sources.push_back(index);
            if (!sm.getIncludedFrom(id).valid())
                spec.roots.push_back({index, sm.getSortKey(id)});
        }
        if (single || !remaining.empty())
            throw std::runtime_error("target buffer absent from snapshot tree");
        std::reverse(spec.roots.begin(), spec.roots.end());
        if (isFrozenSourcesEnabled() && m_frozenWitnessUsable && m_frozenSources) {
            const auto config = m_config.frozenSources.value().value_or(
                Config::FrozenSourcesConfig{});
            std::vector<std::filesystem::path> paths;
            for (const auto& root : spec.roots)
                paths.push_back(sm.getFullPath(snapshot.buffers.at(root.file)));
            auto plan = std::ranges::find_if(m_frozenPlans.units, [&](const auto& candidate) {
                return candidate.roots == paths;
            });
            const auto budget = config.syntaxBudgetBytes();
            if (budget && plan != m_frozenPlans.units.end() && plan->frozenRootCount) {
                // Gate the macro walk on the affected editor inputs. The text
                // match only decides whether to look for an active directive.
                const bool suffixMacroDecline = plan->frozenRootCount < spec.roots.size() &&
                    std::ranges::any_of(targets, [&](const auto& target) {
                        return sm.getSourceText(target.buffer).find("`undef") !=
                               std::string_view::npos;
                    }) && suffixUndefinesFixedMacro(
                        *tree, spec.roots, snapshot.buffers, plan->frozenRootCount);
                const bool nativeOnly = suffixMacroDecline || m_frozenDeclinedUnits.contains(paths);
                spec.frozenPrefix =
                    DiagnosticFrozenPrefix{uint32_t(plan->frozenRootCount), plan->packages,
                                           config.maxMiB.value() ? std::optional<uint64_t>{budget}
                                                                 : std::nullopt,
                                           nativeOnly, plan->modules, suffixMacroDecline};
            }
        }
        for (auto id : tree->getPredefineBufferIds()) {
            spec.predefines.push_back(uint32_t(snapshot.buffers.size()));
            snapshot.buffers.push_back(id);
        }
        input->treeOptions.push_back(diagnostic_snapshot::captureOptions(tree->options()));
        if (input->treeOptions.back().preprocessor)
            input->treeOptions.back().preprocessor->captureUvmPrefix &= isUvmPrefixCacheEnabled();
        snapshot.metadata.trees.push_back(std::move(spec));
    }
    if (reordered)
        std::ranges::sort(snapshot.metadata.targets, byPath, &DiagnosticTargetInput::uri);
    snapshot.schedulingSourceEntries = sm.getSourceLocationEntryCount();
    if (pinSourceBytes) {
        auto pinned = sm.capturePinnedSnapshot(snapshot.buffers);
        input->sources = std::move(pinned.metadata);
        input->pinnedSourceBytes = std::move(pinned.bytes);
    }
    else {
        input->sources = sm.captureSnapshot(snapshot.buffers);
    }
    for (auto& tree : snapshot.metadata.trees) {
        for (auto& root : tree.roots)
            root.file = input->sources.graphFileIds.at(root.file);
        for (auto& file : tree.sources)
            file = input->sources.graphFileIds.at(file);
        for (auto& file : tree.predefines)
            file = input->sources.graphFileIds.at(file);
    }
    snapshot.indexRevision = m_indexer.getRevision();
    if (snapshot.indexRevision != indexAtStart)
        throw std::runtime_error("dependency index changed during snapshot capture");
    snapshot.input = std::move(input);
    ctx.checkpoint("after capturing diagnostic snapshot");
    cwdPhase.finish();
    return snapshot;
}

bool ServerDriver::hasCurrentDiagnosticSnapshotGeneration(const DiagnosticSnapshot& snapshot) const {
    return !comp && snapshot.owner == m_snapshotOwner && snapshot.revision == m_snapshotRevision &&
           snapshot.indexRevision == m_indexer.getRevision() &&
           snapshot.diagnosticGeneration == m_diagnosticGeneration &&
           snapshot.metadata.targets.size() == m_openDocs.size();
}

bool ServerDriver::isDiagnosticSnapshotCurrent(const DiagnosticSnapshot& snapshot) const {
    if (!hasCurrentDiagnosticSnapshotGeneration(snapshot))
        return false;
    // Captured graphs require a concrete source for every entry, unlike syntax
    // freshness checks that can ignore missing include placeholders.
    if (!std::ranges::all_of(snapshot.buffers, &BufferID::valid) ||
        !sm.areLatestSourceBuffers(snapshot.buffers))
        return false;
    for (const auto& target : snapshot.metadata.targets) {
        auto found = docs.find(target.uri);
        if (!m_openDocs.contains(target.uri) || found == docs.end() ||
            found->second->getVersion() != target.version)
            return false;
    }
    return true;
}

bool ServerDriver::shouldCancelDiagnosticSnapshot(DiagnosticSnapshot& snapshot) const {
    if (!hasCurrentDiagnosticSnapshotGeneration(snapshot))
        return true;
    // Source replacements append a new entry. Retain the scheduling proof
    // across read-only requests, and refresh it after changes to the table.
    const auto entries = sm.getSourceLocationEntryCount();
    if (snapshot.schedulingSourceEntries == entries)
        return false;
    if (!isDiagnosticSnapshotCurrent(snapshot))
        return true;
    snapshot.schedulingSourceEntries = entries;
    return false;
}

ServerDriver::DiagnosticSnapshotOutcome ServerDriver::finishDiagnosticSnapshot(
    const DiagnosticSnapshot& snapshot, isolated_diagnostics::Result& result,
    const lsp::RequestContext& ctx) {
    using Outcome = DiagnosticSnapshotOutcome;
    if (!isDiagnosticSnapshotCurrent(snapshot))
        return Outcome::Obsolete;
    if (!result.error.empty())
        return Outcome::Failed;
    // Decoding runs inside the state thread, without document or source
    // mutations. The separate dependency index can still advance meanwhile.
    auto decoded = rfl::json::read<DiagnosticJobOutput, rfl::UnderlyingEnums>(result.output);
    if (!hasCurrentDiagnosticSnapshotGeneration(snapshot))
        return Outcome::Obsolete;
    if (!decoded) {
        result.error = decoded.error().what();
        return Outcome::Failed;
    }
    try {
        publishDiagnosticSnapshot(snapshot, std::move(decoded).value(), ctx);
        return Outcome::Published;
    }
    catch (const slang::SourceManager::FastCwdContextError&) {
        throw;
    }
    catch (const std::exception& error) {
        result.error = error.what();
        return Outcome::Failed;
    }
}

void ServerDriver::commitDiagnosticSnapshot(const DiagnosticSnapshot& snapshot,
                                            DiagnosticJobOutput output,
                                            const lsp::RequestContext& ctx) {
    if (!isDiagnosticSnapshotCurrent(snapshot))
        throw std::runtime_error("obsolete diagnostic snapshot cannot commit");
    publishDiagnosticSnapshot(snapshot, std::move(output), ctx);
}

void ServerDriver::publishDiagnosticSnapshot(const DiagnosticSnapshot& snapshot,
                                             DiagnosticJobOutput output,
                                             const lsp::RequestContext& ctx) {
    // This is a short state-thread transaction. Once a result is taken from
    // the helper it must either commit atomically or be rejected; an incoming
    // notification cannot interrupt it halfway through publication.

    if (output.schema != 1)
        throw std::runtime_error("invalid rendered diagnostic schema");
    // Validate complete target coverage before replacing even one document.
    std::unordered_map<URI, std::optional<int>> versions;
    versions.reserve(output.documents.size());
    for (const auto& document : output.documents) {
        if (!versions.try_emplace(document.uri, document.version).second)
            throw std::runtime_error("duplicate rendered diagnostic document");
    }
    for (const auto& target : snapshot.metadata.targets) {
        auto found = versions.find(target.uri);
        if (found == versions.end() || found->second != target.version)
            throw std::runtime_error("incomplete rendered diagnostic coverage");
    }
    auto cwdPhase = sm.beginFastCwdPhase();
    auto update = diagClient->beginUpdate();
    for (auto& document : output.documents) {
        diagClient->replaceRendered(document.uri, std::move(document.diagnostics));
        diagClient->setVersion(document.uri, document.version);
    }
    cwdPhase.finish();
    update.commit();
    m_certifiedLocalPublication.reset();
    m_publishedPreincludeRevision = m_explorePreincludeRevision;
    m_publishedPreincludeUris = m_explorePreincludeUris;
    std::optional<URI> priority;
    uint64_t newest = 0;
    for (const auto& [uri, generation] : m_pendingIncludedDiagnostics) {
        if (m_openDocs.contains(uri) && (!priority || generation > newest)) {
            priority = uri;
            newest = generation;
        }
    }
    m_pendingIncludedDiagnostics.clear();
    if (priority)
        diagClient->pushDiags(*priority);
    else
        diagClient->pushDiags();
    if (client.capabilities.inactiveRegionsSupported) {
        for (auto& inactive : output.inactiveRegions)
            if (!m_fixedScopeEditorTexts.contains(inactive.uri))
                client.onTextDocumentInactiveRegions({inactive.uri, std::move(inactive.regions)});
    }
    ctx.info("Committed isolated diagnostic snapshot generation {}", snapshot.diagnosticGeneration);
}
} // namespace server
