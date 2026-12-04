//------------------------------------------------------------------------------
// ShallowAnalysis.cpp
// Implementation of document analysis class
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "document/ShallowAnalysis.h"
#include "SystemTaskDocs.h"
#include "slang/ast/SystemSubroutine.h"

#include "document/InlayHintCollector.h"
#include "lsp/LspTypes.h"
#include "util/Converters.h"
#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <ranges>
#include <string_view>

#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/diagnostics/CompilationDiags.h"
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/CoverSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/Type.h"
#include "slang/parsing/Token.h"
#include "slang/parsing/TokenKind.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxFacts.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/FlatMap.h"
#include "slang/util/ScopeGuard.h"
#include "slang/util/Util.h"
namespace server {
using namespace slang;

// A conservative graph of possible instantiations. Only a negative result
// is used to skip a branch. Symbol order still comes from the native walk.
namespace {
std::optional<slang::flat_hash_set<std::string_view>> findReachableDefinitions(
    slang::ast::Compilation& comp,
    std::span<const slang::ast::Symbol* const> definitions,
    std::span<const slang::ast::DefinitionSymbol* const> wanted,
    const lsp::RequestContext& ctx) {
    using namespace slang;
    using namespace slang::ast;
    using namespace slang::syntax;
    flat_hash_set<const SyntaxTree*> verifiedTrees;
    flat_hash_set<const BindDirectiveSyntax*> unmatchedBinds;
    auto verify = [&](const SyntaxTree& tree) {
        if (!verifiedTrees.emplace(&tree).second)
            return true;
        const auto& metadata = tree.getMetadata();
        // SyntaxTree exposes its diagnostic buffer only through a mutable accessor.
        if (std::ranges::any_of(const_cast<SyntaxTree&>(tree).diagnostics(),
                                [](const Diagnostic& diagnostic) { return diagnostic.isError(); }) ||
            metadata.hasDefparams || !metadata.bindDirectivesComplete)
            return false;
        if (metadata.hasBindDirectives &&
            (metadata.bindDirectives.empty() ||
             !std::ranges::all_of(metadata.bindDirectives, [](const auto* bind) {
                 return !bind->targetInstances && bind->target->kind == SyntaxKind::IdentifierName &&
                        bind->parent && bind->parent->kind == SyntaxKind::CompilationUnit;
             })))
            return false;
        for (auto bind : metadata.bindDirectives)
            unmatchedBinds.emplace(bind);
        const auto& root = tree.root();
        if (root.kind == SyntaxKind::ConfigDeclaration)
            return false;
        if (const auto* unit = root.as_if<CompilationUnitSyntax>())
            if (std::ranges::any_of(unit->members, [](const SyntaxNode* item) {
                    return item->kind == SyntaxKind::ConfigDeclaration;
                }))
                return false;
        return true;
    };
    for (const auto& tree : comp.getSyntaxTrees())
        if (!verify(*tree))
            return std::nullopt;
    flat_hash_map<std::string_view, SmallVector<std::string_view, 4>> parents;
    flat_hash_set<std::string_view> reachable;
    std::vector<std::string_view> pending;
    const auto mark = [&](std::string_view name) {
        if (reachable.emplace(name).second)
            pending.push_back(name);
    };
    for (const auto* target : wanted)
        mark(target->name);
    size_t visits = 0;
    for (const auto* symbol : definitions) {
        ctx.checkpoint("during shallow definition reachability");
        const auto* definition = symbol->as_if<DefinitionSymbol>();
        if (!definition)
            continue;
        const auto* syntax = definition->getSyntax();
        if (!syntax || !definition->syntaxTree || !verify(*definition->syntaxTree) ||
            !definition->getParentScope() ||
            definition->getParentScope()->asSymbol().kind != SymbolKind::CompilationUnit)
            return std::nullopt;
        const auto name = definition->name;
        auto edge = [&](std::string_view child) {
            if (!child.empty())
                parents[child].push_back(name);
            else
                mark(name);
        };
        auto scan = makeSyntaxVisitor([&](auto& self, const auto& node) {
            if (!(++visits % 1024))
                ctx.checkpoint("during shallow definition syntax traversal");
            using T = std::remove_cvref_t<decltype(node)>;
            if constexpr (std::is_same_v<T, HierarchyInstantiationSyntax>)
                edge(node.type.valueText());
            else if constexpr (std::is_same_v<T, DataDeclarationSyntax>) {
                if (const auto* type = node.type->template as_if<NamedTypeSyntax>())
                    if (const auto* id = type->name->template as_if<IdentifierNameSyntax>())
                        edge(id->identifier.valueText());
                self.visitDefault(node);
            }
            else {
                if (node.kind == SyntaxKind::CheckerInstantiation ||
                    node.kind == SyntaxKind::AnonymousProgram)
                    mark(name);
                self.visitDefault(node);
            }
        });
        syntax->visit(scan);
        for (const auto& bind : comp.getDefinitionBinds(*definition)) {
            unmatchedBinds.erase(bind.bindSyntax);
            if (!bind.instantiationDefSyntax || bind.configBlockSyntax) {
                mark(name);
                continue;
            }
            const auto* declaration = bind.instantiationDefSyntax->as_if<ModuleDeclarationSyntax>();
            if (!declaration)
                mark(name);
            else
                edge(declaration->header->name.valueText());
        }
    }
    // A bare identifier can also resolve to an instance target. Only directives
    // accounted for by the resolved definition binds are covered by this graph.
    if (!unmatchedBinds.empty())
        return std::nullopt;
    for (size_t i = 0; i < pending.size(); ++i) {
        ctx.checkpoint("during reverse shallow hierarchy lookup");
        if (auto found = parents.find(pending[i]); found != parents.end())
            for (auto parent : found->second)
                mark(parent);
    }
    return reachable;
}
} // namespace

// Helper to check if two symbols represent the same semantic entity.
// After normalization in getSymbolAtToken, most symbols should have pointer equality.
// This fallback handles edge cases where different instance bodies create different
// symbol objects for the same source-level declaration (e.g., parameters).
static bool symbolsMatch(const ast::Symbol* a, const ast::Symbol* b) {
    if (!a || !b) {
        return false;
    }
    if (a == b) {
        return true;
    }
    // Match by location as a fallback
    if (a->location == b->location) {
        return true;
    }
    return false;
}
// Independent parses can assign different buffer IDs to the same declaration.
// File text identity alone is insufficient: the same header or macro can declare
// different members at different include / expansion sites.
static bool sameDeclarationLocation(SourceLocation a, SourceLocation b,
                                    const SourceManager& sources, unsigned depth = 0) {
    if (a == b)
        return true;
    if (!a || !b || depth >= 128)
        return false;
    const bool aMacro = sources.isMacroLoc(a), bMacro = sources.isMacroLoc(b);
    if (aMacro || bMacro) {
        if (!aMacro || !bMacro || sources.isMacroArgLoc(a) != sources.isMacroArgLoc(b) ||
            sources.getMacroName(a) != sources.getMacroName(b))
            return false;
        const auto ar = sources.getExpansionRange(a), br = sources.getExpansionRange(b);
        return sameDeclarationLocation(sources.getOriginalLoc(a), sources.getOriginalLoc(b),
                                       sources, depth + 1) &&
               sameDeclarationLocation(ar.start(), br.start(), sources, depth + 1) &&
               sameDeclarationLocation(ar.end(), br.end(), sources, depth + 1);
    }
    if (a.offset() != b.offset() ||
        sources.getFullPath(a.buffer()) != sources.getFullPath(b.buffer()))
        return false;
    auto at = sources.getSourceText(a.buffer()), bt = sources.getSourceText(b.buffer());
    if (at.data() != bt.data() || at.size() != bt.size())
        return false;
    return sameDeclarationLocation(sources.getIncludedFrom(a.buffer()),
                                   sources.getIncludedFrom(b.buffer()), sources, depth + 1);
}

ShallowAnalysis::ShallowAnalysis(BufferID buffer, std::shared_ptr<ShallowCompilation> compilation,
                                 const lsp::RequestContext& ctx,
                                 const ShallowAnalysis* syntaxSource) :
    syntaxes(syntaxSource && syntaxSource->getBuffer() == buffer &&
                     syntaxSource->getSyntaxTree() == compilation->getSyntaxTree() &&
                     &syntaxSource->m_sourceManager == &compilation->getSourceManager()
                 ? syntaxSource->syntaxes
                 : SyntaxIndexer(*compilation->getSyntaxTree(), buffer)),
    m_sourceManager(compilation->getSourceManager()), m_buffer(buffer),
    m_shallowCompilation(std::move(compilation)), m_symbolTreeVisitor(m_sourceManager, buffer),
    m_symbolIndexer(buffer) {
    if (ctx)
        m_symbolIndexer.setCheckpoint([&] { ctx.checkpoint("during symbol indexing"); });
    auto releaseCheckpoint = ScopeGuard([&] { m_symbolIndexer.setCheckpoint({}); });
    ctx.checkpoint("after syntax indexing");
    if (syntaxes.collected.empty())
        ERROR("No syntaxes found in document {}", m_sourceManager.getFullPath(m_buffer).string());

    const auto& tree = m_shallowCompilation->getSyntaxTree();
    for (auto& macro : tree->getDefinedMacros())
        macros[macro->name.valueText()] = macro;
    for (auto& ref : tree->getPreprocessorMetadata().macroRefs)
        macroUsageDefinitions[ref.syntax] = ref.definition;

    for (auto loc = m_sourceManager.getIncludedFrom(buffer); loc;
         loc = m_sourceManager.getIncludedFrom(loc.buffer())) {
        m_symbolIndexer.enclosingBuffers.push_back(loc.buffer());
    }
    if (!m_shallowCompilation->getBodyQueryRoots().empty()) {
        for (auto* body : m_shallowCompilation->getBodyQueryRoots())
            body->visit(m_symbolIndexer);
        ctx.checkpoint("after detached body indexing");
        return;
    }
    ctx.checkpoint("before root binding");
    auto& root = getCompilation()->getRoot();
    ctx.checkpoint("after root binding");
    ctx.checkpoint("before symbol indexing");
    if (!m_shallowCompilation->getSourceInstances().empty()) {
        for (auto package : getCompilation()->getImportedPackages())
            package->visit(m_symbolIndexer);
        for (auto instance : m_shallowCompilation->getSourceInstances()) {
            instance->getDefinition().visit(m_symbolIndexer);
            instance->body.visit(m_symbolIndexer);
        }
        if (m_shallowCompilation->isRequestScoped()) {
            ctx.checkpoint("after selected instance symbol indexing");
            return;
        }
    }
    else {
        root.visit(m_symbolIndexer);
    }
    SmallVector<const ast::DefinitionSymbol*> unindexedDefinitions;
    const auto definitions = getCompilation()->getDefinitions();
    for (auto* symbol : definitions) {
        auto* definition = symbol->as_if<ast::DefinitionSymbol>();
        if (!definition ||
            m_sourceManager.getFullyExpandedLoc(definition->location).buffer() != m_buffer ||
            m_symbolIndexer.getSymbol(definition->getSyntax()))
            continue;
        unindexedDefinitions.push_back(definition);
    }
    // Module declarations can be reached through instances in sibling includes and arrays.
    if (!unindexedDefinitions.empty()) {
        auto reachable = m_shallowCompilation->canPruneUnindexedInstances()
            ? findReachableDefinitions(*getCompilation(), definitions, unindexedDefinitions, ctx)
            : std::nullopt;
        size_t visited = 0;
        auto visitor = ast::makeVisitor([&](auto& visitor, const auto& symbol) {
            if ((visited++ & 1023u) == 0)
                ctx.checkpoint("during unindexed definition traversal");
            using T = std::decay_t<decltype(symbol)>;
            if constexpr (std::is_same_v<T, ast::InstanceSymbol>) {
                const auto& body = symbol.getCanonicalBody() ? *symbol.getCanonicalBody()
                                                             : symbol.body;
                if (std::ranges::find(unindexedDefinitions, &symbol.getDefinition()) !=
                    unindexedDefinitions.end())
                    body.visit(m_symbolIndexer);
                // Nested definitions may only become visible after their owner elaborates.
                const auto* parent = symbol.getDefinition().getParentScope();
                if (!reachable || symbol.resolvedConfig || symbol.body.hierarchyOverrideNode ||
                    !parent || parent->asSymbol().kind != ast::SymbolKind::CompilationUnit ||
                    reachable->contains(symbol.getDefinition().name))
                    body.visit(visitor);
            }
            else if constexpr (std::is_base_of_v<ast::Scope, T>) {
                visitor.visitDefault(symbol);
            }
        });
        getCompilation()->getRoot().visit(visitor);
    }
    // A declaration beyond the shallow hierarchy still needs a scope for local navigation.
    for (auto* definition : unindexedDefinitions) {
        if (m_symbolIndexer.getSymbol(definition->getSyntax()))
            continue;
        auto& instance = ast::InstanceSymbol::createDefault(*getCompilation(), *definition);
        instance.setParent(getCompilation()->getRoot());
        instance.visit(m_symbolIndexer);
    }
    ctx.checkpoint("after symbol indexing");
}

ShallowAnalysis::ShallowAnalysis(
    SourceManager& sm, BufferID buffer, std::shared_ptr<syntax::SyntaxTree> tree, Bag options,
    const std::vector<std::shared_ptr<syntax::SyntaxTree>>& dependencies,
    const ServerCompilation* design, const lsp::RequestContext& ctx, bool packageOnly,
    std::optional<SourceLocation> queryLocation) :
    ShallowAnalysis(buffer,
                    std::make_shared<ShallowCompilation>(sm, std::move(tree), options, dependencies,
                                                         design, ctx, packageOnly, buffer,
                                                         queryLocation),
                    ctx) {
    ctx.checkpoint("after per-file indexing");
}

std::vector<const ast::SubroutineSymbol*> ShallowAnalysis::getSubroutines(
    const syntax::SyntaxNode& syntax, const lsp::RequestContext& ctx, bool prepareGenericContexts) {
    // Generic handle declarations are lazy. Symbol-only indexing can encounter
    // the generic before any concrete type is bound, so no method is indexed.
    // Bind declaration types only in this edited buffer, then visit existing
    // specializations of the enclosing generic (including consumer-owned ones).
    const syntax::SyntaxNode* enclosing = syntax.parent;
    while (enclosing && enclosing->kind != syntax::SyntaxKind::ClassDeclaration)
        enclosing = enclosing->parent;
    std::vector<const ast::GenericClassDefSymbol*> generics;
    if (auto found = m_symbolIndexer.syntex.find(enclosing); found != m_symbolIndexer.syntex.end())
        for (const auto* symbol : found->second)
            if (const auto* generic = symbol->as_if<ast::GenericClassDefSymbol>())
                generics.push_back(generic);
    if (prepareGenericContexts && !generics.empty()) {
        std::unordered_set<const ast::VariableSymbol*> declarations;
        for (const auto& [_, symbols] : m_symbolIndexer.syntex)
            for (const auto* symbol : symbols)
                if (symbol->location.buffer() == m_buffer &&
                    ast::VariableSymbol::isKind(symbol->kind))
                    declarations.insert(&symbol->as<ast::VariableSymbol>());
        for (const auto* declaration : declarations) {
            ctx.checkpoint("bind generic query context declarations");
            declaration->getType();
        }
        for (const auto* generic : generics) {
            std::vector<const ast::Type*> specializations;
            for (const auto& type : generic->specializations())
                specializations.push_back(&type);
            for (const auto* type : specializations) {
                ctx.checkpoint("index generic method contexts");
                type->visit(m_symbolIndexer);
            }
        }
        for (const auto* type : getCompilation()->getImportedClassSpecializations())
            if (const auto* cls = type->as_if<ast::ClassType>();
                cls && std::ranges::find(generics, cls->genericClass) != generics.end()) {
                ctx.checkpoint("index imported generic method contexts");
                type->visit(m_symbolIndexer);
            }
    }
    std::vector<const ast::SubroutineSymbol*> result;
    for (auto scope : m_symbolIndexer.getScopesForSyntax(syntax))
        if (auto fn = scope->asSymbol().as_if<ast::SubroutineSymbol>();
            fn && fn->getSyntax() == &syntax)
            result.push_back(fn);
    if (result.empty() && !m_shallowCompilation->getBodyQueryRoots().empty()) {
        // Completed Native and selected-module views can have separate CST
        // objects for the same input occurrence. Compare expanded syntax and
        // physical endpoints, not just text or a coincident source offset.
        const auto first = m_sourceManager.getFullyExpandedLoc(syntax.getFirstToken().location());
        const auto last = m_sourceManager.getFullyExpandedLoc(syntax.getLastToken().range().end());
        size_t visited = 0;
        auto equal = [&](auto&& self, const syntax::SyntaxNode& a,
                         const syntax::SyntaxNode& b) -> bool {
            if ((visited++ & 255u) == 0)
                ctx.checkpoint("compare completed body query syntax");
            if (a.kind != b.kind || a.getChildCount() != b.getChildCount())
                return false;
            for (uint32_t i = 0; i < a.getChildCount(); ++i) {
                auto left = a.childNode(i);
                auto right = b.childNode(i);
                if (bool(left) != bool(right))
                    return false;
                if (left) {
                    if (!self(self, *left, *right))
                        return false;
                }
                else {
                    auto lt = a.childToken(i);
                    auto rt = b.childToken(i);
                    if (lt.kind != rt.kind || lt.isMissing() != rt.isMissing() ||
                        lt.rawText() != rt.rawText())
                        return false;
                }
            }
            return true;
        };
        std::unordered_map<const syntax::SyntaxNode*, bool> matches;
        for (auto fn : m_shallowCompilation->getBodyQueryRoots()) {
            auto declaration = fn->getSyntax();
            if (!declaration)
                continue;
            auto [entry, inserted] = matches.try_emplace(declaration, false);
            if (inserted) {
                const auto begin = m_sourceManager.getFullyExpandedLoc(
                    declaration->getFirstToken().location());
                const auto end = m_sourceManager.getFullyExpandedLoc(
                    declaration->getLastToken().range().end());
                entry->second = first && last && begin && end && first.offset() == begin.offset() &&
                                last.offset() == end.offset() &&
                                m_sourceManager.getFullPath(first.buffer()) ==
                                    m_sourceManager.getFullPath(begin.buffer()) &&
                                m_sourceManager.getFullPath(last.buffer()) ==
                                    m_sourceManager.getFullPath(end.buffer()) &&
                                equal(equal, syntax, *declaration);
            }
            if (entry->second)
                result.push_back(fn);
        }
    }
    return result;
}

static BufferID semanticDiagnosticBuffer(const SourceManager& manager, SourceLocation location) {
    // Attribute macro bodies to the call and substitutions to the original argument.
    while (manager.isMacroLoc(location))
        location = manager.isMacroArgLoc(location) ? manager.getOriginalLoc(location)
                                                   : manager.getExpansionLoc(location);
    return location.buffer();
}

void SemanticDiagnosticBatch::Result::issueForBuffer(DiagnosticEngine& engine,
                                                     const SourceManager& manager,
                                                     BufferID buffer) const {
    if (reused) {
        for (const auto* diagnostic : attributed)
            engine.issue(*diagnostic);
        return;
    }
    for (const auto& diagnostic : diagnostics) {
        if (diagnostic.code != diag::MaxInstanceDepthExceeded &&
            semanticDiagnosticBuffer(manager, diagnostic.location) == buffer)
            engine.issue(diagnostic);
    }
}

bool SemanticDiagnosticBatch::hasValidBuffers(const ShallowCompilation& model) {
    if (&model.getSourceManager() == m_verifiedSnapshot)
        return !m_verifiedSnapshot->snapshotIncomplete();
    ++m_statistics.bufferValidations;
    return model.hasValidBuffers();
}

bool SemanticDiagnosticBatch::eligible(const ShallowCompilation& model) {
    if (model.hasActiveDesign() || !model.getCompilation() ||
        model.getCompilation()->hasFatalErrors() ||
        !model.getCompilation()->getRoot().topInstances.empty())
        return false;
    auto trees = model.getCompilation()->getSyntaxTrees();
    if (trees.empty() || trees.front() != model.getSyntaxTree())
        return false;
    const bool hasPackage = std::ranges::any_of(model.getSyntaxTree()->getMetadata().nodeMeta,
        [](const auto& entry) { return entry.first->kind == syntax::SyntaxKind::PackageDeclaration; });
    if (!hasPackage)
        return false;
    for (auto* symbol : model.getCompilation()->getDefinitions()) {
        auto* definition = symbol->as_if<ast::DefinitionSymbol>();
        if (definition && definition->syntaxTree == model.getSyntaxTree().get())
            return false;
    }
    return hasValidBuffers(model);
}

SemanticDiagnosticBatch::Result SemanticDiagnosticBatch::reuseProducer(Producer& producer,
                                                                       BufferID buffer) {
    ++m_statistics.hits;
    const auto& diagnostics = producer.model->getCompilation()->getSemanticDiagnostics();
    if (!producer.buckets) {
        auto& buckets = producer.buckets.emplace();
        for (const auto& diagnostic : diagnostics) {
            if (diagnostic.code != diag::MaxInstanceDepthExceeded)
                buckets[semanticDiagnosticBuffer(producer.model->getSourceManager(),
                                                 diagnostic.location)].push_back(&diagnostic);
        }
        m_statistics.indexedDiagnostics += diagnostics.size();
    }
    auto bucket = producer.buckets->find(buffer);
    return {diagnostics, true, bucket == producer.buckets->end()
        ? std::span<const Diagnostic* const>{} : std::span<const Diagnostic* const>(bucket->second)};
}

SemanticDiagnosticBatch::Result SemanticDiagnosticBatch::collect(
    const std::shared_ptr<ShallowAnalysis>& analysis) {
    return collect(analysis->getShallowCompilation(), analysis->getBuffer());
}

SemanticDiagnosticBatch::Result SemanticDiagnosticBatch::collect(
    const std::shared_ptr<ShallowCompilation>& model, BufferID buffer) {
    // Driver options and SourceManager are stable throughout this synchronous batch.
    // Owner discovery and the complete dependency closure are recomputed by each refresh.
    const bool canReuse = eligible(*model);
    const auto* syntax = model->getSyntaxTree().get();
    if (auto candidates = canReuse ? m_producers.find(syntax) : m_producers.end();
        candidates != m_producers.end()) {
        for (auto& producer : candidates->second) {
            auto& compilation = *producer.model->getCompilation();
            // Registration checked the finalized package structure. A later
            // source replacement or diagnostic failure can still invalidate it.
            if (&producer.model->getSourceManager() == &model->getSourceManager() &&
                compilation.hasFlag(ast::CompilationFlags::PackageAnalysis) ==
                    model->getCompilation()->hasFlag(ast::CompilationFlags::PackageAnalysis) &&
                (&compilation == model->getCompilation().get() ||
                 std::ranges::equal(compilation.getSyntaxTrees(),
                                    model->getCompilation()->getSyntaxTrees())) &&
                !compilation.hasFatalErrors() && hasValidBuffers(*producer.model)) {
                return reuseProducer(producer, buffer);
            }
        }
    }
    ++m_statistics.computations;
    const auto& diagnostics = model->getSemanticDiagnostics();
    if (canReuse && eligible(*model))
        m_producers[syntax].push_back({model, std::nullopt});
    return {diagnostics, false};
}

std::optional<std::string> ShallowAnalysis::getDesignInstancePathAtToken(
    const parsing::Token* token) const {
    if (!m_shallowCompilation->hasActiveDesign() || !token)
        return {};

    auto* syntax = syntaxes.getTokenParent(token);
    if (!syntax)
        return {};

    const syntax::HierarchicalInstanceSyntax* instanceSyntax = nullptr;
    if (auto* port = syntax->as_if<syntax::NamedPortConnectionSyntax>()) {
        if (&port->name != token)
            return {};

        for (auto parent = syntax->parent; parent; parent = parent->parent) {
            if (auto* instance = parent->as_if<syntax::HierarchicalInstanceSyntax>()) {
                instanceSyntax = instance;
                break;
            }
        }
    }
    else {
        const syntax::HierarchyInstantiationSyntax* instantiation = nullptr;
        if (auto* hierarchy = syntax->as_if<syntax::HierarchyInstantiationSyntax>()) {
            if (&hierarchy->type == token)
                instantiation = hierarchy;
        }
        else if (auto* parameter = syntax->as_if<syntax::NamedParamAssignmentSyntax>()) {
            if (&parameter->name != token)
                return {};

            for (auto parent = syntax->parent; parent; parent = parent->parent) {
                if (auto* hierarchy = parent->as_if<syntax::HierarchyInstantiationSyntax>()) {
                    instantiation = hierarchy;
                    break;
                }
            }
        }

        // A shared type or parameter token cannot distinguish comma-separated instances.
        if (!instantiation || instantiation->instances.size() != 1)
            return {};
        instanceSyntax = instantiation->instances[0];
    }

    auto* shallowInstance = instanceSyntax ? m_symbolIndexer.getSymbol(instanceSyntax) : nullptr;
    auto* designInstance = shallowInstance ? getDesignSymbol(*shallowInstance) : nullptr;
    while (auto* array = designInstance ? designInstance->as_if<ast::InstanceArraySymbol>()
                                        : nullptr) {
        if (array->elements.empty())
            return {};
        designInstance = array->elements.front();
    }

    auto* instance = designInstance ? designInstance->as_if<ast::InstanceSymbol>() : nullptr;
    return instance ? std::optional(instance->getHierarchicalPath()) : std::nullopt;
}

std::vector<lsp::DocumentSymbol> ShallowAnalysis::getDocSymbols(const lsp::RequestContext& ctx) {
    return m_symbolTreeVisitor.getSymbols(m_shallowCompilation->getSyntaxTree(), true, m_buffer,
                                          ctx);
}

const parsing::Token* ShallowAnalysis::getTokenAt(SourceLocation loc) const {
    return syntaxes.getTokenAt(loc);
}

const syntax::NameSyntax* ShallowAnalysis::findNameSyntax(const syntax::SyntaxNode& node) const {
    if (node.parent == nullptr) {
        return nullptr;
    }
    // Untaken ifdefs go token -> tokenlist -> ifdef directive.
    // This should apply for other directives as well
    if (syntax::DirectiveSyntax::isKind(node.kind)) {
        return nullptr;
    }
    auto scopedParent = node.parent->as_if<syntax::ScopedNameSyntax>();
    if (scopedParent && scopedParent->right == &node) {
        return findNameSyntax(*node.parent);
    }
    else if (syntax::NameSyntax::isKind(node.kind)) {
        return &node.as<syntax::NameSyntax>();
    }

    return findNameSyntax(*node.parent);
}

bool ShallowAnalysis::isOverSelector(const parsing::Token* node,
                                     const ast::LookupResult& result) const {
    if (result.selectors.empty()) {
        return false;
    }

    for (const auto& sel : result.selectors) {
        if (auto member = std::get_if<ast::LookupResult::MemberSelector>(&sel)) {
            if (node->valueText().data() == member->name.data()) {
                return true;
            }
        }
        if (auto index = std::get_if<const syntax::ElementSelectSyntax*>(&sel)) {
            if ((*index)->sourceRange().contains(node->location())) {
                return true;
            }
        }
    }
    return false;
}

const ast::Symbol* ShallowAnalysis::handleScopedNameLookup(const syntax::NameSyntax* nameSyntax,
                                                           const ast::ASTContext& context) const {
    auto scopedParent = nameSyntax->parent->as_if<syntax::ScopedNameSyntax>();
    if (!scopedParent || nameSyntax->kind != syntax::SyntaxKind::IdentifierName) {
        return nullptr;
    }
    ast::LookupResult result;
    ast::Lookup::name(*scopedParent, context, ast::LookupFlags::AllowDefaultGenericClassScope,
                      result);
    if (!result.found) {
        return nullptr;
    }

    if (!result.path.empty()) {
        return result.path.front().symbol.get();
    }
    return nullptr;
}

const ast::Symbol* ShallowAnalysis::handleInterfacePortHeader(const parsing::Token* node,
                                                              const syntax::SyntaxNode* syntax,
                                                              const ast::Scope* scope) const {

    auto& header = syntax->parent->as<syntax::InterfacePortHeaderSyntax>();
    auto iface = getCompilation()->tryGetDefinition(header.nameOrKeyword.valueText(), *scope);

    if (node == &header.nameOrKeyword) {
        return iface.definition;
    }

    if (!iface.definition || !header.modport) {
        return nullptr;
    }

    auto& idef = iface.definition->as<ast::DefinitionSymbol>();
    auto& inst = ast::InstanceSymbol::createDefault(*getCompilation(), idef);

    // TODO: avoid creating a default instance each time
    return inst.body.lookupName(header.modport->member.valueText());
}

const ast::Scope* ShallowAnalysis::getScopeFromSym(const ast::Symbol* symbol) const {
    if (!symbol) {
        return nullptr;
    }

    if (symbol->isScope()) {
        return &symbol->as<ast::Scope>();
    }

    auto typeScope = [](const ast::Type& original) -> const ast::Scope* {
        auto& type = unwrapErrorType(original);
        if (auto* covergroup = type.as_if<ast::CovergroupType>())
            return &covergroup->getBody();
        if (type.isScope())
            return &type.as<ast::Scope>();
        if (auto* virtualInterface = type.as_if<ast::VirtualInterfaceType>()) {
            // Use the bound instance, including parameter overrides and modport
            // restrictions; a default interface instance can describe the wrong type.
            if (virtualInterface->modport)
                return virtualInterface->modport;
            return &virtualInterface->iface.body;
        }
        return nullptr;
    };
    if (symbol->isType()) {
        return typeScope(symbol->as<ast::Type>());
    }
    else if (ast::ValueSymbol::isKind(symbol->kind)) {
        return typeScope(symbol->as<ast::ValueSymbol>().getType());
    }
    else if (ast::InstanceSymbol::isKind(symbol->kind)) {
        return &symbol->as<ast::InstanceSymbol>().body.as<ast::Scope>();
    }
    else if (ast::InterfacePortSymbol::isKind(symbol->kind)) {
        auto& port = symbol->as<ast::InterfacePortSymbol>();
        auto [connSym, modport] = port.getConnection();
        auto scope = getScopeFromSym(connSym);

        auto instanceArray = connSym ? connSym->as_if<ast::InstanceArraySymbol>() : nullptr;
        if ((!connSym || (instanceArray && instanceArray->elements.empty())) && port.interfaceDef) {
            auto parentScope = port.getParentScope();
            if (!parentScope)
                return nullptr;

            if (instanceArray && !port.getDeclaredRange()) {
                auto it = m_interfaceArrayQueryElements.find(&port);
                if (it == m_interfaceArrayQueryElements.end()) {
                    auto& element = ast::InstanceSymbol::createInterfacePortQueryElement(port);
                    it = m_interfaceArrayQueryElements.emplace(&port, &element).first;
                }
                scope = &it->second->body;
            }
            else {
                auto [it, inserted] =
                    m_interfaceFallbackScopes.try_emplace(port.interfaceDef, nullptr);
                if (inserted) {
                    auto& fallback = ast::InstanceSymbol::createDefault(
                        parentScope->getCompilation(), *port.interfaceDef);
                    fallback.name = "";
                    it->second = &fallback.body;
                }
                scope = it->second;
            }
            if (!port.modport.empty()) {
                auto fallbackModport = scope->find(port.modport);
                if (fallbackModport && fallbackModport->kind == ast::SymbolKind::Modport)
                    return &fallbackModport->as<ast::Scope>();
            }
            return scope;
        }

        if (!modport) {
            return scope;
        }

        if (scope) {
            auto realModport = scope->find(modport->name);
            if (realModport && realModport->kind == ast::SymbolKind::Modport) {
                return &realModport->as<ast::Scope>();
            }
        }
        return modport;
    }

    return nullptr;
}

const ast::Symbol* ShallowAnalysis::getAssignmentPatternTargetSymbol(
    const syntax::AssignmentPatternExpressionSyntax& pattern) const {
    auto getSymbolFromSyntax = [&](const syntax::SyntaxNode& target) {
        auto* token = syntaxes.getTokenAt(target.getLastToken().location());
        return getSymbolAtToken(token);
    };

    if (pattern.type)
        return getSymbolFromSyntax(*pattern.type);

    auto* parent = pattern.parent.get();
    if (!parent)
        return nullptr;

    if (auto* assignment = parent->as_if<syntax::BinaryExpressionSyntax>();
        assignment && assignment->right.get() == &pattern &&
        syntax::SyntaxFacts::isAssignmentOperator(assignment->kind)) {
        return getSymbolFromSyntax(*assignment->left);
    }

    if (auto* value = parent->as_if<syntax::EqualsValueClauseSyntax>();
        value && value->expr.get() == &pattern && value->parent) {
        if (auto* declarator = value->parent->as_if<syntax::DeclaratorSyntax>())
            return getSymbolAtToken(&declarator->name);
    }

    if (auto* statement = parent->as_if<syntax::ReturnStatementSyntax>();
        statement && statement->returnValue == &pattern) {
        for (auto* scope : m_symbolIndexer.getScopesForSyntax(*statement, getCompilation().get())) {
            for (; scope; scope = scope->asSymbol().getParentScope()) {
                if (auto* function = scope->asSymbol().as_if<ast::SubroutineSymbol>())
                    return &function->getReturnType();
            }
        }
        return nullptr;
    }

    auto targetType = [](const ast::Symbol* target) -> const ast::Type* {
        if (!target)
            return nullptr;
        if (auto* type = target->as_if<ast::Type>())
            return &unwrapErrorType(*type);
        if (auto* value = target->as_if<ast::ValueSymbol>())
            return &unwrapErrorType(value->getType());
        return nullptr;
    };
    if (auto* outer = parent->parent
                          ? parent->parent->as_if<syntax::AssignmentPatternExpressionSyntax>()
                          : nullptr) {
        if (auto* type = targetType(getAssignmentPatternTargetSymbol(*outer))) {
            if (auto* element = type->getArrayElementType())
                return element;
            if (auto* simple = parent->as_if<syntax::SimpleAssignmentPatternSyntax>();
                simple && (type->isStruct() || type->isUnion())) {
                size_t index = 0;
                for (auto* item : simple->items) {
                    if (item == &pattern) {
                        for (auto& member : type->as<ast::Scope>().members()) {
                            if (member.kind == ast::SymbolKind::Field && index-- == 0)
                                return &member;
                        }
                        break;
                    }
                    ++index;
                }
            }
        }
        return nullptr;
    }

    if (auto* item = parent->as_if<syntax::AssignmentPatternItemSyntax>();
        item && item->expr.get() == &pattern && item->parent && item->parent->parent) {
        auto* outerPattern =
            item->parent->parent->as_if<syntax::AssignmentPatternExpressionSyntax>();
        if (!outerPattern)
            return nullptr;

        auto* outerTarget = getAssignmentPatternTargetSymbol(*outerPattern);
        if (!outerTarget)
            return nullptr;

        if (auto* outerType = targetType(outerTarget)) {
            if (auto* elementType = outerType->getArrayElementType())
                return elementType;
        }

        auto* key = item->key->as_if<syntax::IdentifierNameSyntax>();
        if (!key)
            return nullptr;
        auto* outerScope = getScopeFromSym(outerTarget);
        return outerScope ? outerScope->find(key->identifier.valueText()) : nullptr;
    }

    const syntax::SyntaxNode* node = parent;
    if (auto* sequence = node->as_if<syntax::SimpleSequenceExprSyntax>();
        sequence && sequence->expr.get() == &pattern) {
        node = sequence->parent.get();
    }
    if (auto* property = node ? node->as_if<syntax::SimplePropertyExprSyntax>() : nullptr;
        property && property->expr.get() == parent) {
        node = property->parent.get();
    }

    if (auto* named = node ? node->as_if<syntax::NamedPortConnectionSyntax>() : nullptr)
        return getSymbolAtToken(&named->name);
    if (auto* ordered = node ? node->as_if<syntax::OrderedPortConnectionSyntax>() : nullptr) {
        auto* instance = ordered->parent
                             ? ordered->parent->as_if<syntax::HierarchicalInstanceSyntax>()
                             : nullptr;
        if (!instance || !instance->decl)
            return nullptr;
        auto* symbol = getSymbolAtToken(&instance->decl->name);
        while (auto* array = symbol ? symbol->as_if<ast::InstanceArraySymbol>() : nullptr)
            symbol = array->elements.empty() ? nullptr : array->elements.front();
        auto* inst = symbol ? symbol->as_if<ast::InstanceSymbol>() : nullptr;
        if (!inst)
            return nullptr;
        auto ports = inst->body.getPortList();
        for (size_t index = 0; index < instance->connections.size() && index < ports.size();
             ++index) {
            if (instance->connections[index] == ordered) {
                if (auto* port = ports[index]->as_if<ast::PortSymbol>())
                    return port->internalSymbol ? port->internalSymbol : port;
                break;
            }
        }
        return nullptr;
    }

    auto* argument = node ? node->as_if<syntax::ArgumentSyntax>() : nullptr;
    auto* arguments = argument && argument->parent
                          ? argument->parent->as_if<syntax::ArgumentListSyntax>()
                          : nullptr;
    if (!arguments)
        return nullptr;

    auto* subroutine = getArgumentSubroutine(*arguments);
    if (!subroutine)
        return nullptr;

    auto formals = subroutine->getArguments();
    if (auto* named = argument->as_if<syntax::NamedArgumentSyntax>()) {
        auto formal = std::ranges::find(formals, named->name.valueText(),
                                        [](const auto* arg) { return arg->name; });
        return formal != formals.end() ? *formal : nullptr;
    }

    for (size_t index = 0; index < arguments->parameters.size(); index++) {
        if (arguments->parameters[index] == argument)
            return index < formals.size() ? formals[index] : nullptr;
    }
    return nullptr;
}

const ast::SubroutineSymbol* ShallowAnalysis::getConstructor(
    const syntax::NewClassExpressionSyntax& expression) const {
    const ast::Symbol* target = nullptr;
    const auto* parent = expression.parent.get();
    if (auto* scoped = expression.scopedNew->as_if<syntax::ScopedNameSyntax>()) {
        target = getSymbolAtToken(scoped->left->getLastTokenPtr());
    }
    else if (parent && parent->kind == syntax::SyntaxKind::EqualsValueClause && parent->parent) {
        if (auto* declarator = parent->parent->as_if<syntax::DeclaratorSyntax>())
            target = getSymbolAtToken(&declarator->name);
    }
    else if (parent && parent->kind == syntax::SyntaxKind::AssignmentExpression) {
        target = getSymbolAtToken(parent->as<syntax::BinaryExpressionSyntax>()
                                      .left->getLastTokenPtr());
    }
    const auto* type = target ? target->as_if<ast::Type>() : nullptr;
    if (auto* value = target ? target->as_if<ast::ValueSymbol>() : nullptr)
        type = &value->getType();
    const auto* classType = type ? type->getCanonicalType().as_if<ast::ClassType>() : nullptr;
    return classType ? classType->getConstructor() : nullptr;
}

const ast::SubroutineSymbol* ShallowAnalysis::getArgumentSubroutine(
    const syntax::ArgumentListSyntax& arguments) const {
    if (!arguments.parent)
        return nullptr;
    if (auto* call = arguments.parent->as_if<syntax::InvocationExpressionSyntax>()) {
        auto* target = getSymbolAtToken(call->left->getLastTokenPtr());
        return target ? target->as_if<ast::SubroutineSymbol>() : nullptr;
    }
    if (auto* constructor = arguments.parent->as_if<syntax::NewClassExpressionSyntax>())
        return getConstructor(*constructor);
    return nullptr;
}

const ast::Scope* ShallowAnalysis::getAssignmentPatternTargetScope(
    const syntax::AssignmentPatternExpressionSyntax& pattern) const {
    return getScopeFromSym(getAssignmentPatternTargetSymbol(pattern));
}

std::optional<size_t> ShallowAnalysis::getAssignmentPatternArraySize(
    const syntax::AssignmentPatternExpressionSyntax& pattern) const {
    auto* symbol = getAssignmentPatternTargetSymbol(pattern);
    if (!symbol)
        return std::nullopt;
    auto* type = symbol->as_if<ast::Type>();
    if (auto* value = symbol->as_if<ast::ValueSymbol>())
        type = &value->getType();
    if (!type)
        return std::nullopt;
    auto& canonical = type->getCanonicalType();
    if (auto* packed = canonical.as_if<ast::PackedArrayType>())
        return packed->range.width();
    if (auto* unpacked = canonical.as_if<ast::FixedSizeUnpackedArrayType>())
        return unpacked->range.width();
    return std::nullopt;
}

const ast::Scope* ShallowAnalysis::getAssignmentPatternKeyScope(SourceLocation loc) const {
    return getAssignmentPatternScopeAt(loc, false);
}

const ast::Scope* ShallowAnalysis::getAssignmentPatternCompletionScope(SourceLocation loc) const {
    return getAssignmentPatternScopeAt(loc, true);
}

const ast::Scope* ShallowAnalysis::getAssignmentPatternScopeAt(SourceLocation loc,
                                                               bool allowIncompleteKey) const {
    auto* syntax = syntaxes.getSyntaxAt(loc);
    if (allowIncompleteKey) {
        auto* previous = syntaxes.getTokenBefore(loc);
        if (previous && previous->kind == parsing::TokenKind::Identifier &&
            previous->range().end() == loc) {
            if (auto* parent = syntaxes.getTokenParent(previous))
                syntax = parent;
        }
    }
    if (!syntax) {
        auto* previous = syntaxes.getTokenBefore(loc);
        syntax = syntaxes.getTokenParent(previous);
        if (!syntax)
            return nullptr;
    }

    const syntax::AssignmentPatternExpressionSyntax* expression = nullptr;
    const syntax::AssignmentPatternSyntax* pattern = nullptr;
    const syntax::SyntaxNode* child = syntax;
    bool isKey = false;
    bool isValue = false;

    for (auto* node = syntax; node; child = node, node = node->parent) {
        if (auto* item = node->as_if<syntax::AssignmentPatternItemSyntax>()) {
            isKey = child == item->key.get() || (child == item && loc <= item->colon.location());
            isValue = !isKey;
        }
        if (syntax::AssignmentPatternSyntax::isKind(node->kind))
            pattern = &node->as<syntax::AssignmentPatternSyntax>();
        if (auto* candidate = node->as_if<syntax::AssignmentPatternExpressionSyntax>()) {
            expression = candidate;
            break;
        }
    }

    if (!expression || !pattern || isValue)
        return nullptr;

    if (!isKey && allowIncompleteKey) {
        auto* previous = syntaxes.getTokenBefore(loc);
        isKey = previous && (previous->kind == parsing::TokenKind::ApostropheOpenBrace ||
                             previous->kind == parsing::TokenKind::OpenBrace ||
                             previous->kind == parsing::TokenKind::Comma);

        if (!isKey && pattern->kind == syntax::SyntaxKind::SimpleAssignmentPattern) {
            for (auto* node = syntax; node && node != pattern; node = node->parent) {
                if (node->parent.get() == pattern && syntax::ExpressionSyntax::isKind(node->kind)) {
                    isKey = true;
                    break;
                }
            }
        }
    }

    return isKey ? getAssignmentPatternTargetScope(*expression) : nullptr;
}

/// @brief Visitor that finds and stores a specific token and its syntax node at an offset
struct OffsetFinder {
    OffsetFinder(uint32_t targetOffset) : targetOffset(targetOffset) {}

