// SPDX-License-Identifier: MIT
#include "ServerDriver.h"
#include "ast/ServerCompilation.h"
#include "document/SlangDoc.h"
#include <algorithm>
#include <rfl/to_generic.hpp>

#include "slang/util/OS.h"

namespace server {
using namespace slang;
struct FrozenInstanceStatus {
    std::vector<FrozenInstanceCache::Selection> selections;
    FrozenInstanceCache::Statistics statistics;
    std::optional<size_t> budgetBytes;
};
struct FrozenSourceContextStatus {
    size_t sourceBytes;
    size_t locationTableBytes;
    size_t locationEntries;
};

void ServerDriver::configureFrozenSources(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees) {
    if (!isFrozenSourcesEnabled())
        return;
    m_frozenDeclinedUnits.clear();
    const auto config = m_config.frozenSources.value().value_or(Config::FrozenSourcesConfig{});
    if (!m_frozenSources) {
        const auto total = config.syntaxBudgetBytes();
        const auto instanceBudget =
            config.instances.value().empty() || !config.maxMiB.value() ? 0 : total / 4;
        m_frozenSources = std::make_unique<FrozenSourceRegistry>(total - instanceBudget);
    }
    else
        m_frozenSources->clear("native compilation inputs replaced");
    auto modules = config.modules.value();
    for (const auto& name : m_frozenInstanceModules)
        if (std::ranges::find(modules, name) == modules.end())
            modules.push_back(name);
    m_frozenPlans = m_frozenPlanner.plan(trees, config.packages.value(), modules);
    updateFrozenAllowedPaths(trees);
    m_frozenPlanTrees.assign(trees.begin(), trees.end());
    m_frozenSources->notePlanRebuild();
    m_frozenCommandInputs.clear();
    for (const auto& [path, _] : driver.getCommandFileMetadata()) {
        SmallVector<char> bytes;
        auto error = OS::readFile(path, bytes);
        m_frozenCommandInputs.push_back({path, std::string(bytes.begin(), bytes.end()), error});
    }
    if (!config.syntaxBudgetValid())
        m_frozenSources->decline("maxMiB must be between 0 and 512; cache disabled");
    if (m_captureFrozenNativeSeed) {
        for (const auto& tree : trees) {
            if (tree->isLibraryUnit || tree->getSourceLibrary())
                continue;
            std::vector<SourceBuffer> roots;
            std::vector<std::filesystem::path> paths;
            for (auto id : tree->getSourceBufferIds())
                if (!sm.getIncludedFrom(id).valid())
                    roots.push_back({sm.getSourceText(id), tree->getSourceLibrary(), id});
            std::reverse(roots.begin(), roots.end());
            for (const auto& root : roots)
                paths.push_back(sm.getFullPath(root.id));
            if (std::ranges::none_of(m_frozenPlans.units, [&](const auto& plan) {
                    return plan.roots == paths && plan.frozenRootCount &&
                           (plan.frozenRootCount < paths.size() || paths.size() == 1 ||
                            (paths.size() > 1 && !m_uvmEntryPath.empty() &&
                             paths.front() == m_uvmEntryPath));
                }))
                continue;
            try {
                if (auto seed = syntax::SyntaxTree::preparedUvmPrefix(tree)) {
                    FrozenSourcePlan plan{.packages = {"uvm_pkg"},
                                          .roots = paths,
                                          .frozenRootCount = 1};
                    m_frozenSources->offerNativePrefix(plan, roots, sm, tree->options(),
                                                       std::move(seed));
                }
            }
            catch (const std::exception&) {
                // An unavailable native view does not disable ordinary group preparation.
            }
        }
    }
}
void ServerDriver::configureFrozenInstances(const lsp::RequestContext& ctx) {
    if (!comp || !isFrozenSourcesEnabled() || !m_config.frozenSources.value())
        return;
    const auto config = *m_config.frozenSources.value();
    if (config.instances.value().empty())
        return;
    const auto total = config.syntaxBudgetBytes();
    comp->configureFrozenInstances(
        config.instances.value(), config.maxMiB.value() ? total / 4 : total,
        [this](const lsp::RequestContext& ctx) {
            if (!m_frozenWitnessUsable)
                return false;
            if (auto reason = frozenInputWitnessFailure(
                    [&] { ctx.throwIfCancelled("during instance input certification"); }))
                throw lsp::RequestFailed("Frozen instance inputs changed; retry: " + *reason);
            return true;
        },
        [this](const std::vector<std::string>& modules) {
            if (m_frozenInstanceModules == modules)
                return;
            m_frozenInstanceModules = modules;
            auto context = comp->createActiveDesignContext({});
            configureFrozenSources(context.getAnalysis().compilation.getSyntaxTrees());
        },
        [this](const lsp::RequestContext& ctx) {
            return m_frozenWitnessUsable &&
                   ctx.hasInputWitness(m_snapshotOwner, m_snapshotRevision);
        },
        ctx);
}
std::optional<std::string> ServerDriver::frozenInputWitnessFailure(
    function_ref<void()> checkCancelled, SourceManager::RecordedLookupProof* lookupProof) const {
    if (lookupProof)
        *lookupProof = {};
    if (!isFrozenSourcesEnabled())
        return std::nullopt;
    std::vector<std::filesystem::path> overlays;
    for (const auto& uri : m_openDocs) {
        auto found = docs.find(uri);
        if (found != docs.end())
            overlays.push_back(sm.getFullPath(found->second->getBuffer()));
    }
    SourceManager::RecordedLookupProof sourceProof;
    if (auto reason = driver.sourceLoader.sourceAndInputWitnessFailure(
            overlays, checkCancelled, lookupProof ? &sourceProof : nullptr))
        return reason;
    if (checkCancelled)
        checkCancelled();
    if (m_config.uvm.value() && !m_uvmEntryPath.empty()) {
        const auto& library = *m_config.uvm.value();
        const auto& directory = m_uvmDirectory;
        auto available = [&](const std::filesystem::path& path) {
            std::error_code error;
            return sm.isCached(path) || std::filesystem::is_regular_file(path, error);
        };
        std::filesystem::path entry;
        if (library.useBundled.value())
            entry = directory / "uvm_pkg.sv";
        else if (library.entryFile.value()) {
            entry = *library.entryFile.value();
            if (entry.is_relative())
                entry = directory / entry;
        }
        else {
            auto direct = directory / "uvm_pkg.sv", nested = directory / "src/uvm_pkg.sv";
            if (available(direct) && available(nested))
                return "UVM automatic entry selection became ambiguous";
            entry = available(direct) ? direct : available(nested) ? nested : directory / "uvm.sv";
        }
        std::error_code error;
        if (std::filesystem::weakly_canonical(entry, error) != m_uvmEntryPath || error)
            return "configured UVM entry resolution changed";
    }
    SmallVector<char> bytes;
    for (const auto& input : m_frozenCommandInputs) {
        if (checkCancelled)
            checkCancelled();
        bytes.clear();
        auto error = OS::readFile(input.path, bytes);
        if (error != input.error || std::string_view(bytes.data(), bytes.size()) != input.bytes)
            return "compilation command input changed: " + input.path.string();
    }
    if (lookupProof)
        *lookupProof = sourceProof;
    return std::nullopt;
}
std::shared_ptr<syntax::SyntaxTree> ServerDriver::resumeFrozenSources(
    std::span<const std::filesystem::path> paths, std::span<const SourceBuffer> buffers,
    const Bag& options, bool nativeReplay, const syntax::SyntaxTree* previousUnit,
    const lsp::RequestContext& ctx) {
    if (!m_frozenSources || !m_frozenWitnessUsable)
        return {};
    auto plan = std::find_if(m_frozenPlans.units.begin(), m_frozenPlans.units.end(),
                             [&](const auto& plan) {
                                 return std::ranges::equal(plan.roots, paths);
                             });
    if (plan == m_frozenPlans.units.end())
        return {};
    if (nativeReplay) {
        m_frozenSources->decline("inherited preprocessing requires native replay");
        return {};
    }
    const bool dependencyOnly = comp && plan->frozenRootCount == buffers.size() &&
                                buffers.size() > 1 && !m_uvmEntryPath.empty() &&
                                plan->roots.front() == m_uvmEntryPath;
    std::optional<FrozenSourcePlan> dependencyPlan;
    if (dependencyOnly) {
        // The selected root itself needs native parsing, but its explicitly
        // configured earlier UVM dependency can still retain a whole-root
        // checkpoint. Never extract or reorder the selected declaration.
        dependencyPlan.emplace(FrozenSourcePlan{.packages = {"uvm_pkg"}, .roots = plan->roots,
                                                .frozenRootCount = 1,
                                                .independent = plan->independent});
    }
    const auto& effectivePlan = dependencyPlan ? *dependencyPlan : *plan;
    if (comp && effectivePlan.frozenRootCount == buffers.size()) {
        // Every edit in this unit changes the selected group itself. Preparing a
        // replacement checkpoint has no suffix to amortize it over; the current
        // full-design document already retains its unchanged native tree.
        const std::string reason = "full-design group has no editable suffix; native parsing";
        m_frozenSources->decline(reason);
        m_frozenDeclinedUnits[plan->roots] = reason;
        return {};
    }
    try {
        auto witness = [&](const syntax::SyntaxTree&) {
            ctx.checkpoint("before frozen syntax input witness");
            if (auto reason = frozenInputWitnessFailure([&] {
                    ctx.throwIfCancelled("during frozen syntax input witness");
                })) {
                if (reason->starts_with("source context cannot"))
                    throw std::runtime_error(*reason);
                else
                    throw FrozenInputsChanged(*reason);
            }
            return true;
        };
        const auto* previousGraph = previousUnit ? previousUnit : m_pendingSyntaxPrefix.get();
        SmallVector<SourceBuffer> edited;
        if (previousGraph) {
            for (const auto& [uri, _] : m_pendingIncludedDiagnostics) {
                auto doc = docs.find(uri);
                if (doc == docs.end() || !m_openDocs.contains(uri))
                    continue;
                auto id = doc->second->getBuffer();
                edited.push_back({sm.getSourceText(id), sm.getLibraryFor(id), id});
            }
        }
        FrozenSourceRegistry::ResumeInputs inputs{
            previousGraph, edited, ctx.hasInputWitness(m_snapshotOwner, m_snapshotRevision)};
        if (inputs.hasRequestWitness && m_frozenLookupProofRequest == ctx.id())
            inputs.extendedLookupProof = m_frozenLookupProof;
        std::optional<std::vector<const syntax::DefineDirectiveSyntax*>> startupMacros;
        if (m_frozenBoundaryMacros && m_syntaxPrefix &&
            m_frozenBoundaryMacros->owner.lock() == m_syntaxPrefix &&
            m_frozenBoundaryMacros->frozenRoots == effectivePlan.frozenRootCount) {
            inputs.nativePrefix = m_syntaxPrefix;
            inputs.nativeRoots = m_syntaxPrefixRoots;
            inputs.frozenMacros = m_frozenBoundaryMacros->definitions;
        }
        else if (!m_trustedScopes && m_pendingSyntaxPrefix &&
                 driver.syntaxTrees.size() == 1 &&
                 driver.syntaxTrees.front() == m_pendingSyntaxPrefix &&
                 m_pendingSyntaxPrefix->hasSealedDeferredCheckpoints() &&
                 !m_config.frozenSources.value().value_or(Config::FrozenSourcesConfig{}).maxMiB.value()) {
            auto check = [&] { ctx.throwIfCancelled("during startup syntax boundary lookup"); };
            const auto cut = startupSyntaxBoundary(paths, *m_pendingSyntaxPrefix, check);
            if (cut > effectivePlan.frozenRootCount && cut < buffers.size()) {
                auto fixed = syntax::SyntaxTree::prepareDeferredSourcePrefix(
                    m_pendingSyntaxPrefix, effectivePlan.frozenRootCount);
                if (!fixed) {
                    const auto* archive = options.get<syntax::PrecompiledUvmSyntax>();
                    if (archive && archive->tree && effectivePlan.frozenRootCount == 1)
                        fixed = archive->tree;
                }
                auto longer = fixed ? syntax::SyntaxTree::prepareDeferredSourcePrefix(
                                          m_pendingSyntaxPrefix, cut)
                                    : nullptr;
                if (longer && longer->isPrefixResumeSafe().value_or(false)) {
                    startupMacros = m_pendingSyntaxPrefix->getDeferredPrefixMacros(
                        effectivePlan.frozenRootCount);
                    if (startupMacros) {
                        inputs.startupFrozenPrefix = std::move(fixed);
                        inputs.nativePrefix = std::move(longer);
                        inputs.nativeRoots = cut;
                        inputs.frozenMacros = *startupMacros;
                    }
                }
            }
        }
        std::shared_ptr<syntax::SyntaxTree> nativeFallback;
        const auto preflightDeclines = m_frozenSources->statistics().preflightDeclines;
        auto tree = m_frozenSources->resume(effectivePlan, buffers, sm, options, witness,
                                           &nativeFallback, &inputs);
        const bool literalRefusal = m_frozenSources->statistics().preflightDeclines != preflightDeclines;
        if (startupMacros && (tree || nativeFallback || literalRefusal)) {
            m_syntaxPrefix = std::move(inputs.nativePrefix);
            m_syntaxPrefixRoots = inputs.nativeRoots;
            m_syntaxPrefixBytes = m_syntaxPrefix->getRetainedSyntaxBytes();
            m_frozenBoundaryMacros.emplace(m_syntaxPrefix, effectivePlan.frozenRootCount,
                                           std::move(*startupMacros));
            discardPendingSyntaxPrefix();
        }
        if (tree) {
            if (dependencyOnly)
                m_frozenSources->noteDependencyResume();
            m_frozenDeclinedUnits.erase(plan->roots);
        }
        else
            m_frozenDeclinedUnits[plan->roots] = m_frozenSources->statistics().lastReason;
        if (!tree && !nativeFallback && literalRefusal) {
            // Literal preflight did no parsing. A native checkpoint can resume
            // the original preprocessing state without protecting frozen macros.
            auto definitions = m_pendingSyntaxPrefix
                ? m_pendingSyntaxPrefix->getDeferredPrefixMacros(effectivePlan.frozenRootCount)
                : std::nullopt;
            const auto previous = m_syntaxPrefix;
            auto native = resumeScopeLibrary(paths, buffers, options, nativeReplay, ctx,
                                             /* frozenFallback */ true);
            if (native && definitions && m_syntaxPrefix != previous &&
                m_syntaxPrefixRoots > effectivePlan.frozenRootCount) {
                m_frozenBoundaryMacros.emplace(m_syntaxPrefix, effectivePlan.frozenRootCount,
                                               std::move(*definitions));
            }
            return native;
        }
        return tree ? std::move(tree) : std::move(nativeFallback);
    }
    catch (const lsp::RequestCancelled&) {
        throw;
    }
    catch (const lsp::RequestFailed&) {
        throw;
    }
    catch (const FrozenInputsChanged& error) {
        throw lsp::RequestFailed("Frozen inputs changed during analysis; retry: " +
                                 std::string(error.what()));
    }
    catch (const std::exception& error) {
        m_frozenSources->decline(error.what());
        m_frozenDeclinedUnits[plan->roots] = error.what();
        return {};
    }
}
rfl::Generic ServerDriver::frozenSourcesStatus() const {
    struct Unit {
        std::vector<std::string> packages, modules;
        std::vector<std::string> orderedRoots, selectedRoots;
        std::optional<std::string> workerNativeReason;
    };
    struct Status {
        bool enabled;
        std::vector<FrozenSelectionStatus> selections;
        std::vector<Unit> units;
        FrozenSourceRegistry::Statistics statistics;
        std::optional<uint32_t> configuredMaxMiB;
        bool budgetValid;
        FrozenSourceContextStatus sourceContext;
        std::string mode;
        std::optional<FrozenInstanceStatus> instances;
    } result{.enabled = isFrozenSourcesEnabled(),
             .selections = m_frozenPlans.selections,
             .statistics = m_frozenSources ? m_frozenSources->statistics()
                                           : FrozenSourceRegistry::Statistics{},
             .configuredMaxMiB = m_config.frozenSources.value()
                                     ? m_config.frozenSources.value()->maxMiB.value()
                                     : std::nullopt,
             .budgetValid = !m_config.frozenSources.value() ||
                            m_config.frozenSources.value()->syntaxBudgetValid(),
             .sourceContext = {sm.getMemoryUsage(), sm.getSourceLocationTableBytes(),
                               sm.getSourceLocationEntryCount()},
             .mode = !isFrozenSourcesEnabled()     ? "disabled"
                     : !m_frozenWitnessUsable      ? "native: input witness unavailable"
                     : m_frozenPlans.units.empty() ? "native: no resolved source group"
                     : comp ? "complete-root design syntax; semantics rebound"
                            : "complete-root scope syntax"};
    for (const auto& plan : m_frozenPlans.units) {
        Unit unit{.packages = plan.packages, .modules = plan.modules};
        if (auto declined = m_frozenDeclinedUnits.find(plan.roots);
            declined != m_frozenDeclinedUnits.end())
            unit.workerNativeReason = declined->second;
        for (size_t i = 0; i < plan.roots.size(); ++i) {
            unit.orderedRoots.push_back(plan.roots[i].string());
            if (i < plan.frozenRootCount)
                unit.selectedRoots.push_back(plan.roots[i].string());
        }
        result.units.push_back(std::move(unit));
    }
    if (comp && comp->frozenInstances()) {
        const auto& cache = *comp->frozenInstances();
        result.instances =
            FrozenInstanceStatus{cache.selections(), cache.statistics(),
                                 result.configuredMaxMiB ? std::optional{cache.budgetBytes()}
                                                         : std::nullopt};
    }
    else if (m_config.frozenSources.value() &&
             !m_config.frozenSources.value()->instances.value().empty()) {
        result.instances.emplace();
        for (const auto& path : m_config.frozenSources.value()->instances.value())
            result.instances->selections.push_back(
                {.instance = path,
                 .reason = isFrozenSourcesEnabled() ? "instance selection requires a full design"
                                                    : "instance experiment is disabled"});
    }
    return rfl::to_generic(result);
}
void ServerDriver::refreshFrozenSources() {
    m_frozenDeclinedUnits.clear();
    m_frozenBoundaryMacros.reset();
    m_frozenPlanner.clear();
    m_frozenPlanTrees.clear();
    if (m_frozenSources)
        m_frozenSources->clear("manual refresh");
    completions.invalidateParsedLibraryCache();
    if (comp) {
        comp->clearFrozenInstances("manual refresh or input witness invalidation");
        comp->invalidate();
    }
    for (auto& [_, document] : docs)
        document->invalidateSyntax();
    for (auto& document : m_configuredUnits)
        document->invalidateSyntax();
    m_configuredUnitRevision = UINT64_MAX;
    invalidateAnalysesAndRefreshClient();
}
void ServerDriver::setFrozenWitnessFailure(const std::optional<std::string>& reason) {
    if (reason && m_frozenWitnessUsable) {
        refreshFrozenSources();
        if (m_frozenSources)
            m_frozenSources->decline(*reason);
    }
    m_frozenWitnessUsable = !reason;
}
void ServerDriver::updateFrozenSourcePlans(std::span<const std::filesystem::path> paths,
                                           const std::shared_ptr<syntax::SyntaxTree>& tree) {
    if (!m_frozenSources || m_batchFrozenPlanUpdates)
        return;
    std::vector<std::shared_ptr<syntax::SyntaxTree>> current;
    bool replaced = false;
    for (const auto& unit : m_configuredUnits) {
        if (std::ranges::equal(unit->getRootPaths(), paths)) {
            current.push_back(tree);
            replaced = true;
        }
        else if (auto cached = unit->getCachedSyntaxTree())
            current.push_back(std::move(cached));
    }
    if (replaced)
        replanFrozenSources(current);
}

void ServerDriver::replanFrozenSources(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees) {
    if (!m_frozenSources ||
        std::ranges::equal(trees, m_frozenPlanTrees, [](const auto& tree, const auto& previous) {
            return tree && tree == previous.lock();
        }))
        return;
    const auto config = m_config.frozenSources.value().value_or(Config::FrozenSourcesConfig{});
    auto modules = config.modules.value();
    for (const auto& name : m_frozenInstanceModules)
        if (std::ranges::find(modules, name) == modules.end())
            modules.push_back(name);
    auto plans = m_frozenPlanner.plan(trees, config.packages.value(), modules);
    const auto same = [](const FrozenSourcePlan& a, const FrozenSourcePlan& b) {
        return a.packages == b.packages && a.modules == b.modules && a.roots == b.roots &&
               a.frozenRootCount == b.frozenRootCount;
    };
    if (!std::ranges::equal(plans.units, m_frozenPlans.units, same))
        m_frozenSources->clear("scope selections changed");
    m_frozenPlans = std::move(plans);
    updateFrozenAllowedPaths(trees);
    m_frozenPlanTrees.assign(trees.begin(), trees.end());
    m_frozenSources->notePlanRebuild();
}

void ServerDriver::updateFrozenAllowedPaths(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees) {
    auto allowed = m_frozenPlanner.collectAllowedPaths(trees, m_frozenPlans.units);
    if (allowed != m_frozenAllowedPaths && m_frozenSources)
        m_frozenSources->clear("selected source dependency set changed");
    m_frozenAllowedPaths = std::move(allowed);
}

std::shared_ptr<syntax::SyntaxTree> ServerDriver::getFrozenIndependentTree(std::string_view path,
                                                                           const Bag& options) {
    if (!m_frozenSources || !m_frozenWitnessUsable || comp)
        return {};
    auto buffer = sm.readSource(std::filesystem::path(path));
    if (!buffer || !m_frozenAllowedPaths.contains(sm.getFullPath(buffer->id).string()))
        return {};
    // This is fromFile's independent CLI macro context, not the package's
    // compilation-unit checkpoint. It has a distinct key and the same total budget.
    FrozenSourcePlan plan{.roots = {sm.getFullPath(buffer->id)},
                          .frozenRootCount = 1,
                          .independent = true};
    try {
        auto witness = [&](const syntax::SyntaxTree&) {
            if (auto reason = frozenInputWitnessFailure()) {
                if (reason->starts_with("source context cannot"))
                    throw std::runtime_error(*reason);
                throw FrozenInputsChanged(*reason);
            }
            return true;
        };
        return m_frozenSources->prepare(plan, std::span(&*buffer, 1), sm, options, witness);
    }
    catch (const lsp::RequestCancelled&) {
        throw;
    }
    catch (const FrozenInputsChanged& error) {
        throw lsp::RequestFailed("Frozen inputs changed during lookup; retry: " +
                                 std::string(error.what()));
    }
    catch (const std::exception& error) {
        m_frozenSources->decline(error.what());
        return {};
    }
}
} // namespace server
