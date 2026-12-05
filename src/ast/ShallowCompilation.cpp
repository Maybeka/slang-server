//------------------------------------------------------------------------------
// ShallowCompilation.cpp
// Compilation state shared by a source file and its included-file analyses
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "ast/ShallowCompilation.h"

#include "ast/InstanceIndexer.h"
#include "ast/ServerCompilation.h"
#include "ast/TrustedUvmLibrary.h"
#include "util/ModelOwnerTrace.h"
#include "util/SlangExtensions.h"
#include "util/UvmPhaseTrace.h"

#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/diagnostics/AnalysisDiags.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/util/FlatMap.h"
#include "slang/util/ScopeGuard.h"

namespace server {
using namespace slang;

bool ShallowCompilation::usesActiveDesign(const ast::Compilation& design) const {
    return m_activeDesign && &m_activeDesign->getAnalysis().compilation == &design;
}

namespace {
void checkSourceDefinitions(ast::Compilation& compilation, const syntax::SyntaxTree& tree,
                            bool useNativeHierarchy) {
    const auto& root = compilation.getRoot();
    SmallVector<const ast::DefinitionSymbol*, 4> definitions;
    for (const auto* symbol : compilation.getDefinitions()) {
        const auto* definition = symbol->as_if<ast::DefinitionSymbol>();
        if (definition && definition->syntaxTree == &tree)
            definitions.push_back(definition);
    }
    if (definitions.empty())
        return;

    flat_hash_set<const ast::DefinitionSymbol*> reachable;
    if (useNativeHierarchy) {
        SmallVector<const ast::InstanceBodySymbol*, 4> sourceBodies;
        const auto depthLimit = compilation.getOptions().maxInstanceDepth;
        bool truncated = false;
        // Inspect scopes without binding statements. A child at the depth limit
        // can already have a real parent even though the diagnostic walk will
        // stop before visiting its body.
        const instance_hierarchy::Traversal hierarchy{.deferLeafElaboration = true,
                                                       .skipInactiveGenerate = true};
        auto walk = [&](auto& self, const ast::Scope& scope, size_t depth) -> void {
            hierarchy.visitChildren(scope, [&](const ast::InstanceSymbol& instance) {
                if (instance.body.flags.has(ast::InstanceFlags::Uninstantiated))
                    return;
                const auto& definition = instance.getDefinition();
                if (definition.syntaxTree == &tree) {
                    reachable.insert(&definition);
                    sourceBodies.push_back(&instance.body);
                }
                if (depth <= depthLimit)
                    self(self, instance.body, depth + 1);
                else
                    truncated = true;
            });
        };
        walk(walk, root, 1);

        if (truncated) {
            // A bounded native walk can abort the whole current root. Check
            // the edited bodies without recursing into descendant instances.
            for (const auto* body : sourceBodies)
                compilation.forceElaborate(*body);
        }
    }

    for (const auto* definition : definitions) {
        if (reachable.contains(definition))
            continue;
        auto& instance = ast::InstanceSymbol::createDefault(compilation, *definition);
        instance.setParent(root);
        compilation.forceElaborate(instance.body);
    }
}

// The shallow compilation keeps all syntax and declarations. Only the current
// instance overrides are narrowed, and only for this request.
std::optional<ActiveDesignContext> projectQueryInstances(
    ast::Compilation& shallow, const ServerCompilation& design, SourceLocation location,
    const lsp::RequestContext& ctx) {
    using namespace slang::syntax;
    const auto& sources = *shallow.getSourceManager();
    flat_hash_map<std::string_view, const ast::DefinitionSymbol*> definitions;
    const ast::DefinitionSymbol* target = nullptr;
    for (auto symbol : shallow.getDefinitions()) {
        auto definition = symbol->as_if<ast::DefinitionSymbol>();
        if (!definition)
            continue;
        auto node = definition->getSyntax();
        if (!node || !definition->getParentScope() ||
            definition->getParentScope()->asSymbol().kind != ast::SymbolKind::CompilationUnit ||
            !definitions.emplace(definition->name, definition).second)
            return std::nullopt;
        if (sources.getFullyExpandedLoc(definition->location).buffer() == location.buffer() &&
            sources.getFullyExpandedRange(node->sourceRange()).contains(location)) {
            if (target || node->kind != SyntaxKind::ModuleDeclaration)
                return std::nullopt;
            target = definition;
        }
    }
    if (!target)
        return std::nullopt;

    flat_hash_set<const BindDirectiveSyntax*> unmatchedBinds;
    for (const auto& tree : shallow.getSyntaxTrees()) {
        ctx.checkpoint("during query projection syntax validation");
        const auto& metadata = tree->getMetadata();
        if (metadata.hasDefparams || !metadata.bindDirectivesComplete ||
            std::ranges::any_of(tree->diagnostics(), [](const auto& diag) { return diag.isError(); }))
            return std::nullopt;
        const auto& root = tree->root();
        if (root.kind == SyntaxKind::ConfigDeclaration)
            return std::nullopt;
        if (auto unit = root.as_if<CompilationUnitSyntax>();
            unit && std::ranges::any_of(unit->members, [](const auto* member) {
                return member->kind == SyntaxKind::ConfigDeclaration;
            }))
            return std::nullopt;
        for (auto bind : metadata.bindDirectives) {
            if (bind->target->kind != SyntaxKind::IdentifierName || bind->targetInstances ||
                !bind->parent || bind->parent->kind != SyntaxKind::CompilationUnit)
                return std::nullopt;
            unmatchedBinds.emplace(bind);
        }
    }

    using Mode = ServerCompilation::InstanceIndexMode;
    auto current = design.createActiveDesignContext({}, ctx, Mode::OnDemand);
    auto& full = current.getAnalysis().compilation;
    const auto* fullSources = full.getSourceManager();
    if (!fullSources || !target->syntaxTree ||
        !sources.sharesRetainedSourcePrefix(*fullSources, target->syntaxTree->getSourceBufferIds()) ||
        !std::ranges::any_of(full.getSyntaxTrees(), [&](const auto& input) {
            return &input->root() == &target->syntaxTree->root();
        }))
        return std::nullopt;

    flat_hash_map<std::string_view, std::vector<const BindDirectiveSyntax*>> binds;
    // A bare bind target can resolve to an instance. Use the native definition
    // bindings from the current root to prove which binds are definition-wide.
    for (auto symbol : full.getDefinitions()) {
        if (auto definition = symbol->as_if<ast::DefinitionSymbol>()) {
            for (const auto& bind : full.getDefinitionBinds(*definition)) {
                if (bind.configRuleSyntax || bind.configBlockSyntax ||
                    !unmatchedBinds.erase(bind.bindSyntax))
                    return std::nullopt;
                binds[definition->name].push_back(bind.bindSyntax);
            }
        }
    }
    if (!unmatchedBinds.empty())
        return std::nullopt;

    flat_hash_set<std::string_view> included;
    std::vector<std::string_view> requested;
    auto include = [&](std::string_view name) {
        if (definitions.contains(name) && included.emplace(name).second)
            requested.push_back(name);
    };
    include(target->name);
    bool supported = true;
    size_t visits = 0;
    auto scan = makeSyntaxVisitor([&](auto& self, const auto& node) {
        if (!supported)
            return;
        if (!(++visits % 1024))
            ctx.checkpoint("during query projection syntax traversal");
        using T = std::remove_cvref_t<decltype(node)>;
        if constexpr (std::same_as<T, HierarchyInstantiationSyntax>)
            include(node.type.valueText());
        else if constexpr (std::same_as<T, IdentifierNameSyntax>)
            include(node.identifier.valueText());
        else if constexpr (std::same_as<T, VirtualInterfaceTypeSyntax>)
            include(node.name.valueText());
        else if constexpr (std::same_as<T, InterfacePortHeaderSyntax>) {
            if (node.nameOrKeyword.kind == parsing::TokenKind::InterfaceKeyword)
                supported = false;
            else
                include(node.nameOrKeyword.valueText());
        }
        else if constexpr (std::same_as<T, ScopedNameSyntax>) {
            if (node.separator.kind == parsing::TokenKind::Dot)
                supported = false;
        }
        if (node.kind == SyntaxKind::AnonymousProgram ||
            node.kind == SyntaxKind::CheckerInstantiation)
            supported = false;
        self.visitDefault(node);
    });
    for (size_t i = 0; supported && i < requested.size(); ++i) {
        const auto name = requested[i];
        auto definition = definitions.at(name);
        definition->getSyntax()->visit(scan);
        if (auto it = binds.find(name); it != binds.end())
            for (auto bind : it->second)
                bind->instantiation->visit(scan);
    }
    if (!supported)
        return std::nullopt;

    auto result = design.createActiveDesignContext(requested, ctx, Mode::OnDemand);
    auto instance = result.getBoundInstance(target->name);
    if (!instance || instance->getDefinition().getSyntax() != target->getSyntax())
        return std::nullopt;
    return result;
}
} // namespace

ShallowCompilation::ShallowCompilation(
    SourceManager& sourceManager, std::shared_ptr<syntax::SyntaxTree> tree, const Bag& options,
    const std::vector<std::shared_ptr<syntax::SyntaxTree>>& dependencies,
    const ServerCompilation* design, const lsp::RequestContext& ctx, bool packageOnly,
    BufferID sourceBuffer, std::optional<SourceLocation> queryLocation) :
    m_sourceManager(sourceManager), m_tree(std::move(tree)), m_allTrees{m_tree},
    m_analysisOptions(options.getOrDefault<analysis::AnalysisOptions>()) {
    auto trace = slang::ScopeGuard([&] {
        if (modelOwnerTraceEnabled() && m_compilation)
            traceModelOwner("shallow-link", m_compilation.get(),
                            m_activeDesign ? &m_activeDesign->getAnalysis().compilation : nullptr,
                            m_compilation->getTotalBytesAllocated(), 0, m_compilation.use_count());
    });
    m_fullDesignView = design != nullptr;
    m_pruneUnindexedInstances = options.getOrDefault<ShallowQueryViewOptions>().cooperative;
    if (auto setting = options.get<TrustedUvmImport>())
        m_sourceOwnerLease = setting->sourceOwner.lock();
    if (dependencies.size() <= 1) {
        if (!dependencies.empty() && dependencies.front() != m_tree)
            m_allTrees.push_back(dependencies.front());
    }
    else {
        // Keep first-seen order for binding, but don't rescan the growing
        // closure for each dependency in a large filelist.
        flat_hash_set<const syntax::SyntaxTree*> seen;
        seen.reserve(dependencies.size() + 1);
        seen.insert(m_tree.get());
        for (const auto& dependency : dependencies)
            if (seen.insert(dependency.get()).second)
                m_allTrees.push_back(dependency);
    }

    if (auto precompiled = options.get<syntax::PrecompiledUvmSyntax>();
        precompiled && precompiled->tree && !options.get<TrustedUvmImport>()) {
        const bool containsLibrary = std::ranges::any_of(m_allTrees, [](const auto& unit) {
            return std::ranges::any_of(unit->getMetadata().nodeMeta, [](const auto& entry) {
                auto* node = entry.first;
                return node->kind == syntax::SyntaxKind::PackageDeclaration &&
                       node->header->name.valueText() == "uvm_pkg";
            });
        });
        if (!containsLibrary)
            m_allTrees.push_back(precompiled->tree);
    }

    auto useSourceInstances = [&](std::span<const std::string_view> names,
                                  std::span<const syntax::ModuleDeclarationSyntax* const> declarations = {}) {
        auto active = design->createActiveDesignContext(names, ctx);
        std::vector<const ast::InstanceSymbol*> instances;
        instances.reserve(names.size());
        for (size_t i = 0; i < names.size(); ++i) {
            const auto* instance = active.getBoundInstance(names[i]);
            if (!instance || (!declarations.empty() &&
                              instance->getDefinition().getSyntax() != declarations[i]))
                return false;
            // A broken argument still needs the private view's default parameters.
            const bool invalid = std::ranges::any_of(instance->body.getParameters(), [](auto param) {
                const auto& symbol = param->symbol;
                if (auto value = symbol.template as_if<ast::ParameterSymbol>())
                    return value->getValue().bad();
                if (auto type = symbol.template as_if<ast::TypeParameterSymbol>())
                    return type->targetType.getType().isError();
                return false;
            });
            if (invalid)
                return false;
            instances.push_back(instance);
        }
        m_sourceInstances = std::move(instances);
        m_activeDesign = std::move(active);
        m_compilation = m_activeDesign->retainCompilation();
        m_editedDefinitionsElaborated = true;
        return true;
    };

    if (auto setting = options.get<TrustedUvmImport>();
        setting && setting->library && setting->enabled &&
        m_tree == setting->library->compilation->getSyntaxTrees().front()) {
        // A package can use its immutable semantic owner directly. A module
        // needs its selected current instance, including current driver context.
        std::vector<BufferID> enclosing;
        if (sourceBuffer.valid()) {
            enclosing.push_back(sourceBuffer);
            for (auto location = sourceManager.getIncludedFrom(sourceBuffer); location;
                 location = sourceManager.getIncludedFrom(location.buffer()))
                enclosing.push_back(location.buffer());
        }
        std::vector<std::string_view> names;
        for (const auto& name : setting->library->definitions) {
            auto definition = setting->library->compilation
                                  ->tryGetDefinition(name, setting->library->compilation->getRoot())
                                  .definition;
            if (definition &&
                (!sourceBuffer.valid() ||
                 std::ranges::find(
                     enclosing, sourceManager.getFullyExpandedLoc(definition->location).buffer()) !=
                     enclosing.end()))
                names.push_back(name);
        }
        if (names.empty()) {
            m_compilation = setting->library->compilation;
            return;
        }
        if (design && useSourceInstances(names))
            return;
        // Uninstantiated definitions still get a private default elaboration;
        // never add default bodies or overrides to the shared library owner.
    }

    // After cooperative diagnostics, rebuild the document index against the
    // completed instances when they cover this source. Unit-scope declarations
    // still need the ordinary document view. Bind directives add instances to
    // existing scopes and do not introduce declarations at unit scope.
    if (m_pruneUnindexedInstances && design && sourceBuffer.valid() && !packageOnly &&
        !design->needsDiagnosticPreparation()) {
        auto current = design->createActiveDesignContext({}, ctx);
        const auto& full = current.getAnalysis().compilation;
        const auto* fullSources = full.getSourceManager();
        const auto& root = m_tree->root();
        if (fullSources && std::ranges::any_of(full.getSyntaxTrees(), [&](const auto& input) {
                return &input->root() == &root;
            }) && sourceManager.sharesRetainedSourcePrefix(*fullSources, m_tree->getSourceBufferIds())) {
            std::vector<std::string_view> names;
            std::vector<const syntax::ModuleDeclarationSyntax*> declarations;
            auto addSourceModule = [&](const syntax::SyntaxNode& node) {
                if (sourceManager.getFullyExpandedLoc(node.getFirstToken().location()).buffer() !=
                    sourceBuffer || node.kind == syntax::SyntaxKind::BindDirective)
                    return true;
                if (node.kind != syntax::SyntaxKind::ModuleDeclaration)
                    return false;
                const auto& module = node.as<syntax::ModuleDeclarationSyntax>();
                declarations.push_back(&module);
                names.push_back(module.header->name.valueText());
                return true;
            };
            const auto* unit = root.as_if<syntax::CompilationUnitSyntax>();
            const bool supported = unit ? std::ranges::all_of(unit->members, [&](const auto* node) {
                return addSourceModule(*node);
            }) : addSourceModule(root);
            // A newly introduced sibling can have no saved instance selection.
            // Looking it up would materialize the whole design index even when
            // the request only needs a different, already selected module.
            if (supported && queryLocation && names.size() > 1) {
                const syntax::ModuleDeclarationSyntax* selected = nullptr;
                for (auto declaration : declarations) {
                    if (!sourceManager.getFullyExpandedRange(declaration->sourceRange())
                             .contains(*queryLocation))
                        continue;
                    if (selected) {
                        selected = nullptr;
                        break;
                    }
                    selected = declaration;
                }
                if (selected) {
                    const std::string_view name = selected->header->name.valueText();
                    if (useSourceInstances(std::span(&name, 1), std::span(&selected, 1))) {
                        m_requestScoped = true;
                        return;
                    }
                }
            }
            if (supported && !names.empty() && useSourceInstances(names, declarations))
                return;
        }
    }

    // Private fallback elaboration must use this consumer's source manager.
    // Fixed source navigation can start with the provider's retained tree;
    // namespace views share its nodes and buffers without reparsing the library.
    for (auto& tree : m_allTrees) {
        if (&tree->sourceManager() != &sourceManager) {
            auto view = syntax::SyntaxTree::sharedPrefixView(tree, sourceManager);
            if (m_tree == tree)
                m_tree = view;
            tree = std::move(view);
        }
    }

    auto cOptions = options.getOrDefault<ast::CompilationOptions>();
    cOptions.flags |= ast::CompilationFlags::AllowTopLevelIfacePorts;
    cOptions.flags |= ast::CompilationFlags::CheckUninstantiated;
    cOptions.flags |= ast::CompilationFlags::AllowInvalidTop;
    // Check the edited module and two levels of instantiated children.
    cOptions.maxInstanceDepth = 3;
    cOptions.topModules.clear();

    if (packageOnly) {
        cOptions.flags |= ast::CompilationFlags::PackageAnalysis;
        cOptions.flags &= ~ast::CompilationFlags::CheckUninstantiated;
    }
    ctx.checkpoint("before compilation construction");
    Bag shallowOptions{cOptions};
    if (const auto* registry = options.get<ast::ConfiguredSystemSubroutines>())
        shallowOptions.set(*registry);
    m_compilation = std::make_shared<ast::Compilation>(shallowOptions);
    const auto scopeBodyMode = m_fullDesignView ? ScopeBodyImportMode::LookupOnly
                                                : ScopeBodyImportMode::Publish;
    const bool trusted = importTrustedUvm(*m_compilation, sourceManager, options, m_allTrees,
                                          nullptr, scopeBodyMode);
    ctx.checkpoint("after compilation construction");
    for (auto& depTree : m_allTrees) {
        ctx.checkpoint("before adding syntax tree");
        m_compilation->addSyntaxTree(depTree, trusted);
        ctx.checkpoint("after adding syntax tree");
    }

    // PackageAnalysis has no instantiated RTL. Declared virtual-interface parameters
    // belong to its own types, not a selected unrelated instance in the full design.
    // Fixed module source views above still bind their actual full-design instance.
    const bool independentPackage = packageOnly && m_pruneUnindexedInstances;
    if (design && !independentPackage) {
        if (m_pruneUnindexedInstances && queryLocation && design->needsDiagnosticPreparation()) {
            auto projected = projectQueryInstances(*m_compilation, *design, *queryLocation, ctx);
            if (projected) {
                projected->applyOverrides(*m_compilation);
                m_activeDesign = std::move(projected);
                m_requestScoped = true;
                UvmPhaseTrace().mark("request-instance-projection-admitted");
                return;
            }
            UvmPhaseTrace().mark("request-instance-projection-declined");
        }
        std::vector<std::string_view> definitionNames;
        for (auto* symbol : m_compilation->getDefinitions()) {
            if (auto* definition = symbol->as_if<ast::DefinitionSymbol>())
                definitionNames.push_back(definition->name);
        }
        m_activeDesign = design->createActiveDesignContext(definitionNames, ctx);
        m_activeDesign->applyOverrides(*m_compilation);
    }
}

ShallowCompilation::ShallowCompilation(SourceManager& sm, std::shared_ptr<syntax::SyntaxTree> tree,
                                       std::shared_ptr<ast::Compilation> completedOwner,
                                       std::span<const ast::SubroutineSymbol* const> originals) :
    m_bodyQueryRoots(originals.begin(), originals.end()), m_sourceManager(sm),
    m_tree(std::move(tree)), m_allTrees{m_tree}, m_compilation(std::move(completedOwner)),
    m_fullDesignView(true), m_editedDefinitionsElaborated(true) {
    for (auto original : originals)
        if (&original->getCompilation() != m_compilation.get())
            throw std::logic_error("completed body context belongs to another compilation");
}

ShallowCompilation::ShallowCompilation(SourceManager& sm, std::shared_ptr<syntax::SyntaxTree> tree,
                                       std::shared_ptr<ShallowCompilation> owner,
                                       std::span<const ast::SubroutineSymbol* const> originals) :
    m_bodyQueryOwner(std::move(owner)), m_sourceManager(sm), m_tree(std::move(tree)) {
    m_compilation = std::make_shared<ast::Compilation>(
        Bag{m_bodyQueryOwner->getCompilation()->getOptions()});
    m_compilation->addSyntaxTree(m_tree);
    m_compilation->setBodyQueryContext(m_bodyQueryOwner->getCompilation());
    const syntax::FunctionDeclarationSyntax* syntax = nullptr;
    auto find = [&](auto&& self, const syntax::SyntaxNode& node) -> void {
        if (auto fn = node.as_if<syntax::FunctionDeclarationSyntax>()) {
            if (syntax)
                throw std::runtime_error("multiple query bodies");
            syntax = fn;
            return;
        }
        for (uint32_t i = 0; i < node.getChildCount(); ++i)
            if (auto child = node.childNode(i))
                self(self, *child);
    };
    find(find, m_tree->root());
    if (!syntax)
        throw std::runtime_error("missing query body");
    for (auto original : originals)
        m_bodyQueryRoots.push_back(
            &ast::SubroutineSymbol::createBodyQuery(*m_compilation, *syntax, *original));
}

bool ShallowCompilation::hasValidBuffers() const {
    for (auto& tree : m_allTrees) {
        if (!server::hasValidBuffers(m_sourceManager, tree))
            return false;
    }
    return true;
}

const Diagnostics& ShallowCompilation::getSemanticDiagnostics() {
    if (m_bodyQueryOwner)
        throw std::logic_error("body query diagnostics require current native compilation");
    if (!m_editedDefinitionsElaborated &&
        !m_compilation->hasFlag(ast::CompilationFlags::PackageAnalysis)) {
        checkSourceDefinitions(*m_compilation, *m_tree, !m_fullDesignView);
        m_editedDefinitionsElaborated = true;
    }

    const auto& diagnostics = m_compilation->getSemanticDiagnostics();
    // The full design owns cache admission. Private query views clear tops
    // and cap instance depth; publishing them can evict the active DUT graph
    // with a different parameter / option variant during read-only queries.
    if (!m_fullDesignView)
        m_compilation->offerInstanceBodies(m_compilation);
    return diagnostics;
}

const Diagnostics& ShallowCompilation::getAnalysisDiags() {
    if (!m_cachedAnalysisDiags) {
        auto* manager = getAnalysisManager();
        if (!manager)
            return m_cachedAnalysisDiags.emplace();
        // Shallow analysis does not have all references to definitions and package members.
        m_cachedAnalysisDiags = manager->getDiagnostics().filter(
            {diag::UnusedDefinition, diag::UnusedPackageParameter,
             diag::UnusedPackageSubroutine, diag::UnusedPackageTypedef,
             diag::UnusedPackageVar});
    }
    return *m_cachedAnalysisDiags;
}

analysis::AnalysisManager* ShallowCompilation::getAnalysisManager() {
    if (m_bodyQueryOwner)
        return nullptr;
    if (!m_sourceInstances.empty())
        return &m_activeDesign->getAnalysis().getAnalysisManager();
    if (m_driverAnalysis)
        return m_driverAnalysis.get();

    (void)getSemanticDiagnostics();
    if (m_compilation->getRoot().topInstances.empty()) {
        m_cachedAnalysisDiags = Diagnostics{};
        return nullptr;
    }

    auto manager = std::make_unique<analysis::AnalysisManager>(m_analysisOptions);
    m_compilation->freeze();
    manager->analyze(*m_compilation);
    m_compilation->unfreeze();

    m_driverAnalysis = std::move(manager);
    return m_driverAnalysis.get();
}

std::vector<const analysis::ValueDriver*> ShallowCompilation::getDrivers(
    const ast::ValueSymbol& symbol) {
    if (m_bodyQueryOwner) {
        // Native procedure analysis does not register automatic variables as
        // value drivers. Fields are selected through their aggregate root and
        // parameters cannot be driven. All other values require a current
        // design-wide driver graph, which the private body view cannot supply.
        if (auto variable = symbol.as_if<ast::VariableSymbol>();
            variable && variable->lifetime == ast::VariableLifetime::Automatic &&
            !symbol.isConnectedToRefPort())
            return {};
        if (symbol.kind == ast::SymbolKind::Field || ast::ParameterSymbol::isKind(symbol.kind))
            return {};
        throw std::logic_error("body hover requires current native driver information");
    }
    if (!m_sourceInstances.empty())
        return m_activeDesign->getAnalysis().getDrivers(symbol);
    if (m_activeDesign) {
        auto* designSymbol = getDesignSymbol(symbol);
        if (auto* designValue = designSymbol ? designSymbol->as_if<ast::ValueSymbol>() : nullptr)
            return m_activeDesign->getAnalysis().getDrivers(*designValue);
    }

    auto* manager = getAnalysisManager();
    if (!manager)
        return {};
    if (!m_analysisQueries)
        m_analysisQueries = std::make_unique<analysis::AnalysisQueries>(*m_compilation, *manager);
    return m_analysisQueries->getDrivers(symbol);
}

} // namespace server