    void visit(const syntax::SyntaxNode& node) {
        for (uint32_t i = 0; i < node.getChildCount(); i++) {
            auto child = node.childNode(i);
            if (child) {
                visit(*child);
            }
            else {
                auto token = const_cast<slang::syntax::SyntaxNode&>(node).childTokenPtr(i);
                if (token && token->location().offset() == targetOffset) {
                    foundSyntax = &node;
                    foundToken = token;
                    return;
                }
            }
        }
    }

    uint32_t targetOffset;
    const syntax::SyntaxNode* foundSyntax = nullptr;
    const parsing::Token* foundToken = nullptr;
};

const ShallowAnalysis::GenvarElaboration* ShallowAnalysis::getGenvarElaborationAtToken(
    const parsing::Token* declTok) const {
    if (!declTok)
        return nullptr;

    auto* syntax = syntaxes.getTokenParent(declTok);
    if (!syntax)
        return nullptr;

    while (syntax) {
        if (auto* loop = syntax->as_if<syntax::LoopGenerateSyntax>();
            loop && loop->identifier.valueText() == declTok->valueText())
            break;
        syntax = syntax->parent;
    }
    if (!syntax)
        return nullptr;

    auto& loop = syntax->as<syntax::LoopGenerateSyntax>();
    auto& elaboration = m_genvarElaborations[&loop];
    if (elaboration.initialized)
        return elaboration.source ? &elaboration : nullptr;
    elaboration.initialized = true;

    for (auto* scope : m_symbolIndexer.getScopesForSyntax(loop)) {
        auto* array = scope->asSymbol().as_if<ast::GenerateBlockArraySymbol>();
        if (!array)
            continue;

        auto* genvar = array->find(loop.identifier.valueText());
        if ((!genvar || genvar->kind != ast::SymbolKind::Genvar) && array->getParentScope())
            genvar = array->getParentScope()->find(loop.identifier.valueText());
        if (!genvar || genvar->kind != ast::SymbolKind::Genvar)
            continue;

        if (!elaboration.source)
            elaboration.source = &genvar->as<ast::GenvarSymbol>();

        for (auto* entry : array->entries) {
            auto* symbol = entry->find(loop.identifier.valueText());
            auto* parameter = symbol ? symbol->as_if<ast::ParameterSymbol>() : nullptr;
            if (parameter && parameter->isFromGenvar() &&
                std::ranges::find(elaboration.parameters, parameter) ==
                    elaboration.parameters.end()) {
                elaboration.parameters.push_back(parameter);
            }
        }
    }

    return elaboration.source ? &elaboration : nullptr;
}

std::span<const ast::ParameterSymbol* const> ShallowAnalysis::getGenvarIterationParametersAtToken(
    const parsing::Token* declTok) const {
    auto* elaboration = getGenvarElaborationAtToken(declTok);
    if (!elaboration)
        return {};
    return {elaboration->parameters.data(), elaboration->parameters.size()};
}

slang::SmallVector<const ast::Symbol*, 2> ShallowAnalysis::getSymbolsAtToken(
    const parsing::Token* declTok) const {
    slang::SmallVector<const ast::Symbol*, 2> symbols;
    auto addSymbol = [&](const ast::Symbol* symbol) {
        auto addOne = [&](const ast::Symbol* candidate) {
            if (!candidate)
                return;

            if (candidate->kind == ast::SymbolKind::Genvar) {
                if (auto* elaboration = getGenvarElaborationAtToken(declTok))
                    candidate = elaboration->source;
            }

            if (candidate->kind == ast::SymbolKind::Subroutine)
                for (auto body : m_shallowCompilation->getBodyQueryRoots())
                    if (candidate->getParentScope() == body->getParentScope() &&
                        candidate->name == body->name)
                        candidate = body;

            if (std::ranges::find(symbols, candidate) == symbols.end())
                symbols.push_back(candidate);
        };

        if (!symbol)
            return;

        switch (symbol->kind) {
            case ast::SymbolKind::InstanceBody:
                addOne(&symbol->as<ast::InstanceBodySymbol>().getDefinition());
                break;
            case ast::SymbolKind::Port: {
                // The internal symbol carries the declared type and is the symbol used by
                // references inside the instance.
                auto& port = symbol->as<ast::PortSymbol>();
                addOne(port.internalSymbol ? port.internalSymbol : symbol);
                break;
            }
            case ast::SymbolKind::ModportPort: {
                // A named modport port has both an underlying typed symbol and a directional
                // declaration in the modport.
                auto& port = symbol->as<ast::ModportPortSymbol>();
                addOne(symbol);
                addOne(port.internalSymbol);
                break;
            }
            case ast::SymbolKind::MethodPrototype: {
                auto& prototype = symbol->as<ast::MethodPrototypeSymbol>();
                addOne(symbol);
                if (symbol->getSyntax() &&
                    symbol->getSyntax()->kind == syntax::SyntaxKind::ModportSubroutinePort) {
                    addOne(prototype.getSubroutine());
                }
                break;
            }
            default:
                addOne(symbol);
                break;
        }
    };

    if (!declTok) {
        return symbols;
    }

    auto syntax = syntaxes.getTokenParent(declTok);
    // Note: SuperHandle nodes can cause issues in symbol lookup
    if (!syntax || syntax->kind == syntax::SyntaxKind::SuperHandle) {
        return symbols;
    }

    if (auto* named = syntax->as_if<syntax::NamedArgumentSyntax>();
        named && *declTok == named->name && named->parent) {
        if (auto* arguments = named->parent->as_if<syntax::ArgumentListSyntax>()) {
            if (auto* method = getArgumentSubroutine(*arguments)) {
                auto formals = method->getArguments();
                auto found = std::ranges::find(formals, named->name.valueText(),
                                               [](const auto* formal) { return formal->name; });
                if (found != formals.end())
                    addSymbol(*found);
            }
        }
        return symbols;
    }
    if (declTok->kind == parsing::TokenKind::NewKeyword &&
        syntax->kind == syntax::SyntaxKind::ConstructorName) {
        auto* parent = syntax->parent.get();
        if (parent && parent->kind == syntax::SyntaxKind::ScopedName)
            parent = parent->parent.get();
        if (auto* constructor = parent ? parent->as_if<syntax::NewClassExpressionSyntax>()
                                       : nullptr) {
            addSymbol(getConstructor(*constructor));
            return symbols;
        }
    }

    if (auto* name = syntax->as_if<syntax::IdentifierNameSyntax>();
        name && name->identifier == *declTok && name->parent) {
        auto* pointSyntax = name->parent->as_if<syntax::CoverpointSyntax>();
        auto* crossSyntax = name->parent->as_if<syntax::CoverCrossSyntax>();
        const bool sampled = pointSyntax && pointSyntax->expr == name;
        const bool crossed = crossSyntax && std::ranges::find(crossSyntax->items, name) !=
                                               crossSyntax->items.end();
        if (sampled || crossed) {
            auto addSampledSymbol = [&](const ast::CoverpointSymbol& point) {
                if (const auto* expr = point.declaredType.getInitializer())
                    addSymbol(expr->getSymbolReference());
            };
            for (auto* scope :
                 m_symbolIndexer.getScopesForSyntax(*name->parent, getCompilation().get())) {
                const auto& owner = scope->asSymbol();
                if (owner.getSyntax() != name->parent.get())
                    continue;
                if (auto* point = owner.as_if<ast::CoverpointSymbol>()) {
                    addSampledSymbol(*point);
                }
                else if (auto* cross = owner.as_if<ast::CoverCrossSymbol>()) {
                    const auto* target = cross->getParentScope()->find(declTok->valueText());
                    const auto* point = target ? target->as_if<ast::CoverpointSymbol>() : nullptr;
                    if (point && !point->getSyntax() &&
                        point->declaredType.getInitializerSyntax() == name) {
                        // The same token introduces the coverpoint and references its source.
                        addSampledSymbol(*point);
                    }
                    else {
                        addSymbol(target);
                    }
                }
            }
            return symbols;
        }
    }

    auto* virtualType = syntax->as_if<syntax::VirtualInterfaceTypeSyntax>();
    const bool interfaceName =
        virtualType && (*declTok == virtualType->name || *declTok == virtualType->virtualKeyword ||
                        *declTok == virtualType->interfaceKeyword);
    if (!virtualType && syntax->parent) {
        auto* parent = syntax->parent.get();
        if (auto* modport = syntax->as_if<syntax::DotMemberClauseSyntax>();
            modport && *declTok == modport->member) {
            virtualType = parent->as_if<syntax::VirtualInterfaceTypeSyntax>();
        }
        else if (auto* parameter = syntax->as_if<syntax::NamedParamAssignmentSyntax>();
                 parameter && *declTok == parameter->name && parent->parent) {
            virtualType = parent->parent->as_if<syntax::VirtualInterfaceTypeSyntax>();
        }
    }
    if (virtualType && (interfaceName || syntax != virtualType)) {
        auto compilation = getCompilation();
        auto scopes = m_symbolIndexer.getScopesForSyntax(*virtualType, compilation.get());
        if (scopes.empty())
            scopes.push_back(&compilation->getRoot().as<ast::Scope>());
        for (auto* scope : scopes) {
            auto resolved = compilation->tryGetDefinition(virtualType->name.valueText(), *scope);
            auto* def = resolved.definition ? resolved.definition->as_if<ast::DefinitionSymbol>()
                                            : nullptr;
            if (!def || def->definitionKind != ast::DefinitionKind::Interface)
                continue;
            if (interfaceName) {
                addSymbol(def);
                continue;
            }
            // Only the declaration is needed here, independent of parameter overrides
            // on the particular virtual interface value.
            auto [it, inserted] = m_interfaceFallbackScopes.try_emplace(def, nullptr);
            if (inserted)
                it->second = &ast::InstanceSymbol::createDefault(*compilation, *def).body;
            auto* member = it->second->find(declTok->valueText());
            if (member && (syntax->kind == syntax::SyntaxKind::DotMemberClause
                               ? member->kind == ast::SymbolKind::Modport
                               : member->kind == ast::SymbolKind::Parameter ||
                                     member->kind == ast::SymbolKind::TypeParameter)) {
                addSymbol(member);
            }
        }
        return symbols;
    }

    // Handle macro args
    std::shared_ptr<syntax::SyntaxTree> tokTree; // syntax needs to live for this function
    if (syntax->kind == syntax::SyntaxKind::MacroActualArgument) {
        // parse the token list, and use those name syntaxes for lookups
        // TODO: be more precise; handle args that produce lhs ids
        // they may not refer to
        // anything, like if being used to make a lhs id name.

        auto& macroArgSyntax = syntax->as<syntax::MacroActualArgumentSyntax>();

        auto firstToken = macroArgSyntax.getFirstToken();
        auto lastToken = macroArgSyntax.getLastToken();
        size_t startOffset = firstToken.location().offset();
        size_t endOffset = lastToken.location().offset() + lastToken.rawText().size();
        auto macroArgText = m_sourceManager.getSourceText(SourceRange{
            SourceLocation(m_buffer, startOffset), SourceLocation(m_buffer, endOffset)});

        // These will overwrite the same assigned source, but it's ok since they are temporary,
        // and the source manager should be thread safe (for when we do threaded async)
        tokTree = syntax::SyntaxTree::fromText(macroArgText, m_sourceManager);
        tokTree->root().parent = macroArgSyntax.parent;
        OffsetFinder visitor(declTok->location().offset() -
                             macroArgSyntax.getFirstToken().location().offset());
        visitor.visit(tokTree->root());
        if (visitor.foundSyntax && visitor.foundToken) {
            syntax = visitor.foundSyntax;
            declTok = visitor.foundToken;
        }
        else {
            ERROR("Failed to grab syntax/token pair for macro arg '{}'", declTok->rawText());
        }
        // set declTok to the new one. they should have the same raw text
    }
    else if (syntax->kind == syntax::SyntaxKind::PackageExportDeclaration ||
             syntax->kind == syntax::SyntaxKind::PackageImportItem) {
        auto pkg = getCompilation()->getPackage(syntax->getFirstToken().valueText());
        if (!pkg) {
            return symbols;
        }
        if (syntax->getFirstToken() == *declTok) {
            addSymbol(pkg);
        }
        else {
            addSymbol(pkg->find(declTok->valueText()));
        }
        return symbols;
    }
    else if (auto* patternScope = getAssignmentPatternKeyScope(declTok->location())) {
        auto* member = patternScope->find(declTok->valueText());
        if (member && ast::FieldSymbol::isKind(member->kind)) {
            addSymbol(member);
            return symbols;
        }
    }
    else if (auto indexed = m_symbolIndexer.getSymbols(declTok); !indexed.empty()) {
        if (syntax->kind == syntax::SyntaxKind::NamedPortConnection &&
            !syntax->as<syntax::NamedPortConnectionSyntax>().openParen) {
            if (indexed.size() > 1) {
                symbols.append(indexed.begin(), indexed.end());
            }
            else {
                for (auto* scope : m_symbolIndexer.getScopesForSyntax(*syntax))
                    addSymbol(scope->lookupName(declTok->valueText()));
                addSymbol(indexed.front());
            }
            return symbols;
        }

        // Keep the selected facade kind while retaining distinct elaborations of that kind.
        auto legacyKind = indexed.back()->kind;
        for (auto* symbol : indexed) {
            if (symbol->kind == legacyKind)
                addSymbol(symbol);
        }
        return symbols;
    }

    auto recoverMembers = [&](const syntax::SyntaxNode& left, std::string_view name) {
        auto leftToken = syntaxes.getTokenAt(left.getLastToken().location());
        for (auto* receiver : getSymbolsAtToken(leftToken)) {
            if (auto* receiverScope = getScopeFromSym(receiver))
                addSymbol(receiverScope->find(name));
        }
    };

    if (syntax->kind == syntax::SyntaxKind::MemberAccessExpression) {
        auto& access = syntax->as<syntax::MemberAccessExpressionSyntax>();
        if (access.name == *declTok) {
            recoverMembers(*access.left, access.name.valueText());
            if (!symbols.empty())
                return symbols;
        }
    }
    else if (syntax->kind == syntax::SyntaxKind::IdentifierName && syntax->parent) {
        auto scoped = syntax->parent->as_if<syntax::ScopedNameSyntax>();
        if (scoped && scoped->right == syntax &&
            scoped->separator.kind == parsing::TokenKind::Dot) {
            recoverMembers(*scoped->left, declTok->valueText());
            if (!symbols.empty())
                return symbols;
        }
    }

    auto* iteratorScope = getArrayIteratorScope(*syntax, declTok->location());
    auto scopes = iteratorScope
                      ? SmallVector<const ast::Scope*, 2>{iteratorScope}
                      : m_symbolIndexer.getScopesForSyntax(*syntax, getCompilation().get());

    if (syntax->kind == syntax::SyntaxKind::LoopGenerate &&
        syntax->as<syntax::LoopGenerateSyntax>().identifier == *declTok) {
        if (auto* elaboration = getGenvarElaborationAtToken(declTok))
            addSymbol(elaboration->source);
        if (!symbols.empty())
            return symbols;
    }

    if (scopes.empty()) {
        INFO("No scope found for syntax {}, using root scope", syntax->toString());
        scopes.push_back(&getCompilation()->getRoot().as<ast::Scope>());
    }

    auto resolveInScope = [&](const ast::Scope* scope) -> const ast::Symbol* {
        // Perform name lookup; this should be most gotos.
        auto nameSyntax = findNameSyntax(*syntax);
        if (!nameSyntax) {
            if (declTok->kind != parsing::TokenKind::Identifier ||
                syntax->kind == syntax::SyntaxKind::AttributeSpec) {
                return nullptr;
            }
            if (syntax->kind == syntax::SyntaxKind::DotMemberClause)
                return handleInterfacePortHeader(declTok, syntax, scope);
            if (auto def = getCompilation()->tryGetDefinition(declTok->valueText(), *scope);
                def.definition) {
                return def.definition;
            }
            return getCompilation()->getPackage(declTok->valueText());
        }

        auto scopedName = nameSyntax->as_if<slang::syntax::ScopedNameSyntax>();
        if (scopedName && scopedName->separator == *declTok) {
            return nullptr;
        }

        ast::ASTContext context(*scope, ast::LookupLocation::max);
        ast::LookupResult result;
        auto* call = nameSyntax->parent->as_if<syntax::InvocationExpressionSyntax>();
        auto flags = call && call->left == nameSyntax && call->arguments
                         ? ast::LookupFlags::AllowDeclaredAfter |
                               ast::LookupFlags::AlwaysAllowUpward
                         : bitmask<ast::LookupFlags>{};
        ast::Lookup::name(*nameSyntax, context,
                          flags | ast::LookupFlags::AllowDefaultGenericClassScope, result);
        if (result.found) {
            if (isOverSelector(declTok, result)) {
                const slang::ast::Symbol* cur = result.found;
                size_t remainingInterfaceDimensions = 0;
                bool hasInterfaceDimensions = false;

                auto loadInterfaceDimensions = [&] {
                    if (hasInterfaceDimensions)
                        return true;

                    auto portSyntax = cur->getSyntax();
                    auto declarator = portSyntax ? portSyntax->as_if<syntax::DeclaratorSyntax>()
                                                 : nullptr;
                    if (!declarator)
                        return false;

                    remainingInterfaceDimensions = declarator->dimensions.size();
                    hasInterfaceDimensions = true;
                    return true;
                };

                // Proper selector resolution is in
                // Expression::bindLookupResult, however that modifies the compilation at the
                // moment
                for (auto& sel : result.selectors) {
                    if (auto member = std::get_if<ast::LookupResult::MemberSelector>(&sel)) {
                        if (ast::InterfacePortSymbol::isKind(cur->kind) &&
                            (!loadInterfaceDimensions() || remainingInterfaceDimensions != 0)) {
                            return nullptr;
                        }

                        const ast::Scope* scope = getScopeFromSym(cur);
                        if (!scope) {
                            INFO("No scope found for sym {} : {}", cur->getHierarchicalPath(),
                                 toString(cur->kind));
                            return nullptr;
                        }
                        cur = scope->find(member->name);
                        hasInterfaceDimensions = false;

                        if (member->nameRange == declTok->range()) {
                            return cur;
                        }
                    }
                    else {
                        if (ast::InterfacePortSymbol::isKind(cur->kind)) {
                            // Preserve the port while consuming unevaluated interface dimensions.
                            auto* select = std::get<const syntax::ElementSelectSyntax*>(sel);
                            if (!loadInterfaceDimensions() || remainingInterfaceDimensions == 0 ||
                                !select->selector ||
                                select->selector->kind != syntax::SyntaxKind::BitSelect) {
                                return nullptr;
                            }
                            remainingInterfaceDimensions--;
                            continue;
                        }

                        const ast::Type* type = nullptr;
                        if (cur->isType()) {
                            type = &cur->as<ast::Type>();
                        }
                        else if (cur->isValue()) {
                            type = &cur->as<ast::ValueSymbol>().getType();
                        }

                        if (!type)
                            return nullptr;
                        auto* shape = &type->getCanonicalType();
                        if (auto* error = shape->as_if<ast::ErrorType>()) {
                            auto* select = std::get<const syntax::ElementSelectSyntax*>(sel);
                            if (!select->selector ||
                                select->selector->kind != syntax::SyntaxKind::BitSelect ||
                                !error->queryArrayShape)
                                return nullptr;
                            shape = error->queryArrayShape;
                        }
                        cur = shape->getArrayElementType();
                        if (!cur)
                            return nullptr;
                        hasInterfaceDimensions = false;
                    }
                    if (!cur) {
                        WARN("No members found in scope {}",
                             scope->asSymbol().getHierarchicalPath());
                        return nullptr;
                    }
                }
                if (hasInterfaceDimensions && remainingInterfaceDimensions != 0)
                    return nullptr;
                return cur;
            }
            // with IdentifierSelectNameSyntax (instance arrays) result.found will be the final
            // element, when we may want the array. In the case of the selectors being the token, we
            // do want the element for completions
            if (syntax->kind == syntax::SyntaxKind::IdentifierSelectName &&
                (result.found->kind == slang::ast::SymbolKind::Instance ||
                 result.found->kind == slang::ast::SymbolKind::GenerateBlock)) {
                auto& idSelect = syntax->as<syntax::IdentifierSelectNameSyntax>();
                if (idSelect.identifier == *declTok) {
                    return result.path.at(result.path.size() - 1 - idSelect.selectors.size())
                        .symbol.get();
                }
            }
            return result.found;
        }

        // Try scoped name lookup with the same flags
        if (auto scopedResult = handleScopedNameLookup(nameSyntax, context)) {
            return scopedResult;
        }

        // An interface array can have no elaborated children if a declaration
        // bound is unknown. Recover the element's interface specialization for
        // member queries without adding a child to the design hierarchy.
        if (auto* selected = nameSyntax->as_if<syntax::IdentifierSelectNameSyntax>();
            selected && !result.path.empty()) {
            auto* array = result.path.back().symbol->as_if<ast::InstanceArraySymbol>();
            auto* inst = array && array->getSyntax()
                             ? array->getSyntax()->as_if<syntax::HierarchicalInstanceSyntax>()
                             : nullptr;
            auto* declaration = inst && inst->parent
                                    ? inst->parent->as_if<syntax::HierarchyInstantiationSyntax>()
                                    : nullptr;
            if (!declaration || !array->elements.empty())
                return nullptr;
            if (*declTok == selected->identifier)
                return result.path.front().symbol.get();
            auto& dimensions = inst->decl->dimensions;
            if (selected->selectors.size() != dimensions.size() ||
                declTok->location() != selected->getLastToken().location())
                return nullptr;

            auto* parent = array->getParentScope();
            auto& compilation = parent->getCompilation();
            auto def = compilation.tryGetDefinition(declaration->type.valueText(), *parent);
            if (!def.definition || def.definition->as<ast::DefinitionSymbol>().definitionKind !=
                                       ast::DefinitionKind::Interface)
                return nullptr;

            ast::ASTContext dimensionContext(*parent, ast::LookupLocation::before(*array));
            bool unknown = false;
            for (size_t i = 0; i < dimensions.size(); ++i) {
                auto* selector = selected->selectors[i]->selector;
                auto* bit = selector ? selector->as_if<syntax::BitSelectSyntax>() : nullptr;
                if (!bit || bit->expr->getFirstToken().isMissing())
                    return nullptr;
                auto dim = dimensionContext.evalDimension(*dimensions[i], true, false);
                if (!dim.isRange()) {
                    unknown = true;
                    continue;
                }
                auto index = context.evalInteger(*bit->expr);
                if (!index || !dim.range.containsPoint(*index))
                    return nullptr;
            }
            if (!unknown)
                return nullptr;

            if (auto it = m_interfaceArrayQueryElements.find(array);
                it != m_interfaceArrayQueryElements.end())
                return it->second;
            auto& element = ast::InstanceSymbol::createVirtual(
                dimensionContext, array->location, def.definition->as<ast::DefinitionSymbol>(),
                declaration->parameters);
            m_interfaceArrayQueryElements.emplace(array, &element);
            return &element;
        }

        if (declTok->kind != parsing::TokenKind::Identifier ||
            syntax->kind == syntax::SyntaxKind::AttributeSpec) {
            return nullptr;
        }

        if (syntax->kind == syntax::SyntaxKind::DotMemberClause) {
            return handleInterfacePortHeader(declTok, syntax, scope);
        }
        // Try getting a definition as a last resort.
        auto def = getCompilation()->tryGetDefinition(declTok->valueText(), *scope);
        if (def.definition) {
            return def.definition;
        }

        return getCompilation()->getPackage(declTok->valueText());
    };

    for (auto* scope : scopes)
        addSymbol(resolveInScope(scope));
    return symbols;
}

const ast::Symbol* ShallowAnalysis::getSymbolAtToken(const parsing::Token* declTok) const {
    auto symbols = getSymbolsAtToken(declTok);
    if (declTok) {
        auto* syntaxNode = syntaxes.getTokenParent(declTok);
        if (syntaxNode && syntaxNode->kind == syntax::SyntaxKind::NamedPortConnection &&
            !syntaxNode->as<syntax::NamedPortConnectionSyntax>().openParen) {
            if (symbols.size() > 1)
                return symbols[1];
            return symbols.empty() ? nullptr : symbols.front();
        }
    }
    if (auto it = std::ranges::find_if(symbols,
                                       [](const ast::Symbol* symbol) {
                                           return symbol->kind == ast::SymbolKind::ModportPort;
                                       });
        it != symbols.end()) {
        return *it;
    }
    return symbols.empty() ? nullptr : symbols.back();
}

const ast::Symbol* ShallowAnalysis::getDefinition(std::string_view name) const {
    auto def = getCompilation()->tryGetDefinition(name, getCompilation()->getRoot());
    return def.definition;
}

const ast::Symbol* ShallowAnalysis::getSymbolAt(SourceLocation loc) const {
    auto node = syntaxes.getWordTokenAt(loc);
    if (!node) {
        return nullptr;
    }
    return getSymbolAtToken(node);
}

const ast::Expression* ShallowAnalysis::getMemberReceiver(const parsing::Token& dot,
                                                         bool macroOnly) const {
    auto* parent = syntaxes.getTokenParent(&dot);
    if (!parent)
        return nullptr;
    const syntax::ExpressionSyntax* receiver = nullptr;
    if (auto* scoped = parent->as_if<syntax::ScopedNameSyntax>())
        receiver = scoped->left;
    else if (auto* member = parent->as_if<syntax::MemberAccessExpressionSyntax>())
        receiver = member->left;
    if (!receiver || (macroOnly &&
                      !m_sourceManager.isMacroLoc(receiver->getLastToken().location())))
        return nullptr;

    if (auto it = m_memberReceivers.find(&dot); it != m_memberReceivers.end())
        return it->second;
    auto* scope = getScopeAt(dot.location());
    if (!scope)
        return nullptr;
    auto& expression = ast::Expression::bind(*receiver,
                                             ast::ASTContext(*scope, ast::LookupLocation::max));
    return m_memberReceivers.emplace(&dot, &expression).first->second;
}

const ast::Type* ShallowAnalysis::getMemberReceiverType(const parsing::Token& dot,
                                                       bool macroOnly) const {
    const auto* receiver = getMemberReceiver(dot, macroOnly);
    return receiver ? receiver->type.get() : nullptr;
}

bool ShallowAnalysis::isArrayIteratorReceiver(const parsing::Token& dot) const {
    const auto* token = syntaxes.getTokenBefore(dot.location());
    if (!token || token->kind != parsing::TokenKind::Identifier)
        return false;
    for (auto* node = syntaxes.getTokenParent(&dot); node; node = node->parent) {
        if (syntax::StatementSyntax::isKind(node->kind) || syntax::MemberSyntax::isKind(node->kind))
            break;
        const auto* clause = node->as_if<syntax::ParenExpressionListSyntax>();
        const auto* call = clause && node->parent
                               ? node->parent->as_if<syntax::ArrayOrRandomizeMethodExpressionSyntax>()
                               : nullptr;
        if (!call || call->args != clause)
            continue;
        const auto* invocation = call->method->as_if<syntax::InvocationExpressionSyntax>();
        const auto& method = invocation ? *invocation->left : *call->method;
        auto iteratorName = "item"sv;
        if (invocation && invocation->arguments && !invocation->arguments->parameters.empty()) {
            const auto* arg = invocation->arguments->parameters[0]->as_if<syntax::OrderedArgumentSyntax>();
            if (!arg || arg->expr->getFirstToken().kind != parsing::TokenKind::Identifier ||
                arg->expr->getFirstToken() != arg->expr->getLastToken())
                return false;
            iteratorName = arg->expr->getFirstToken().valueText();
        }
        if (token->valueText() != iteratorName)
            return false;
        const auto methodToken = method.getLastToken();
        const auto* separator = syntaxes.getTokenBefore(methodToken.location());
        if (!separator || separator->kind != parsing::TokenKind::Dot)
            return false;
        const auto* type = getMemberReceiverType(*separator, false);
        if (!type)
            return false;
        const auto* builtin = getCompilation()->getSystemMethod(type->getCanonicalType().kind,
                                                                methodToken.valueText());
        return builtin && builtin->withClauseMode == ast::SystemSubroutine::WithClauseMode::Iterator;
    }
    return false;
}

const SystemTaskDoc* ShallowAnalysis::getBuiltinCallDoc(const parsing::Token& name) const {
    const auto* parent = syntaxes.getTokenParent(&name);
    if (name.kind == parsing::TokenKind::SystemIdentifier) {
        if (parent && parent->kind == syntax::SyntaxKind::SystemTimingCheck)
            return getTimingCheckDoc(name.valueText());
        auto known = name.systemName();
        return getCompilation()->getSystemSubroutine(known) ? getSystemTaskDoc(known) : nullptr;
    }

    const auto* separator = syntaxes.getTokenBefore(name.location());
    if (!separator)
        return nullptr;
    if (separator->kind == parsing::TokenKind::DoubleColon &&
        name.valueText() == "randomize") {
        const auto* qualifier = syntaxes.getTokenBefore(separator->location());
        if (qualifier && qualifier->valueText() == "std")
            return getSystemTaskDoc(parsing::KnownSystemName::Randomize);
    }
    if (separator->kind != parsing::TokenKind::Dot)
        return nullptr;

    const auto methodName = name.valueText();
    const auto* receiverToken = syntaxes.getTokenBefore(separator->location());
    const auto* receiverSymbol = [&]() {
        return receiverToken && (methodName == "constraint_mode" || methodName == "index")
                   ? getSymbolAtToken(receiverToken)
                   : nullptr;
    }();
    auto kind = ast::SymbolKind::Unknown;
    if (receiverSymbol && (receiverSymbol->kind == ast::SymbolKind::ConstraintBlock ||
                           receiverSymbol->kind == ast::SymbolKind::Iterator)) {
        kind = receiverSymbol->kind;
    }
    else if (methodName == "index" && !receiverSymbol && isArrayIteratorReceiver(*separator)) {
        kind = ast::SymbolKind::Iterator;
    }
    else if (const auto* receiver = getMemberReceiver(*separator, false)) {
        kind = receiver->type->getCanonicalType().kind;
        if (methodName == "rand_mode") {
            if (const auto* symbol = receiver->getSymbolReference();
                symbol && symbol->getRandMode() != ast::RandMode::None)
                kind = ast::SymbolKind::ClassProperty;
        }
    }
    const auto* method = getCompilation()->getSystemMethod(kind, methodName);
    return method ? getSystemMethodDoc(method->knownNameId, kind) : nullptr;
}

const ast::Scope* ShallowAnalysis::getArrayIteratorScope(const syntax::SyntaxNode& syntax,
                                                         SourceLocation loc) const {
    const syntax::ArrayOrRandomizeMethodExpressionSyntax* outer = nullptr;
    for (auto* node = &syntax; node; node = node->parent) {
        if (auto* call = node->as_if<syntax::ArrayOrRandomizeMethodExpressionSyntax>();
            call && call->args) {
            outer = call;
        }
        if (syntax::StatementSyntax::isKind(node->kind) || syntax::MemberSyntax::isKind(node->kind))
            break;
    }
    if (!outer || !outer->parent)
        return nullptr;

    auto cached = m_arrayIteratorScopes.find(outer);
    if (cached == m_arrayIteratorScopes.end()) {
        std::vector<ArrayIteratorScope> entries;
        auto compilation = getCompilation();
        auto scopes = m_symbolIndexer.getScopesForSyntax(*outer->parent, compilation.get());
        if (!scopes.empty() && &scopes.back()->getCompilation() == compilation.get()) {
            const ast::Scope* current = scopes.back();
            auto& expression =
                ast::Expression::bind(*outer, ast::ASTContext(*current, ast::LookupLocation::max));
            auto collect = ast::makeVisitor([&](auto& visitor, const ast::CallExpression& call) {
                if (!call.isSystemCall()) {
                    visitor.visitDefault(call);
                    return;
                }
                auto [body,
                      variable] = std::get<ast::CallExpression::SystemCallInfo>(call.subroutine)
                                      .getIteratorInfo();
                auto* iterator = variable ? variable->as_if<ast::IteratorSymbol>() : nullptr;
                if (!body || !iterator) {
                    visitor.visitDefault(call);
                    return;
                }
                for (auto* argument : call.arguments())
                    argument->visit(visitor);
                auto& scope = *compilation->emplace<ast::StatementBlockSymbol>(
                    *compilation, "", SourceLocation::NoLocation,
                    ast::StatementBlockKind::Sequential, ast::VariableLifetime::Automatic);
                scope.setParent(*current, ast::LookupLocation::max.getIndex());
                auto& local = *compilation->emplace<ast::IteratorSymbol>(
                    iterator->name, iterator->location, iterator->arrayType, iterator->getType());
                if (iterator->location.valid()) {
                    auto* token = syntaxes.getTokenAt(iterator->location);
                    if (auto* declaration = syntaxes.getTokenParent(token))
                        local.setSyntax(*declaration);
                }
                scope.addMember(local);
                entries.push_back({body->sourceRange, &scope, iterator->location});
                auto* parent = std::exchange(current, &scope);
                body->visit(visitor);
                current = parent;
            });
            expression.visit(collect);
        }
        cached = m_arrayIteratorScopes.emplace(outer, std::move(entries)).first;
    }
    for (auto& entry : std::views::reverse(cached->second)) {
        if (loc == entry.declaration ||
            (entry.expression.start().buffer() == loc.buffer() && entry.expression.start() <= loc &&
             loc <= entry.expression.end()))
            return entry.scope;
    }
    return nullptr;
}

const ast::Scope* ShallowAnalysis::getScopeAt(SourceLocation loc) const {
    auto syntax = syntaxes.getSyntaxAt(loc);
    if (!syntax) {
        return nullptr;
    }
    if (auto* iteratorScope = getArrayIteratorScope(*syntax, loc))
        return iteratorScope;
    auto scopes = m_symbolIndexer.getScopesForSyntax(*syntax, getCompilation().get());
    return scopes.empty() ? nullptr : scopes.back();
}

std::vector<lsp::InlayHint> ShallowAnalysis::getInlayHints(lsp::Range range,
                                                           const Config::InlayHints& config,
                                                           const lsp::RequestContext& ctx) {
    // query inlay hints within range
    InlayHintCollector collector(*this, range, config, ctx);
    collector.collectHints();
    return collector.result;
}

void ShallowAnalysis::addLocalReferences(std::vector<lsp::Location>& references,
                                         SourceLocation targetLocation, std::string_view targetName,
                                         const lsp::RequestContext& ctx) const {
    // Get the token and symbol at the target location (may be in a different buffer)

    auto it = syntaxes.collected.begin();
    auto end = syntaxes.collected.end();

    const ast::Symbol* targetSymbol = nullptr;
    // First loop: find the target symbol by matching the token location
    for (; it != end; ++it) {
        ctx.checkpoint("during local reference token scan");
        const auto* token = *it;
        if (token->valueText() != targetName) {
            continue;
        }

        // Check if this is the token at the target location
        auto tokenSymbols = getSymbolsAtToken(token);
        auto targetIt = std::ranges::find_if(tokenSymbols, [&](const ast::Symbol* symbol) {
            return sameDeclarationLocation(symbol->location, targetLocation, m_sourceManager);
        });
        if (targetIt != tokenSymbols.end()) {
            targetSymbol = *targetIt;
            break;
        }
    }

    if (!targetSymbol) {
        return;
    }

    // Second loop: continue from where we left off to find all references
    auto path = m_sourceManager.getFullPath(m_buffer);
    for (; it != end; ++it) {
        ctx.checkpoint("during local reference token scan");
        const auto* token = *it;
        if (token->valueText() != targetName) {
            continue;
        }

        auto tokenSymbols = getSymbolsAtToken(token);
        if (std::ranges::none_of(tokenSymbols, [&](const ast::Symbol* symbol) {
                return symbolsMatch(symbol, targetSymbol);
            })) {
            continue;
        }

        references.push_back(lsp::Location{
            .uri = URI::fromFile(path),
            .range = toRange(token->range(), m_sourceManager),
        });
    }
}

BufferID ShallowAnalysis::getIncludeTarget(const syntax::IncludeDirectiveSyntax& directive,
                                           const lsp::RequestContext& ctx) const {
    if (!m_includeTargets) {
        IncludeTargets targets;
        for (const auto& inc : getSyntaxTree()->getIncludeDirectives()) {
            ctx.checkpoint("index document include targets");
            auto site = inc.syntax->directive.location();
            if (site.buffer() == m_buffer)
                targets.byDirective.emplace(site, inc.buffer.id);
        }
        m_includeTargets.emplace(std::move(targets));
    }
    auto& targets = *m_includeTargets;
    auto it = targets.byDirective.find(directive.directive.location());
    if (it == targets.byDirective.end())
        return {};
    if (!it->second.valid() && !targets.checkedSkipped) {
        // A guard can skip entering a header. Its existing buffer still identifies
        // the exact include occurrence, including the active library and search path.
        for (auto id : m_sourceManager.getAllBuffers()) {
            ctx.checkpoint("resolve skipped include targets");
            auto site = m_sourceManager.getIncludedFrom(id);
            if (site.buffer() == m_buffer) {
                auto match = targets.byDirective.find(site);
                if (match != targets.byDirective.end() && !match->second.valid())
                    match->second = id;
            }
        }
        targets.checkedSkipped = true;
    }
    return it->second;
}

std::vector<lsp::DocumentLink> ShallowAnalysis::getDocLinks(const lsp::RequestContext& ctx) const {
    std::vector<lsp::DocumentLink> links;
    for (auto& inc : m_shallowCompilation->getSyntaxTree()->getIncludeDirectives()) {
        ctx.checkpoint("during document link collection");
        if (!inc.buffer || inc.syntax->fileName.location().buffer() != m_buffer) {
            continue;
        }
        links.push_back(lsp::DocumentLink{
            .range = toRange(inc.syntax->fileName.range(), m_sourceManager),
            .target = URI::fromFile(m_sourceManager.getFullPath(inc.buffer.id)),
        });
    }
    ctx.checkpoint("before publishing document links");
    return links;
}

markup::Paragraph ShallowAnalysis::getDebugHover(const SourceLocation& loc) const {
    markup::Paragraph para;
    auto tok = syntaxes.getTokenAt(loc);
    // Token info header
    if (tok) {
        para.appendBold("Token:").appendCode(toString(tok->kind)).newLine();
    }

    // Walk up the syntax tree
    auto node = syntaxes.getSyntaxAt(loc);
    for (auto nodePtr = node; nodePtr; nodePtr = nodePtr->parent) {
        // In case of bad memory
        if (nodePtr->kind > syntax::SyntaxKind::XorAssignmentExpression) {
            break;
        }

        auto kindStr = toString(nodePtr->kind);
        if (kindStr.empty()) {
            para.appendText("Unknown syntax kind");
            break;
        }

        // Show syntax kind
        para.appendBold(kindStr).appendText(": ");

        // Show source text preview
        auto range = nodePtr->sourceRange();
        if (range != SourceRange::NoLocation) {
            auto svText = nodePtr->toString();
            if (svText.size() > 40) {
                svText = svText.substr(0, 18) + "..." + svText.substr(svText.size() - 18);
            }
            para.appendCode(svText);
        }
        else {
            para.appendText("(no source)");
        }
        para.newLine();

        // Check if we've reached a symbol
        auto sym = m_symbolIndexer.getSymbol(nodePtr);
        if (sym) {
            para.appendText("  - ")
                .appendText(toString(sym->kind))
                .appendText(" ")
                .appendCode(sym->name)
                .newLine()
                .newLine();
        }
    }

    return para;
}

} // namespace server
