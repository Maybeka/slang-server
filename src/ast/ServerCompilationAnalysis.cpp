#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
//------------------------------------------------------------------------------
// ServerCompilationAnalysis.cpp
// Implementation of server compilation analysis class
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "ast/ServerCompilationAnalysis.h"

#include "ast/ProjectedInstanceHierarchy.h"
#include "ast/TrustedUvmLibrary.h"
#include "util/Logging.h"
#include "util/ModelOwnerTrace.h"
#include "util/UvmPhaseTrace.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>

#include "slang/analysis/AnalysisManager.h"
#include "slang/analysis/ValueDriver.h"
#include "slang/ast/Compilation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/ScopeGuard.h"

namespace server {

namespace {
// Mechanism-only sampling. One row per root; no per-checkpoint file I/O and no
// clock reads unless this separate probe is explicitly enabled.
class RootBindingTrace {
    using Clock = std::chrono::steady_clock;
    std::string path;
    Clock::time_point last;
    Clock::duration maximum{};
    size_t checks = 0;
    bool finished = false;

public:
    explicit RootBindingTrace(bool active) {
        if (active)
            if (auto value = std::getenv("SLANG_ROOT_QUANTUM_TRACE")) {
                path = value;
                last = Clock::now();
            }
    }
    void checkpoint() {
        if (path.empty())
            return;
        auto now = Clock::now();
        maximum = std::max(maximum, now - last);
        last = now;
        ++checks;
    }
    void finish(bool completed) noexcept {
        if (path.empty() || finished)
            return;
        finished = true;
        maximum = std::max(maximum, Clock::now() - last);
        if (auto file = std::fopen(path.c_str(), "a")) {
            auto micros = std::chrono::duration_cast<std::chrono::microseconds>(maximum).count();
            std::fprintf(file, "%ld\t%lld\t%zu\t%d\n", long(slang::OS::getpid()),
                         static_cast<long long>(micros), checks, int(completed));
            std::fclose(file);
        }
    }
    ~RootBindingTrace() { finish(false); }
};
} // namespace

ServerCompilationAnalysis::ServerCompilationAnalysis(
    const std::unordered_map<std::string, std::shared_ptr<SlangDoc>>& documents, Bag& options,
    SourceManager& sourceManager, const lsp::RequestContext& ctx, bool allowDisposableRoot,
    std::shared_ptr<const void> sourceOwner, bool postponeInstanceIndex) :
    ServerCompilationAnalysis(
        options,
        [&] {
            UvmPhaseTrace phases;
            std::vector<std::shared_ptr<syntax::SyntaxTree>> trees;
            trees.reserve(documents.size());
            for (const auto& [_, doc] : documents) {
                ctx.checkpoint("during full-model syntax discovery");
                trees.push_back(doc->getSyntaxTree(ctx));
            }
            phases.mark("model-syntax-discovery");
            return trees;
        }(),
        sourceManager, ctx, allowDisposableRoot, std::move(sourceOwner), postponeInstanceIndex) {
}

ServerCompilationAnalysis::ServerCompilationAnalysis(
    Bag& options, std::vector<std::shared_ptr<syntax::SyntaxTree>> trees,
    SourceManager& sourceManager, const lsp::RequestContext& ctx, bool allowDisposableRoot,
    std::shared_ptr<const void> sourceOwner, bool postponeInstanceIndex,
    std::shared_ptr<ast::Compilation> nativePlan) :
    m_compilationOwner(nativePlan ? std::move(nativePlan) : std::make_shared<ast::Compilation>(options)),
    compilation(*m_compilationOwner),
    m_analysisOptions(options.getOrDefault<slang::analysis::AnalysisOptions>()),
    m_parallelOptions(options.getOrDefault<ParallelDiagnosticOptions>()) {
    if (compilation.hasFlag(ast::CompilationFlags::TrackSubroutineBodyDependencies) ||
        (m_parallelOptions.enabled && m_parallelOptions.workers > 1))
        m_analysisOptions.flags |= slang::analysis::AnalysisFlags::RetainProcedureSummaries;
    traceModelOwner("full-start", &compilation);
    bool completed = false;
    auto traceFailure = slang::ScopeGuard([&] {
        if (!completed && modelOwnerTraceEnabled())
            traceModelOwner("full-abort", &compilation, nullptr,
                            compilation.getTotalBytesAllocated());
    });
    UvmPhaseTrace phases;
    const bool reusedNativePlan = !compilation.getSyntaxTrees().empty();
    ctx.checkpoint("before full-model library import");
    const auto* librarySetting = options.get<TrustedUvmImport>();
    const bool trusted = certifyTrustedUvmImport(librarySetting, sourceManager, trees,
                                                  &m_libraryImportStatus);
    // Establish isolation before binding, never by retaining the mutable source
    // namespace after elaboration. Initial selected scopes can retain this
    // model directly; contextual dependencies still keep the compact route.
    auto* modelSources = &sourceManager;
    auto modelOptions = options;
    struct IndependentSourceOwner {
        std::shared_ptr<SourceManager> sources;
        std::shared_ptr<TrustedUvmLibrary> library;
    };
    if (auto bodySetting = options.get<ScopeBodyImport>()) {
        m_scopeBodyCache = bodySetting->cache;
        auto cache = bodySetting->cache.lock();
        const bool initial = trusted && cache && cache->wantsInitialModel();
        const bool bindFallback = trusted && cache && !initial && cache->wantsBindFallbackModel(trees);
        if (bindFallback) {
            if (allowDisposableRoot && postponeInstanceIndex &&
                ctx.method() == "textDocument/definition") {
                m_pendingBindInputs = trees;
                phases.mark("scope-bind-owner-preparation-deferred");
            }
            else {
                cache->prepareForDefinitionBind(trees, ctx);
            }
        }
        if (initial || bindFallback) {
            std::vector<BufferID> required;
            for (const auto& tree : trees)
                for (auto id : tree->getSourceBufferIds())
                    required.push_back(id);
            auto isolated = sourceManager.forkRetainedNamespace(required);
            cache->trackRetainedSources(isolated);
            auto lease = std::make_shared<IndependentSourceOwner>(isolated, librarySetting->library);
            auto import = *librarySetting;
            import.sourceOwner = lease;
            modelOptions.set(std::move(import));
            auto bodies = *bodySetting;
            bodies.sourceLibraries = lease;
            bodies.independentModel = true;
            modelOptions.set(std::move(bodies));
            m_originalSyntax.reserve(trees.size());
            for (auto& tree : trees) {
                m_originalSyntax.emplace_back(tree);
                auto parseOptions = tree->options();
                parseOptions.set(*modelOptions.get<TrustedUvmImport>());
                tree = syntax::SyntaxTree::sharedPrefixView(tree, *isolated, &parseOptions);
            }
            modelSources = isolated.get();
            sourceOwner = lease;
            cache->trackRetainedBodyReferences(compilation, bindFallback);
            m_independentBodyModel = true;
        }
    }
    if (modelOwnerTraceEnabled())
        traceModelOwner("full-syntax-discovered", &compilation, nullptr,
                        compilation.getTotalBytesAllocated());
    // Isolation copies the certified trees' nodes, parser metadata and native
    // source locations into another owner without changing the input graph.
    if (trusted)
        installCertifiedTrustedUvm(compilation, *modelSources,
                                    *modelOptions.get<TrustedUvmImport>(), modelOptions,
                                    &m_libraryImportStatus);
    // Native models need the same namespace lifetime guarantee as imported views.
    // Keep only the SourceLifetime (sources + library identities), never the driver.
    if (sourceOwner && !compilation.getSourceOwnerLease())
        compilation.retainSourceOwner(std::move(sourceOwner));
    ctx.checkpoint("after full-model library import");
    phases.mark("model-library-import");
    if (modelOwnerTraceEnabled())
        traceModelOwner("full-library-imported", &compilation, nullptr,
                        compilation.getTotalBytesAllocated());
    std::unordered_set<BufferID> seenBuffers;

    if (!reusedNativePlan)
        compilation.addSyntaxTrees(trees, trusted, [&](bool installed) {
            ctx.checkpoint(installed ? "after full-model syntax installation"
                                     : "before full-model syntax installation");
        });
    m_hasConfiguredProviders = !compilation.getOptions().defaultLiblist.empty();
    for (auto& tree : trees) {
        if (auto* library = tree->getSourceLibrary())
            m_hasConfiguredProviders |= !library->isDefault;
        for (auto bufferId : tree->getSourceBufferIds()) {
            if (seenBuffers.insert(bufferId).second)
                m_inputSourceBuffers.push_back(bufferId);
        }
    }

    phases.mark("model-syntax-installation");
    if (modelOwnerTraceEnabled())
        traceModelOwner("full-syntax-installed", &compilation, nullptr,
                        compilation.getTotalBytesAllocated());
    // Retain buffer data to prevent deallocation while this compilation exists
    m_retainedBuffers = modelSources->retainBuffers(m_inputSourceBuffers);

    // reset and rebuild indexed info
    ctx.checkpoint("before full-model root binding");
    auto& root = [&]() -> decltype(auto) {
        if (reusedNativePlan) {
            phases.mark("model-native-scope-plan-reused");
            return compilation.getRoot();
        }
        const bool disposableRoot = ctx && allowDisposableRoot;
        RootBindingTrace rootTrace(disposableRoot);
        auto checkpointRoot = [&] {
            rootTrace.checkpoint();
            ctx.checkpoint("during private root binding");
        };
        auto& result = disposableRoot ? compilation.getDisposableRoot(checkpointRoot)
                                      : compilation.getRoot();
        rootTrace.finish(true);
        return result;
    }();
    if (!m_hasConfiguredProviders) {
        m_hasConfiguredProviders = std::ranges::any_of(root.topInstances, [](const auto* instance) {
            return instance->resolvedConfig != nullptr;
        });
    }
    ctx.checkpoint("after full-model root binding");
    phases.mark("model-root-binding");
    if (modelOwnerTraceEnabled())
        traceModelOwner("full-root-bound", &compilation, nullptr,
                        compilation.getTotalBytesAllocated());
    if (!postponeInstanceIndex) {
        instances.reset(&root, [&] { ctx.checkpoint("during full-model instance indexing"); },
                        allowDisposableRoot && compilation.getOptions().errorLimit == 0);
        ctx.checkpoint("after full-model instance indexing");
        phases.mark("model-instance-indexing");
    }

    // symbol references are not indexed until cone tracing is requested
    m_references.reset();
    completed = true;
    if (modelOwnerTraceEnabled())
        traceModelOwner("full-ready", &compilation, nullptr, compilation.getTotalBytesAllocated());
}

void ServerCompilationAnalysis::buildInstanceIndex(const lsp::RequestContext& ctx, bool deferLeaves) {
    InstanceIndexer candidate;
    candidate.reset(&compilation.getRoot(), [&] {
        ctx.checkpoint("during full-model instance indexing");
    }, deferLeaves);
    ctx.checkpoint("after full-model instance indexing");
    instances = std::move(candidate);
    UvmPhaseTrace().mark("model-instance-indexing");
}

ServerCompilationAnalysis::~ServerCompilationAnalysis() {
    if (modelOwnerTraceEnabled())
        traceModelOwner("full-release", &compilation, nullptr, compilation.getTotalBytesAllocated(),
                        analysisMemoryBytes());
}

bool ServerCompilationAnalysis::matchesInputSyntax(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees) const {
    if (!m_originalSyntax.empty())
        return std::ranges::equal(m_originalSyntax, trees, {}, &std::weak_ptr<syntax::SyntaxTree>::lock);
    return std::ranges::equal(compilation.getSyntaxTrees(), trees);
}

bool ServerCompilationAnalysis::releaseRecomputableCaches() {
    bool releasedAnalysis = false;
    if (auto cache = m_scopeBodyCache.lock())
        releasedAnalysis = cache->releaseAnalysisSnapshots();
    const bool released = releasedAnalysis || m_driverAnalysis || m_intrinsicAnalysis ||
                          m_analysisQueries || m_references.has_value();
    // Queries and reference indexes contain pointers into the manager.
    m_references.reset();
    m_analysisQueries.reset();
    m_driverAnalysis.reset();
    m_intrinsicAnalysis.reset();
    return released;
}

void ServerCompilationAnalysis::prepareDeferredBindOwner(const lsp::RequestContext& ctx) {
    if (m_pendingBindInputs.empty())
        return;
    // The first semantic walk can import bodies, whether it starts for
    // background diagnostics or for a foreground driver query.
    ctx.checkpoint("before deferred bind owner preparation");
    if (auto cache = m_scopeBodyCache.lock())
        cache->prepareForDefinitionBind(m_pendingBindInputs, ctx);
    m_pendingBindInputs.clear();
    UvmPhaseTrace().mark("scope-bind-owner-prepared-before-diagnostics");
}

void ServerCompilationAnalysis::prepareDisposableDiagnostics(const lsp::RequestContext& ctx) {
    prepareDeferredBindOwner(ctx);
    UvmPhaseTrace phases;
    ctx.checkpoint("before private full-design semantics");
    (void)compilation.getDisposableSemanticDiagnostics(
        ctx ? std::function<void()>([&] { ctx.checkpoint("during private full-design semantics"); })
            : std::function<void()>{});
    ctx.checkpoint("after private full-design semantics");
    phases.mark("private-full-semantics");
    (void)getAnalysisManager(ctx);
    ctx.checkpoint("after private full-design diagnostics");
    phases.mark("private-full-dataflow");
}

size_t ServerCompilationAnalysis::analysisMemoryBytes() const {
    // Replay stats exclude borrowed summaries. Account for both retained owners.
    return (m_driverAnalysis ? m_driverAnalysis->getStats().memoryUsage : 0) +
           (m_intrinsicAnalysis ? m_intrinsicAnalysis->getStats().memoryUsage : 0);
}

slang::analysis::AnalysisManager& ServerCompilationAnalysis::getProcedureReuseBaseline(
    const lsp::RequestContext& ctx) {
    auto& serial = getAnalysisManager(ctx);
    return m_intrinsicAnalysis ? *m_intrinsicAnalysis : serial;
}

slang::analysis::AnalysisManager& ServerCompilationAnalysis::getAnalysisManager(
    const lsp::RequestContext& ctx) {
    // A declined import cannot replay or publish frozen bodies. Keep the weak
    // cache reference for reclamation, but leave it out of native diagnostics.
    const auto cache = m_libraryImportStatus.status == "imported" ? m_scopeBodyCache.lock()
                                                                  : nullptr;
    if (!m_driverAnalysis) {
        prepareDeferredBindOwner(ctx);
        m_importedProcedureReplay = false;
        if (m_independentBodyModel || compilation.hasImportedInstanceBodies())
            m_analysisOptions.flags |= slang::analysis::AnalysisFlags::RetainProcedureSummaries;
        // A query can refresh the design before the save-triggered diagnostic
        // pass. Complete elaboration before freezing it for driver analysis.
        ctx.throwIfCancelled("before full-design semantics");
        (void)compilation.getSemanticDiagnostics();
        ctx.throwIfCancelled("after full-design semantics");
        if (cache && (!m_independentBodyModel || compilation.hasImportedInstanceBodies()))
            compilation.offerInstanceBodies(m_compilationOwner);
        ctx.throwIfCancelled("before full-design dataflow");
        // Analyze a private candidate. Cancellation must neither cache a partial
        // manager nor leave the shared compilation frozen for foreground queries.
        m_parallelStats = {};
        std::shared_ptr<slang::ThreadPool> pool;
#if defined(SLANG_USE_THREADS)
        m_parallelStats.observerSerial = ctx.hasCheckpointObserver();
        if (m_parallelOptions.enabled && m_parallelOptions.workers > 1 &&
            !compilation.hasFatalErrors() && !ctx.hasCheckpointObserver() && !BS::this_thread::get_index()) {
            const auto count = std::min(m_parallelOptions.workers, uint32_t(8));
            pool = std::make_shared<slang::ThreadPool>(count);
            m_parallelStats.workers = count;
            m_parallelStats.attempted = true;
        }
#endif
        const char* trace = std::getenv("SLANG_PARALLEL_DIAGNOSTIC_TRACE");
        auto event = [trace](const char* name, size_t workers) {
            if (trace)
                if (auto* file = std::fopen(trace, "a")) {
                    std::fprintf(file, "%s\t%zu\n", name, workers);
                    std::fclose(file);
                }
        };
        auto active = std::make_shared<std::optional<lsp::RequestContext>>();
        auto releaseRequest = slang::ScopeGuard([&] { active->reset(); });
        if (ctx) active->emplace(ctx);
        const auto caller = std::this_thread::get_id();
        auto workerNoted = std::make_shared<std::atomic_bool>(false);
        auto makeManager = [&](std::shared_ptr<slang::ThreadPool> workers) {
            auto result = std::make_unique<slang::analysis::AnalysisManager>(m_analysisOptions,
                                                                           workers);
            if (ctx) {
                if (workers || compilation.hasFlag(ast::CompilationFlags::TrackSubroutineBodyDependencies))
                    result->setCheckpoint([active, caller, workerNoted, event, workers] {
                        if (workers && std::this_thread::get_id() != caller &&
                            !workerNoted->exchange(true, std::memory_order_relaxed))
                            event("worker-active", uint32_t(workers->get_thread_count()));
                        if (*active) (*active)->checkpoint("during diagnostic procedure");
                    });
                result->addListener([active](const slang::analysis::AnalyzedProcedure&) {
                    if (*active) (*active)->checkpoint("after diagnostic procedure");
                });
                result->addListener([active](const slang::analysis::AnalyzedScope&) {
                    if (*active) (*active)->checkpoint("after diagnostic scope");
                });
                result->addListener([active](const slang::analysis::AnalyzedAssertion&) {
                    if (*active) (*active)->checkpoint("after diagnostic assertion");
                });
            }
            return result;
        };
        auto analysis = makeManager(pool);
        if (!pool && cache)
            if (auto baseline = cache->analysisFor(compilation)) {
                try {
                    analysis->setImportedBodyProcedureReuse(std::move(baseline));
                    m_importedProcedureReplay = true;
                }
                catch (const std::invalid_argument&) {
                    // Changed analysis settings keep the Native route.
                }
            }
        std::shared_ptr<slang::analysis::AnalysisManager> intrinsic;
        compilation.freeze();
        {
            auto unfreeze = slang::ScopeGuard([&] {
                compilation.unfreeze();
                event("unfrozen", m_parallelStats.workers);
            });
            {
                // analyze() can throw while still launching tasks, before its
                // ordinary wait(). Never thaw or clear request state first.
                auto drain = slang::ScopeGuard([&] {
                    if (pool) pool->wait();
                    event("drained", m_parallelStats.workers);
                });
                event("start", m_parallelStats.workers);
                analysis->analyze(compilation);
            }
            ctx.throwIfCancelled("after full-design dataflow");
            if (pool) {
                // Parallel registration is allowed only in the private summary
                // pass. Replay all Native scopes / ports / drivers serially using
                // unchanged intrinsic summaries; contextual checks remain fresh.
                intrinsic = std::move(analysis);
                analysis = makeManager(nullptr);
                ctx.throwIfCancelled("before serial driver diagnostic replay");
                analysis->setProcedureReuse(intrinsic);
                m_parallelStats.serialReplay = true;
                event("serial-replay", m_parallelStats.workers);
                analysis->analyze(compilation);
                const auto [reused, recomputed] = analysis->getProcedureReuseCounts();
                m_parallelStats.proceduresReused = reused;
                m_parallelStats.proceduresRecomputed = recomputed;
                event("procedures-reused", reused);
                event("procedures-recomputed", recomputed);
                m_parallelStats.kept = true;
                event("parallel-summary-kept", m_parallelStats.workers);
            }
        }
        ctx.throwIfCancelled("after full-design dataflow");
        m_intrinsicAnalysis = std::move(intrinsic);
        if (m_importedProcedureReplay) {
            const auto [reused, recomputed] = analysis->getProcedureReuseCounts();
            cache->noteProcedureReuse(reused, recomputed);
        }
        m_driverAnalysis = std::move(analysis);
        if (modelOwnerTraceEnabled())
            traceModelOwner("full-dataflow", &compilation, nullptr,
                            compilation.getTotalBytesAllocated(),
                            analysisMemoryBytes(), weak_from_this().use_count());
    }
    // A graph that can be retained directly must not escape while dataflow
    // is still populating it.
    if (cache) {
        if (m_independentBodyModel)
            compilation.offerInstanceBodies(m_compilationOwner);
        if (!m_importedProcedureReplay)
            cache->retainAnalysis(m_compilationOwner,
                                  m_intrinsicAnalysis ? m_intrinsicAnalysis : m_driverAnalysis);
    }
    return *m_driverAnalysis;
}

slang::Diagnostics ServerCompilationAnalysis::issueDiagnosticsTo(
    slang::DiagnosticEngine& diagEngine, const lsp::RequestContext& ctx,
    const std::function<void(size_t, const slang::Diagnostic&)>& issue) {
    prepareDeferredBindOwner(ctx);
    UvmPhaseTrace phases;
    ctx.throwIfCancelled("before full-design semantics");
    // Semantic diagnostics from compilation
    for (auto& diag : compilation.getSemanticDiagnostics()) {
        if (issue)
            issue(1, diag);
        else
            diagEngine.issue(diag);
    }

    phases.mark("diagnostic-full-semantics");
    ctx.throwIfCancelled("after full-design semantics");
    // Driver analysis diagnostics (multi-driven, unused, etc)
    auto& driverAnalysis = getAnalysisManager(ctx);
    phases.mark("diagnostic-full-dataflow");
    auto diagnostics = driverAnalysis.getDiagnostics();
    INFO("Driver analysis found {} diagnostics", diagnostics.size());
    for (const auto& diag : diagnostics) {
        if (issue)
            issue(2, diag);
        else
            diagEngine.issue(diag);
    }
    return diagnostics;
}

std::vector<const slang::analysis::ValueDriver*> ServerCompilationAnalysis::getDrivers(
    const slang::ast::ValueSymbol& symbol, const lsp::RequestContext& ctx) {
    if (!m_analysisQueries) {
        auto& manager = getAnalysisManager(ctx);
        m_analysisQueries = std::make_unique<slang::analysis::AnalysisQueries>(compilation,
                                                                               manager);
    }
    ctx.checkpoint("before cone driver lookup");
    auto result = m_analysisQueries->getDrivers(symbol);
    ctx.checkpoint("after cone driver lookup");
    return result;
}

const slang::ast::Symbol& ServerCompilationAnalysis::lookupConeSymbol(
    const std::string& path, const lsp::RequestContext& ctx) {
    ctx.checkpoint("before cone path lookup");
    slang::ast::LookupResult result;
    slang::ast::ASTContext context(compilation.getRoot(), slang::ast::LookupLocation::max);
    slang::ast::Lookup::name(compilation.parseName(path), context, slang::ast::LookupFlags::NoBodyScopeDependencies,
                             result);
    if (!result.found) {
        throw std::runtime_error(fmt::format("Could not find path in compiled design: {}", path));
    }

    ctx.checkpoint("after cone path lookup");
    return *result.found;
}

std::set<ConeLeaf> ServerCompilationAnalysis::getDriverCone(const std::string& path,
                                                            const lsp::RequestContext& ctx) {
    const auto& symbol = lookupConeSymbol(path, ctx);
    const slang::ast::ValueSymbol* lookupSymbol = symbol.as_if<slang::ast::ValueSymbol>();
    const slang::ast::ValueSymbol* resultSymbol =
        ConeLeaf::concreteSymbol(&symbol)->as_if<slang::ast::ValueSymbol>();
    if (!lookupSymbol || !resultSymbol) {
        throw std::runtime_error(fmt::format("Path is not a value symbol: {}", path));
    }

    auto drivers = getDrivers(*resultSymbol, ctx);
    if (lookupSymbol != resultSymbol) {
        for (auto* driver : getDrivers(*lookupSymbol, ctx)) {
            if (std::ranges::find(drivers, driver) == drivers.end()) {
                drivers.push_back(driver);
            }
        }
    }
    DriversTracer tracer(resultSymbol, ctx);
    for (auto* driver : drivers) {
        ctx.checkpoint("during driver cone traversal");
        // slang sets the containingSymbol on an input port driver to the
        // instance body. Visit the parent InstanceSymbol instead so we
        // include the port's connection expression in the driver.
        if (driver->isInputPort()) {
            auto* body = driver->containingSymbol->as_if<ast::InstanceBodySymbol>();
            if (body && body->parentInstance) {
                body->parentInstance->visit(tracer);
                continue;
            }
        }

        // Side-effect drivers use the instance symbol as the containing
        // symbol, while the actual use of the symbol was in the instance
        // body. The drivers tracer does not descend from an instance
        // symbol into the instance body, to prevent a symbol that is
        // connected to an instance's output port from inheriting that
        // output's drivers within the instance body.
        if (driver->flags.has(analysis::DriverFlags::FromSideEffect)) {
            if (auto* instance = driver->containingSymbol->as_if<ast::InstanceSymbol>()) {
                instance->body.visit(tracer);
                continue;
            }
        }
        driver->containingSymbol->visit(tracer);
    }

    return tracer.getLeaves();
}

std::set<ConeLeaf> ServerCompilationAnalysis::getLoadCone(const std::string& path,
                                                          const lsp::RequestContext& ctx) {
    const auto& symbol = lookupConeSymbol(path, ctx);
    const auto* concrete = ConeLeaf::concreteSymbol(&symbol);
    const auto* value = concrete ? concrete->as_if<ast::ValueSymbol>() : nullptr;
    if (!value)
        throw std::runtime_error(fmt::format("Path is not a value symbol: {}", path));
    if (!m_references) {
        ReferenceIndexer prepared;
        prepared.reset(&compilation.getRoot(), ctx);
        ctx.checkpoint("before cone reference index commit");
        m_references.emplace(std::move(prepared));
    }

    auto it = m_references->symbolToUses.find(value);
    if (it == m_references->symbolToUses.end())
        return {};

    std::set<ConeLeaf> leaves;
    for (const auto* use : it->second) {
        ctx.checkpoint("during load cone traversal");
        // Event / control state belongs to this use only. Symbol allocation
        // order must not turn an unrelated port connection into a self-load.
        LoadsTracer coneTracer(&symbol, ctx);
        use->visit(coneTracer);
        const auto current = coneTracer.getLeaves();
        leaves.insert(current.begin(), current.end());
    }

    return leaves;
}

} // namespace server
