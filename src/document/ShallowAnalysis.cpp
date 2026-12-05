//------------------------------------------------------------------------------
// ShallowAnalysis.cpp
// Implementation of document analysis class
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "document/ShallowAnalysis.h"

#include "ast/ServerCompilationAnalysis.h"
#include "SystemTaskDocs.h"
#include "slang/ast/SystemSubroutine.h"

#include "document/InlayHintCollector.h"
#include "lsp/LspTypes.h"
#include "util/Converters.h"
#include "util/Formatting.h"
#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <ranges>
#include <string_view>

#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/Patterns.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/MiscExpressions.h"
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
#include "slang/text/CharInfo.h"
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
    if (getReferenceDeclarationLocation(*a) == getReferenceDeclarationLocation(*b)) {
        return true;
    }
    return false;
}

static const ast::LocalAssertionVarSymbol* getAssertionLocal(const ast::Scope& scope,
                                                             std::string_view name,
                                                             SourceLocation location) {
    const auto& owner = scope.asSymbol();
    const auto inspect = [&](const auto& symbol, const auto& declaration)
        -> const ast::LocalAssertionVarSymbol* {
        if (declaration.semi.location().buffer() == location.buffer() &&
            location < declaration.semi.location())
            return nullptr;
        bool declared = std::ranges::any_of(declaration.variables, [&](const auto* variables) {
            return std::ranges::any_of(variables->declarators, [&](const auto* variable) {
                const auto& token = variable->name;
                return token.valueText() == name &&
                       (token.location().buffer() != location.buffer() ||
                        token.location() <= location);
            });
        });
        if (!declared)
            return nullptr;
        // Slang materializes these variables in the assertion instance, not in its Scope.
        const auto* instance = symbol.getDefaultInstance().template as_if<ast::AssertionInstanceExpression>();
        if (!instance)
            return nullptr;
        auto found = std::ranges::find(instance->localVars, name,
                                       [](const auto* local) { return local->name; });
        return found != instance->localVars.end() ? *found : nullptr;
    };
    if (auto* property = owner.as_if<ast::PropertySymbol>()) {
        if (auto* syntax = property->getSyntax())
            return inspect(*property, syntax->as<syntax::PropertyDeclarationSyntax>());
    }
    if (auto* sequence = owner.as_if<ast::SequenceSymbol>()) {
        if (auto* syntax = sequence->getSyntax())
            return inspect(*sequence, syntax->as<syntax::SequenceDeclarationSyntax>());
    }
    return nullptr;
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

    SmallVector<SourceLocation, 2> includeSites;
    for (auto loc = m_sourceManager.getIncludedFrom(buffer); loc;
         loc = m_sourceManager.getIncludedFrom(loc.buffer())) {
        m_symbolIndexer.enclosingBuffers.push_back(loc.buffer());
        includeSites.push_back(m_sourceManager.getFullyExpandedLoc(loc));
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
        if (!definition || m_symbolIndexer.getSymbol(definition->getSyntax()))
            continue;
        const auto declaration = m_sourceManager.getFullyExpandedLoc(definition->location);
        // A module can own the editor buffer through an include inside its body.
        // Its instance may be nested under a top in a different source buffer.
        if (declaration.buffer() == m_buffer || std::ranges::any_of(includeSites, [&](auto site) {
                return site.buffer() == declaration.buffer() && definition->getSyntax() &&
                       m_sourceManager.getFullyExpandedRange(definition->getSyntax()->sourceRange())
                           .contains(site);
            })) {
            unindexedDefinitions.push_back(definition);
        }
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

namespace {
const syntax::HierarchyInstantiationSyntax* getBindInstantiation(
    const syntax::SyntaxNode* occurrence) {
    const auto* hierarchy = occurrence && occurrence->parent
                                ? occurrence->parent->as_if<syntax::HierarchyInstantiationSyntax>()
                                : nullptr;
    if (hierarchy && hierarchy->parent && hierarchy->parent->kind == syntax::SyntaxKind::BindDirective)
        return hierarchy;
    return nullptr;
}

const ast::Symbol* getSourceNamedInstance(const ast::Symbol* symbol) {
    const auto* instance = symbol ? symbol->as_if<ast::InstanceSymbol>() : nullptr;
    const auto* scope = instance ? instance->getParentScope() : nullptr;
    // A top instance has no written instance name. Its hierarchy name comes from the definition.
    if (instance && !instance->getSyntax() && scope &&
        scope->asSymbol().kind == ast::SymbolKind::Root)
        return &instance->getDefinition();
    return symbol;
}

bool usesExternPortList(const ast::DefinitionSymbol& definition) {
    const auto* source = definition.getSyntax();
    const auto* declaration = source ? source->as_if<syntax::ModuleDeclarationSyntax>() : nullptr;
    const auto* ports = declaration ? declaration->header->ports : nullptr;
    return ports && ports->kind == syntax::SyntaxKind::WildcardPortList;
}
} // namespace

const std::vector<const ast::InstanceSymbol*>& ShallowAnalysis::getBoundInstances() const {
    if (m_boundInstances)
        return *m_boundInstances;

    std::vector<const ast::InstanceSymbol*> selected;
    const auto* active = m_shallowCompilation->getActiveDesign();
    auto& compilation = active ? active->getAnalysis().compilation : *getCompilation();
    if (std::ranges::none_of(compilation.getSyntaxTrees(), [](const auto& tree) {
            return tree->getMetadata().hasBindDirectives;
        })) {
        return m_boundInstances.emplace();
    }

    auto collect = [&](const ast::InstanceSymbol& instance) {
        if (instance.body.flags.has(ast::InstanceFlags::FromBind) &&
            !instance.body.flags.has(ast::InstanceFlags::Uninstantiated) &&
            getBindInstantiation(instance.getSyntax())) {
            selected.push_back(&instance);
        }
    };

    if (active && !active->getAnalysis().instances.empty()) {
        for (const auto& [_, instances] : active->getAnalysis().instances.moduleToInstances)
            for (auto* instance : instances)
                collect(*instance);
    }
    else {
        const instance_hierarchy::Traversal hierarchy{.deferLeafElaboration = false,
                                                     .skipInactiveGenerate = true};
        auto visit = [&](auto& self, const ast::Scope& scope) -> void {
            hierarchy.visitChildren(scope, [&](const ast::InstanceSymbol& instance) {
                if (!instance.body.flags.has(ast::InstanceFlags::Uninstantiated)) {
                    collect(instance);
                    self(self, instance.body);
                }
            });
        };
        visit(visit, getCompilation()->getRoot());
    }
    return m_boundInstances.emplace(std::move(selected));
}

std::optional<SymbolList> ShallowAnalysis::getBindSymbolsAtToken(
    const parsing::Token& token, const syntax::SyntaxNode& syntax) const {
    const syntax::HierarchicalInstanceSyntax* occurrence = nullptr;
    const syntax::HierarchyInstantiationSyntax* hierarchy = nullptr;
    for (const auto* node = &syntax; node; node = node->parent.get()) {
        if (auto* instance = node->as_if<syntax::HierarchicalInstanceSyntax>())
            occurrence = instance;
        if (auto* instantiation = node->as_if<syntax::HierarchyInstantiationSyntax>()) {
            if (instantiation->parent &&
                instantiation->parent->kind == syntax::SyntaxKind::BindDirective)
                hierarchy = instantiation;
            break;
        }
        if (syntax::MemberSyntax::isKind(node->kind))
            break;
    }
    if (!hierarchy)
        return std::nullopt;

    const auto* parameter = syntax.as_if<syntax::NamedParamAssignmentSyntax>();
    const auto* port = syntax.as_if<syntax::NamedPortConnectionSyntax>();
    const bool isParameterLabel = parameter && parameter->name == token;
    const bool isPortLabel = port && port->name == token;
    const auto* name = findNameSyntax(syntax);
    SymbolList result;
    auto add = [&](const ast::Symbol* symbol) {
        if (symbol && std::ranges::find(result, symbol) == result.end())
            result.push_back(symbol);
    };
    for (const auto* instance : getBoundInstances()) {
        auto* actual = instance->getSyntax();
        auto* actualHierarchy = getBindInstantiation(actual);
        if (!actualHierarchy)
            continue;
        if (actualHierarchy != hierarchy &&
            !sameDeclarationLocation(actualHierarchy->type.location(), hierarchy->type.location(),
                                     m_sourceManager))
            continue;
        if (occurrence && occurrence != actual &&
            !sameDeclarationLocation(occurrence->getFirstToken().location(),
                                     actual->getFirstToken().location(), m_sourceManager))
            continue;

        if (hierarchy->type == token) {
            add(&instance->getDefinition());
        }
        else if (occurrence && occurrence->decl->name == token) {
            add(instance);
        }
        else if (isParameterLabel) {
            const auto* formal = instance->body.find(token.valueText());
            if (formal && (formal->kind == ast::SymbolKind::Parameter ||
                           formal->kind == ast::SymbolKind::TypeParameter))
                add(formal);
        }
        else if (isPortLabel) {
            const auto* formal = instance->body.findPort(token.valueText());
            if (const auto* data = formal ? formal->as_if<ast::PortSymbol>() : nullptr;
                data && data->internalSymbol && !getExplicitNonAnsiPort(*data)) {
                formal = data->internalSymbol;
            }
            if (!port->openParen) {
                // A shorthand label also reads the same name in the bound scope.
                auto* scope = instance->getParentScope();
                if (scope)
                    add(scope->lookupName(token.valueText(), ast::LookupLocation::before(*instance),
                                          ast::LookupFlags::DisallowWildcardImport |
                                              ast::LookupFlags::DisallowUnitReferences |
                                              ast::LookupFlags::NoBodyScopeDependencies |
                                              ast::LookupFlags::NoUndeclaredError));
            }
            add(formal);
        }
        else if (name) {
            const auto* scope = instance->getParentScope();
            if (!scope)
                continue;
            ast::ASTContext context(*scope, ast::LookupLocation::before(*instance),
                                    ast::ASTFlags::BindInstantiation);
            ast::LookupResult lookup;
            ast::Lookup::name(*name, context,
                              ast::LookupFlags::DisallowWildcardImport |
                                  ast::LookupFlags::DisallowUnitReferences |
                                  ast::LookupFlags::NoBodyScopeDependencies |
                                  ast::LookupFlags::NoUndeclaredError,
                              lookup);
            if (!lookup.hasError()) {
                const auto* target = lookup.found;
                if (isOverSelector(&token, lookup)) {
                    for (const auto& selector : lookup.selectors) {
                        auto* member = std::get_if<ast::LookupResult::MemberSelector>(&selector);
                        if (member) {
                            const auto* receiver = getScopeFromSym(target);
                            target = receiver ? receiver->find(member->name) : nullptr;
                            if (member->nameRange == token.range())
                                break;
                        }
                        else if (target) {
                            const auto* value = target->as_if<ast::ValueSymbol>();
                            const auto* type = value ? &value->getType() : target->as_if<ast::Type>();
                            target = type ? type->getArrayElementType() : nullptr;
                        }
                    }
                }
                add(target);
            }
        }
    }
    return result;
}

std::optional<ShallowAnalysis::InterfaceTypeMemberBindings>
ShallowAnalysis::getInterfaceTypeMemberBindings(const parsing::Token& token,
                                               const syntax::SyntaxNode& syntax) const {
    const auto* identifier = syntax.as_if<syntax::IdentifierNameSyntax>();
    const auto* qualified = syntax.parent ? syntax.parent->as_if<syntax::ScopedNameSyntax>() : nullptr;
    if (!identifier || identifier->identifier != token || !qualified || qualified->right != &syntax ||
        qualified->separator.kind != parsing::TokenKind::DoubleColon)
        return {};
    if (auto it = m_interfaceTypeMemberBindings.find(&syntax);
        it != m_interfaceTypeMemberBindings.end())
        return it->second;

    constexpr auto flags = ast::LookupFlags::AllowDefaultGenericClassScope |
                           ast::LookupFlags::NoUndeclaredError;
    auto lookupName = [&](const syntax::NameSyntax& name, const ast::Scope& scope) {
        ast::ASTContext context(scope, ast::LookupLocation::max);
        ast::LookupResult lookup;
        ast::Lookup::name(name, context, flags, lookup);
        return !lookup.hasError() && lookup.selectors.empty() ? lookup.found : nullptr;
    };

    const auto* active = m_shallowCompilation->getActiveDesign();
    auto& compilation = active ? active->getAnalysis().compilation : *getCompilation();
    std::optional<InterfaceTypeMemberBindings> result;
    for (const auto* scope : m_symbolIndexer.getScopesForSyntax(syntax)) {
        const auto* prefix = lookupName(*qualified->left, *scope);
        const auto* alias = prefix ? prefix->as_if<ast::TypeAliasType>() : nullptr;
        // Type binding records this provenance for aliases declared through an interface port.
        if (!alias || !alias->isInterfaceBased())
            continue;

        SmallVector<const ast::Symbol*, 4> lexicalPath;
        const ast::InstanceBodySymbol* sourceBody = nullptr;
        for (auto* cursor = scope; cursor; cursor = cursor->asSymbol().getParentScope()) {
            const auto& owner = cursor->asSymbol();
            if ((sourceBody = owner.as_if<ast::InstanceBodySymbol>()))
                break;
            lexicalPath.push_back(&owner);
        }
        if (!sourceBody)
            continue;

        auto& bindings = result ? *result : result.emplace();
        const auto& definition = sourceBody->getDefinition();
        bool visited = false;
        auto bind = [&](const ast::InstanceSymbol& instance) {
            if (instance.body.flags.has(ast::InstanceFlags::Uninstantiated) ||
                !sameDeclarationLocation(definition.location, instance.getDefinition().location,
                                         m_sourceManager))
                return;
            visited = true;
            const ast::Scope* instanceScope = &instance.body;
            for (const auto* original : std::views::reverse(lexicalPath)) {
                const auto* member = original->name.empty() ? nullptr : instanceScope->find(original->name);
                if (!member || !member->isScope() || member->kind != original->kind ||
                    !sameDeclarationLocation(member->location, original->location, m_sourceManager)) {
                    bindings.complete = false;
                    return;
                }
                instanceScope = &member->as<ast::Scope>();
            }
            const auto* selectedPrefix = lookupName(*qualified->left, *instanceScope);
            const auto* typeScope = getScopeFromSym(selectedPrefix);
            const auto* target = typeScope && typeScope->asSymbol().kind == ast::SymbolKind::ClassType
                                     ? typeScope->find(token.valueText()) : nullptr;
            if (!target || !target->location || !ast::Lookup::isVisibleFrom(*target, *instanceScope)) {
                bindings.complete = false;
                return;
            }
            if (std::ranges::find(bindings.symbols, target) == bindings.symbols.end())
                bindings.symbols.push_back(target);
        };

        const auto* index = active ? &active->getAnalysis().instances.moduleToInstances : nullptr;
        if (index && !index->empty()) {
            if (auto entry = index->find(definition.name); entry != index->end()) {
                for (const auto* instance : entry->second)
                    bind(*instance);
            }
        }
        else {
            // A deferred active model already owns the design; visit its instance occurrences
            // without materializing the full instance index for this query.
            const instance_hierarchy::Traversal hierarchy{.deferLeafElaboration = true,
                                                          .skipInactiveGenerate = true};
            auto visit = [&](auto&& self, const ast::Scope& parent) -> void {
                hierarchy.visitChildren(parent, [&](const ast::InstanceSymbol& instance) {
                    if (!instance.body.flags.has(ast::InstanceFlags::Uninstantiated)) {
                        bind(instance);
                        self(self, instance.body);
                    }
                });
            };
            visit(visit, compilation.getRoot());
        }
        bindings.complete &= visited;
    }
    if (result)
        m_interfaceTypeMemberBindings.try_emplace(&syntax, *result);
    return result;
}

SymbolList ShallowAnalysis::getBoundProviderSymbolsAtToken(
    const parsing::Token& token, const syntax::SyntaxNode& syntax) const {
    if (auto bindings = getInterfaceTypeMemberBindings(token, syntax);
        bindings && !bindings->symbols.empty())
        return std::move(bindings->symbols);
    SymbolList result;
    const auto* active = m_shallowCompilation->getActiveDesign();
    if (!active)
        return result;
    const bool configuredProviders = m_shallowCompilation->hasConfiguredProviders();
    if (configuredProviders) {
        if (auto binding = getBindSymbolsAtToken(token, syntax))
            return std::move(*binding);
    }

    auto sameOccurrence = [&](const syntax::SyntaxNode* shallow, const syntax::SyntaxNode* design) {
        return shallow && design &&
               (shallow == design ||
                (shallow->kind == design->kind &&
                 sameDeclarationLocation(shallow->getFirstToken().location(),
                                         design->getFirstToken().location(), m_sourceManager)));
    };
    auto add = [&](const ast::Symbol* symbol) {
        symbol = getSourceNamedInstance(symbol);
        if (symbol && std::ranges::find(result, symbol) == result.end())
            result.push_back(symbol);
    };

    auto* connection = syntax.as_if<syntax::NamedPortConnectionSyntax>();
    auto* parameter = syntax.as_if<syntax::NamedParamAssignmentSyntax>();
    const auto* hierarchy = syntax.as_if<syntax::HierarchyInstantiationSyntax>();
    const syntax::HierarchicalInstanceSyntax* oneInstance = nullptr;
    if (connection && &connection->name == &token && connection->openParen) {
        for (auto* parent = syntax.parent.get(); parent; parent = parent->parent.get()) {
            oneInstance = parent->as_if<syntax::HierarchicalInstanceSyntax>();
            if (oneInstance)
                break;
        }
    }
    else if (parameter && &parameter->name == &token) {
        for (auto* parent = syntax.parent.get(); parent; parent = parent->parent.get()) {
            hierarchy = parent->as_if<syntax::HierarchyInstantiationSyntax>();
            if (hierarchy)
                break;
        }
    }

    auto addInstance = [&](const syntax::HierarchicalInstanceSyntax& instanceSyntax) {
        const auto* statement = instanceSyntax.parent
                                    ? instanceSyntax.parent->as_if<syntax::HierarchyInstantiationSyntax>()
                                    : nullptr;
        if (!configuredProviders && (!statement ||
            std::ranges::none_of(active->getAnalysis().compilation.getGlobalDefinitions(
                                     statement->type.valueText()), [](const auto* symbol) {
                const auto* definition = symbol->template as_if<ast::DefinitionSymbol>();
                return definition && usesExternPortList(*definition);
            })))
            return false;
        bool matched = false;
        auto bindInstance = [&](const ast::Symbol* design) {
            if (!design || !sameOccurrence(&instanceSyntax, design->getSyntax()))
                return;
            while (auto* array = design->as_if<ast::InstanceArraySymbol>()) {
                if (array->elements.empty()) {
                    design = nullptr;
                    break;
                }
                design = array->elements.front();
            }
            auto* instance = design ? design->as_if<ast::InstanceSymbol>() : nullptr;
            if (!instance || instance->body.flags.has(ast::InstanceFlags::Uninstantiated))
                return;
            if (!configuredProviders && !usesExternPortList(instance->getDefinition()))
                return;

            const ast::Symbol* resolved = &instance->getDefinition();
            if (connection) {
                resolved = instance->body.findPort(token.valueText());
                if (auto* port = resolved ? resolved->as_if<ast::PortSymbol>() : nullptr;
                    port && port->internalSymbol && !getExplicitNonAnsiPort(*port))
                    resolved = port->internalSymbol;
            }
            else if (parameter) {
                resolved = instance->body.find(token.valueText());
                if (resolved && resolved->kind != ast::SymbolKind::Parameter &&
                    resolved->kind != ast::SymbolKind::TypeParameter)
                    resolved = nullptr;
            }
            matched |= resolved != nullptr;
            add(resolved);
        };
        for (auto* local : m_symbolIndexer.getSymbols(&instanceSyntax))
            bindInstance(getDesignSymbol(*local));
        if (!matched && (connection || parameter)) {
            // A wildcard implementation can be absent from the shallow instance's provider
            // namespace. Recover the actual occurrence through its already bound full scope.
            for (const auto* local : m_symbolIndexer.getScopesForSyntax(instanceSyntax)) {
                const auto* owner = getScopeFromSym(getDesignSymbol(local->asSymbol()));
                bindInstance(owner ? owner->find(instanceSyntax.decl->name.valueText()) : nullptr);
            }
            if (!matched && statement) {
                bindInstance(active->getBoundInstance(statement->type.valueText()));
                const auto& index = active->getAnalysis().instances.moduleToInstances;
                if (auto it = index.find(statement->type.valueText()); it != index.end()) {
                    for (const auto* instance : it->second)
                        bindInstance(instance);
                }
            }
        }
        return matched;
    };
    if (oneInstance) {
        addInstance(*oneInstance);
        return result;
    }
    if (hierarchy && (&hierarchy->type == &token || parameter)) {
        if (!configuredProviders && !parameter)
            return result;
        for (auto* instanceSyntax : hierarchy->instances) {
            if (!addInstance(*instanceSyntax))
                return {};
        }
        return result;
    }

    const auto* name = syntax.as_if<syntax::IdentifierNameSyntax>();
    const auto* wildcardModule = [&]() -> const syntax::ModuleDeclarationSyntax* {
        if (!name || name->identifier != token)
            return nullptr;
        for (auto* node = &syntax; node; node = node->parent.get()) {
            if (const auto* module = node->as_if<syntax::ModuleDeclarationSyntax>()) {
                const auto* ports = module->header->ports;
                return ports && ports->kind == syntax::SyntaxKind::WildcardPortList ? module : nullptr;
            }
        }
        return nullptr;
    }();
    if (wildcardModule) {
        auto lookupInBody = [&](const ast::InstanceBodySymbol* body) {
            if (!body || !sameOccurrence(body->getDefinition().getSyntax(), wildcardModule))
                return;
            const auto* port = body->findPort(token.valueText());
            if (const auto* data = port ? port->as_if<ast::PortSymbol>() : nullptr;
                data && data->internalSymbol && !getExplicitNonAnsiPort(*data))
                port = data->internalSymbol;
            if (!port)
                return;
            ast::ASTContext context(*body, ast::LookupLocation::max);
            ast::LookupResult lookup;
            ast::Lookup::name(*name, context, ast::LookupFlags::NoUndeclaredError, lookup);
            if (lookup.found && !lookup.hasError() && symbolsMatch(lookup.found, port))
                add(lookup.found);
        };
        bool atInstanceScope = false;
        for (const auto* local : m_symbolIndexer.getScopesForSyntax(syntax)) {
            const auto* shallowBody = local->asSymbol().as_if<ast::InstanceBodySymbol>();
            const auto* design = shallowBody ? getDesignSymbol(*shallowBody) : nullptr;
            atInstanceScope |= shallowBody != nullptr;
            lookupInBody(design ? design->as_if<ast::InstanceBodySymbol>() : nullptr);
        }
        if (result.empty() && atInstanceScope) {
            if (const auto* instance = active->getBoundInstance(wildcardModule->header->name.valueText()))
                lookupInBody(&instance->body);
        }
        if (!result.empty())
            return result;
    }
    if (!configuredProviders)
        return result;

    // Resolve the written name in its matching full-design scope. Looking up the path
    // of the shallow result can use a sibling's canonical instance body.
    auto* identifier = syntax.as_if<syntax::IdentifierNameSyntax>();
    auto* scoped = syntax.parent ? syntax.parent->as_if<syntax::ScopedNameSyntax>() : nullptr;
    if (!identifier || &identifier->identifier != &token || !scoped ||
        scoped->right != &syntax || scoped->separator.kind != parsing::TokenKind::Dot)
        return result;

    for (auto* local : m_symbolIndexer.getScopesForSyntax(syntax)) {
        auto* design = getScopeFromSym(getDesignSymbol(local->asSymbol()));
        if (!design ||
            !sameOccurrence(local->asSymbol().getSyntax(), design->asSymbol().getSyntax()))
            continue;

        ast::ASTContext context(*design, ast::LookupLocation::max);
        ast::LookupResult lookup;
        // The immediate scoped name also describes a prefix of a longer hierarchy.
        ast::Lookup::name(*scoped, context, ast::LookupFlags::NoBodyScopeDependencies, lookup);
        if (!lookup.hasError() && lookup.flags.has(ast::LookupResultFlags::IsHierarchical) &&
            lookup.selectors.empty())
            add(lookup.found);
    }
    return result;
}

const ast::CheckerInstanceSymbol* ShallowAnalysis::getCheckerInstance(
    const syntax::HierarchicalInstanceSyntax& instance) const {
    for (auto* symbol : m_symbolIndexer.getSymbols(&instance)) {
        while (const auto* array = symbol->as_if<ast::InstanceArraySymbol>()) {
            if (array->elements.empty())
                break;
            symbol = array->elements.front();
        }
        if (const auto* checker = symbol->as_if<ast::CheckerInstanceSymbol>())
            return checker;
    }
    return nullptr;
}

namespace {

bool isConfigName(const parsing::Token& token, const syntax::SyntaxNode& syntax) {
    if (auto* cell = syntax.as_if<syntax::ConfigCellIdentifierSyntax>())
        return &token == &cell->cell || &token == &cell->library;
    if (auto* path = syntax.as_if<syntax::ConfigInstanceIdentifierSyntax>())
        return &token == &path->name;
    if (auto* rule = syntax.as_if<syntax::InstanceConfigRuleSyntax>())
        return &token == &rule->topModule;
    if (auto* config = syntax.as_if<syntax::ConfigDeclarationSyntax>())
        return &token == &config->name;
    if (auto* parameter = syntax.as_if<syntax::NamedParamAssignmentSyntax>())
        return &token == &parameter->name && parameter->parent && parameter->parent->parent &&
               parameter->parent->parent->kind == syntax::SyntaxKind::ConfigUseClause;
    if (auto* end = syntax.as_if<syntax::NamedBlockClauseSyntax>())
        return &token == &end->name && end->parent &&
               end->parent->kind == syntax::SyntaxKind::ConfigDeclaration;
    return syntax.kind == syntax::SyntaxKind::ConfigLiblist &&
           token.kind == parsing::TokenKind::Identifier;
}

const ast::Symbol* followConfigPath(const ast::InstanceSymbol& root,
                                   const syntax::InstanceConfigRuleSyntax& rule,
                                   const parsing::Token* selected = nullptr) {
    if (root.getDefinition().name != rule.topModule.valueText())
        return nullptr;
    const ast::Symbol* current = &root;
    for (auto* segment : rule.instanceNames) {
        const ast::Scope* scope = nullptr;
        if (auto* instance = current->as_if<ast::InstanceSymbol>())
            scope = &instance->body;
        else if (current->isScope())
            scope = &current->as<ast::Scope>();
        if (!scope)
            return nullptr;
        current = scope->find(segment->name.valueText());
        if (!current || &segment->name == selected)
            return current;
    }
    return current;
}

class ConfigSymbolQuery {
public:
    explicit ConfigSymbolQuery(const ActiveDesignContext& design) :
        analysis(design.getAnalysis()), compilation(analysis.compilation) {}

    const ast::ConfigBlockSymbol* find(const syntax::ConfigDeclarationSyntax& declaration,
                                       const SourceManager& sources) const {
        for (auto* config : compilation.getConfigBlocks(declaration.name.valueText())) {
            if (sameDeclarationLocation(config->location, declaration.name.location(), sources))
                return config;
        }
        return nullptr;
    }

    SymbolList resolve(const ast::ConfigBlockSymbol& config, const parsing::Token& token,
                       const syntax::SyntaxNode& node) const {
        SymbolList result;
        auto add = [&](const ast::Symbol* symbol) {
            if (symbol && std::ranges::find(result, symbol) == result.end())
                result.push_back(symbol);
        };
        const auto name = token.valueText();
        if (node.kind == syntax::SyntaxKind::ConfigDeclaration ||
            node.kind == syntax::SyntaxKind::NamedBlockClause) {
            add(&config);
        }
        else if (auto* part = node.as_if<syntax::ConfigInstanceIdentifierSyntax>()) {
            auto& rule = part->parent->as<syntax::InstanceConfigRuleSyntax>();
            for (auto* root : getRoots(config))
                add(followConfigPath(*root, rule, &token));
        }
        else if (node.kind == syntax::SyntaxKind::InstanceConfigRule && config.isUsed) {
            for (const auto& top : config.getTopCells())
                if (top.definition.name == name)
                    add(&top.definition);
        }
        else if (auto* cell = node.as_if<syntax::ConfigCellIdentifierSyntax>();
                 cell && &cell->cell == &token && cell->parent) {
            const auto library = cell->library.valueText();
            if (cell->parent->kind == syntax::SyntaxKind::ConfigDeclaration && config.isUsed) {
                for (const auto& top : config.getTopCells()) {
                    if (top.definition.name == name &&
                        (library.empty() || top.definition.sourceLibrary.name == library))
                        add(&top.definition);
                }
            }
            else if (cell->parent->kind == syntax::SyntaxKind::CellConfigRule) {
                for (auto* candidate : compilation.getGlobalDefinitions(name)) {
                    const auto* source = candidate->getSourceLibrary();
                    if (library.empty() || (source && source->name == library))
                        add(candidate);
                }
            }
            else if (auto* use = cell->parent->as_if<syntax::ConfigUseClauseSyntax>()) {
                resolveUse(config, *use, add);
            }
        }
        else if (auto* parameter = node.as_if<syntax::NamedParamAssignmentSyntax>()) {
            auto& use = parameter->parent->parent->as<syntax::ConfigUseClauseSyntax>();
            for (auto* target : getRuleInstances(config, *use.parent)) {
                auto* formal = target->body.find(name);
                if (formal && (formal->kind == ast::SymbolKind::Parameter ||
                               formal->kind == ast::SymbolKind::TypeParameter))
                    add(formal);
            }
        }
        return result;
    }

private:
    SmallVector<const ast::InstanceSymbol*, 2> getRoots(const ast::ConfigBlockSymbol& config) const {
        SmallVector<const ast::InstanceSymbol*, 2> roots;
        if (!config.isUsed)
            return roots;
        auto add = [&](const ast::InstanceSymbol* instance) {
            const auto* binding = instance->resolvedConfig;
            if (binding && &binding->useConfig == &config && &binding->rootInstance == instance &&
                std::ranges::find(roots, instance) == roots.end())
                roots.push_back(instance);
        };
        const auto topInstances = compilation.getRoot().topInstances;
        for (auto* top : topInstances)
            add(top);
        for (const auto& top : config.getTopCells()) {
            const auto& index = analysis.instances.moduleToInstances;
            if (auto it = index.find(top.definition.name); it != index.end()) {
                for (auto* instance : it->second)
                    add(instance);
            }
        }
        if (!roots.empty())
            return roots;

        // The hierarchy index can be deferred. Reach nested instance configurations
        // through the already applied paths instead of constructing the index here.
        SmallVector<const ast::InstanceSymbol*, 4> configuredRoots;
        for (auto* top : topInstances) {
            if (top->resolvedConfig)
                configuredRoots.push_back(top);
        }
        for (size_t i = 0; i < configuredRoots.size(); ++i) {
            auto* root = configuredRoots[i];
            const auto& declaration =
                root->resolvedConfig->useConfig.getSyntax()->as<syntax::ConfigDeclarationSyntax>();
            for (auto* candidate : declaration.rules) {
                auto* rule = candidate->as_if<syntax::InstanceConfigRuleSyntax>();
                auto* use = rule ? rule->ruleClause->as_if<syntax::ConfigUseClauseSyntax>() : nullptr;
                if (!use || !use->name)
                    continue;
                auto* symbol = followConfigPath(*root, *rule);
                auto* nested = symbol ? symbol->as_if<ast::InstanceSymbol>() : nullptr;
                if (nested && nested->resolvedConfig && &nested->resolvedConfig->rootInstance == nested &&
                    std::ranges::find(configuredRoots, nested) == configuredRoots.end()) {
                    add(nested);
                    configuredRoots.push_back(nested);
                }
            }
        }
        return roots;
    }

    SmallVector<const ast::InstanceSymbol*, 2> getRuleInstances(
        const ast::ConfigBlockSymbol& config, const syntax::SyntaxNode& syntax) const {
        SmallVector<const ast::InstanceSymbol*, 2> targets;
        if (auto* rule = syntax.as_if<syntax::InstanceConfigRuleSyntax>()) {
            for (auto* root : getRoots(config)) {
                auto* symbol = followConfigPath(*root, *rule);
                if (auto* instance = symbol ? symbol->as_if<ast::InstanceSymbol>() : nullptr)
                    targets.push_back(instance);
            }
        }
        else if (config.isUsed) {
            if (auto* rule = config.findRuleFromSyntax(syntax)) {
                for (const auto& entry : analysis.instances.moduleToInstances) {
                    for (auto* instance : entry.second) {
                        auto* binding = instance->resolvedConfig;
                        if (binding && binding->configRule == rule)
                            targets.push_back(instance);
                    }
                }
            }
        }
        return targets;
    }

    void resolveUse(const ast::ConfigBlockSymbol& config, const syntax::ConfigUseClauseSyntax& use,
                    auto&& add) const {
        const auto name = use.name->cell.valueText();
        const auto library = use.name->library.valueText();
        SmallVector<const SourceLibrary*, 2> libraries;
        if (!library.empty()) {
            if (auto* resolved = compilation.getSourceLibrary(library))
                libraries.push_back(resolved);
        }
        else {
            for (auto* target : getRuleInstances(config, *use.parent)) {
                auto* parent = target->getParentScope();
                auto* definition = parent ? parent->asSymbol().getDeclaringDefinition() : nullptr;
                auto* source = definition ? &definition->sourceLibrary
                                          : &compilation.getDefaultLibrary();
                if (std::ranges::find(libraries, source) == libraries.end())
                    libraries.push_back(source);
            }
            if (libraries.empty() && config.getSourceLibrary())
                libraries.push_back(config.getSourceLibrary());
        }
        for (auto* library : libraries) {
            bool resolved = false;
            if (!use.config) {
                for (auto* candidate : compilation.getGlobalDefinitions(name)) {
                    if (candidate->getSourceLibrary() == library) {
                        resolved = true;
                        add(candidate);
                    }
                }
            }
            if (!resolved) {
                for (auto* target : compilation.getConfigBlocks(name))
                    if (target->getSourceLibrary() == library)
                        add(target);
            }
        }
    }

    ServerCompilationAnalysis& analysis;
    ast::Compilation& compilation;
};

} // namespace

std::optional<SymbolList> ShallowAnalysis::getConfigSymbolsAtToken(
    const parsing::Token& token, const syntax::SyntaxNode& syntax) const {
    const auto* design = m_shallowCompilation->getActiveDesign();
    if (!design || !design->hasConfiguredProviders() || !isConfigName(token, syntax))
        return std::nullopt;
    for (auto* parent = &syntax; parent; parent = parent->parent.get()) {
        if (auto* declaration = parent->as_if<syntax::ConfigDeclarationSyntax>()) {
            ConfigSymbolQuery query(*design);
            if (auto* config = query.find(*declaration, m_sourceManager))
                return query.resolve(*config, token, syntax);
            return SymbolList{};
        }
    }
    return std::nullopt;
}

bool ShallowAnalysis::addBindReferences(std::vector<lsp::Location>& references,
                                       SourceLocation targetLocation, std::string_view name,
                                       bool forRename, const lsp::RequestContext& ctx) const {
    flat_hash_set<const syntax::SyntaxNode*> visited;
    for (auto* instance : getBoundInstances()) {
        auto* hierarchy = getBindInstantiation(instance->getSyntax());
        if (!visited.insert(hierarchy).second)
            continue;
        SmallVector<const syntax::SyntaxNode*, 16> pending;
        pending.push_back(hierarchy);
        while (!pending.empty()) {
            const auto* node = pending.back();
            pending.pop_back();
            ctx.checkpoint("during bind argument reference lookup");
            for (size_t i = 0; i < node->getChildCount(); i++) {
                if (auto* child = node->childNode(i)) {
                    pending.push_back(child);
                    continue;
                }
                auto* token = const_cast<syntax::SyntaxNode*>(node)->childTokenPtr(i);
                if (!token || token->kind != parsing::TokenKind::Identifier ||
                    token->valueText() != name)
                    continue;
                auto symbols = getBindSymbolsAtToken(*token, *node);
                auto isTarget = [&](const ast::Symbol* symbol) {
                    return sameDeclarationLocation(getReferenceDeclarationLocation(*symbol),
                                                   targetLocation, m_sourceManager);
                };
                if (!symbols || !std::ranges::any_of(*symbols, isTarget))
                    continue;
                if (forRename &&
                    (!std::ranges::all_of(*symbols, isTarget) ||
                     (m_sourceManager.isMacroLoc(token->location()) &&
                      !editableMacroArgument(token->location(), name, m_sourceManager))))
                    return false;
                references.push_back(toOriginalLocation(token->range(), m_sourceManager));
            }
        }
    }
    return true;
}

bool ShallowAnalysis::addConfigReferences(std::vector<lsp::Location>& references,
                                          SourceLocation targetLocation, std::string_view name,
                                          bool forRename, const lsp::RequestContext& ctx) const {
    auto* active = m_shallowCompilation->getActiveDesign();
    if (!active || !active->hasConfiguredProviders())
        return true;
    ConfigSymbolQuery query(*active);
    for (const auto* config : active->getAnalysis().compilation.getConfigBlocks()) {
        const auto* declaration = config->getSyntax();
        if (!declaration)
            continue;
        SmallVector<const syntax::SyntaxNode*, 32> pending;
        pending.push_back(declaration);
        while (!pending.empty()) {
            auto* node = pending.back();
            pending.pop_back();
            ctx.checkpoint("during configuration reference lookup");
            for (size_t i = 0; i < node->getChildCount(); i++) {
                if (auto* child = node->childNode(i)) {
                    pending.push_back(child);
                    continue;
                }
                auto* token = const_cast<syntax::SyntaxNode*>(node)->childTokenPtr(i);
                if (!token || token->kind != parsing::TokenKind::Identifier ||
                    token->valueText() != name || !isConfigName(*token, *node) ||
                    node == declaration)
                    continue;

                auto symbols = query.resolve(*config, *token, *node);
                auto isTarget = [&](const ast::Symbol* symbol) {
                    return sameDeclarationLocation(getReferenceDeclarationLocation(*symbol),
                                                   targetLocation, m_sourceManager);
                };
                if (!std::ranges::any_of(symbols, isTarget))
                    continue;
                if (forRename &&
                    (!std::ranges::all_of(symbols, isTarget) ||
                     (m_sourceManager.isMacroLoc(token->location()) &&
                      !editableMacroArgument(token->location(), name, m_sourceManager))))
                    return false;

                references.push_back(toOriginalLocation(token->range(), m_sourceManager));
            }
        }
    }
    return true;
}

SmallVector<ShallowAnalysis::ClockingSignalBinding, 2> ShallowAnalysis::getImplicitClockingSignals(
    const parsing::Token& token) const {
    SmallVector<ClockingSignalBinding, 2> result;
    const auto* syntax = syntaxes.getTokenParent(&token);
    const auto* declaration = syntax ? syntax->as_if<syntax::AttributeSpecSyntax>() : nullptr;
    if (!declaration || !declaration->parent || declaration->value ||
        declaration->name != token || declaration->parent->kind != syntax::SyntaxKind::ClockingItem) {
        return result;
    }

    // Use the compiler's initializer rather than re-resolving the shorthand in a scope
    // that can also see the clocking variable of the same name.
    for (const auto* scope : m_symbolIndexer.getScopesForSyntax(*declaration)) {
        const auto* symbol = scope->find(token.valueText());
        const auto* clockvar = symbol ? symbol->as_if<ast::ClockVarSymbol>() : nullptr;
        if (!clockvar || clockvar->getSyntax() != declaration)
            continue;
        const auto* initializer = clockvar->getInitializer();
        if (const auto* source = initializer ? initializer->getSymbolReference() : nullptr)
            result.push_back({clockvar, source});
    }
    return result;
}

static const ast::Symbol& covergroupNameSymbol(const ast::CovergroupType& group) {
    const auto* owner = group.getParentScope();
    const auto* declaration = group.getSyntax();
    const auto* syntax = declaration ? declaration->as_if<syntax::CovergroupDeclarationSyntax>()
                                      : nullptr;
    if (owner && owner->asSymbol().kind == ast::SymbolKind::ClassType && syntax) {
        if (const auto* member = owner->find(syntax->name.valueText())) {
            const auto* property = member->as_if<ast::ClassPropertySymbol>();
            if (property && &property->getType().getCanonicalType() == &group)
                return *property;
        }
    }
    return group;
}

SymbolList ShallowAnalysis::getReferenceSymbolsAtToken(const parsing::Token* token) const {
    SymbolList symbols;
    if (token) {
        auto clocking = getImplicitClockingSignals(*token);
        if (!clocking.empty()) {
            SymbolList result;
            for (const auto& binding : clocking) {
                result.push_back(binding.source);
                result.push_back(binding.clockvar);
            }
            return result;
        }
        if (auto* syntax = syntaxes.getTokenParent(token)) {
            symbols = getBoundProviderSymbolsAtToken(*token, *syntax);
            if (symbols.empty()) {
                if (auto binding = getExternFormalBinding(*token, *syntax)) {
                    symbols.push_back(binding->symbol);
                    return symbols;
                }
            }
        }
    }
    if (symbols.empty())
        symbols = getSymbolsAtToken(token);
    SymbolList result;
    for (auto* symbol : symbols) {
        const auto* owner = symbol->getParentScope();
        if (const auto* parameter = symbol->as_if<ast::ParameterSymbol>();
            owner && parameter && parameter->isFromGenvar()) {
            const auto* parent = owner->asSymbol().getParentScope();
            const auto* array = parent ? parent->asSymbol().as_if<ast::GenerateBlockArraySymbol>()
                                       : nullptr;
            if (array && array->sourceGenvar)
                symbol = array->sourceGenvar;
        }
        if (owner && symbol->kind == ast::SymbolKind::Variable) {
            if (const auto* method = owner->asSymbol().as_if<ast::SubroutineSymbol>();
                method && method->returnValVar == symbol) {
                symbol = method;
            }
        }
        if (owner && !symbol->getSyntax() &&
            ((symbol->kind == ast::SymbolKind::Iterator &&
              owner->asSymbol().kind == ast::SymbolKind::Coverpoint) ||
             (symbol->kind == ast::SymbolKind::TypeAlias &&
              owner->asSymbol().kind == ast::SymbolKind::CoverCrossBody))) {
            continue;
        }
        if (const auto* point = symbol->as_if<ast::CoverpointSymbol>(); point && !point->getSyntax()) {
            if (const auto* value = point->declaredType.getInitializer()) {
                if (const auto* source = value->getSymbolReference())
                    symbol = source;
            }
        }
        if (const auto* property = symbol->as_if<ast::ClassPropertySymbol>()) {
            const auto* group = property->getType().as_if<ast::CovergroupType>();
            while (group && group->getBaseGroup()) {
                group = group->getBaseGroup()->as_if<ast::CovergroupType>();
                if (group)
                    symbol = &covergroupNameSymbol(*group);
            }
        }
        if (std::ranges::find(result, symbol) == result.end())
            result.push_back(symbol);
    }
    return result;
}

const ast::CoverageBinSymbol* ShallowAnalysis::getCoverageWithBin(
    const syntax::SyntaxNode* node, SourceLocation loc) const {
    for (; node; node = node->parent) {
        const auto* clause = node->as_if<syntax::WithClauseSyntax>();
        if (clause && clause->parent && clause->parent->parent &&
            (clause->parent->kind == syntax::SyntaxKind::RangeCoverageBinInitializer ||
             clause->parent->kind == syntax::SyntaxKind::IdWithExprCoverageBinInitializer) &&
            clause->openParen.location() < loc &&
            (clause->closeParen.isMissing() || loc <= clause->closeParen.location())) {
            for (const auto* symbol : m_symbolIndexer.getSymbols(clause->parent->parent)) {
                if (const auto* bin = symbol->as_if<ast::CoverageBinSymbol>())
                    return bin;
            }
        }
        if (syntax::MemberSyntax::isKind(node->kind))
            break;
    }
    return nullptr;
}

const ast::Type* ShallowAnalysis::getCoverageBinItemType(SourceLocation loc) const {
    auto* bin = getCoverageWithBin(syntaxes.getSyntaxAt(loc), loc);
    if (!bin) {
        if (const auto* prior = syntaxes.getTokenBefore(loc))
            bin = getCoverageWithBin(syntaxes.getTokenParent(prior), loc);
    }
    if (bin) {
        if (const auto* scope = bin->getParentScope()) {
            if (const auto* point = scope->asSymbol().as_if<ast::CoverpointSymbol>())
                return &point->getType();
        }
    }
    return nullptr;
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

const ast::GenericClassDefSymbol* ShallowAnalysis::findGenericClass(
    const syntax::ClassNameSyntax& name, const ast::ASTContext& context) {
    // Resolve the generic even if its written parameter assignments are incomplete.
    syntax::IdentifierNameSyntax bare(name.identifier);
    const auto* qualified = name.parent ? name.parent->as_if<syntax::ScopedNameSyntax>() : nullptr;
    const auto flags = ast::LookupFlags::AllowDefaultGenericClassScope |
                       ast::LookupFlags::PreserveGenericClass;
    ast::LookupResult result;
    if (qualified && qualified->right == &name) {
        syntax::ScopedNameSyntax bareQualified(*qualified);
        bareQualified.right = &bare;
        bare.parent = &bareQualified;
        ast::Lookup::name(bareQualified, context, flags, result);
    }
    else {
        ast::Lookup::name(bare, context, flags, result);
    }
    return result.found ? result.found->as_if<ast::GenericClassDefSymbol>() : nullptr;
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

    const auto* header = syntax->parent
                             ? syntax->parent->as_if<syntax::InterfacePortHeaderSyntax>()
                             : nullptr;
    if (!header)
        return nullptr;
    auto iface = getCompilation()->tryGetDefinition(header->nameOrKeyword.valueText(), *scope);

    if (node == &header->nameOrKeyword) {
        return iface.definition;
    }

    if (!iface.definition || !header->modport) {
        return nullptr;
    }

    auto& idef = iface.definition->as<ast::DefinitionSymbol>();
    auto& inst = ast::InstanceSymbol::createDefault(*getCompilation(), idef);

    // TODO: avoid creating a default instance each time
    return inst.body.find(header->modport->member.valueText());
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

namespace {
struct PatternReferenceCollector :
    ast::ASTVisitor<PatternReferenceCollector, ast::VisitFlags::Expressions |
                                                   ast::VisitFlags::Statements |
                                                   ast::VisitFlags::Bad> {
    const SyntaxIndexer& syntaxes;
    SourceRange region;
    flat_hash_map<SourceLocation, SymbolList>& bindings;

    PatternReferenceCollector(const SyntaxIndexer& syntaxes, SourceRange region,
                              flat_hash_map<SourceLocation, SymbolList>& bindings) :
        syntaxes(syntaxes), region(region), bindings(bindings) {}

    void remember(const parsing::Token& token, const ast::Symbol& symbol) {
        if (!region.contains(token.location()) || token.isMissing())
            return;
        auto& symbols = bindings[token.location()];
        if (std::ranges::find(symbols, &symbol) == symbols.end())
            symbols.push_back(&symbol);
    }

    template<typename Node>
    void handle(const Node& node) {
        if constexpr (requires { node.sourceRange; }) {
            const auto range = node.sourceRange;
            if (range.start().buffer() == region.start().buffer() &&
                range.end().buffer() == region.end().buffer() &&
                (range.end() < region.start() || region.end() < range.start())) {
                return;
            }
        }
        visitDefault(node);
    }

    void handle(const ast::NamedValueExpression& value) {
        if (value.symbol.kind != ast::SymbolKind::PatternVar || !value.sourceRange.end().valid())
            return;
        const auto* token = syntaxes.getTokenBefore(value.sourceRange.end());
        if (token && token->range().end() == value.sourceRange.end() &&
            token->valueText() == value.symbol.name) {
            remember(*token, value.symbol);
        }
    }

    void handle(const ast::VariablePattern& pattern) {
        if (auto* source = pattern.syntax ? pattern.syntax->as_if<syntax::VariablePatternSyntax>()
                                         : nullptr)
            remember(source->variableName, pattern.variable);
    }

    void handle(const ast::TaggedPattern& pattern) {
        if (auto* source = pattern.syntax ? pattern.syntax->as_if<syntax::TaggedPatternSyntax>()
                                         : nullptr)
            remember(source->memberName, pattern.member);
        visitDefault(pattern);
    }

    void handle(const ast::StructurePattern& pattern) {
        if (auto* source = pattern.syntax ? pattern.syntax->as_if<syntax::StructurePatternSyntax>()
                                         : nullptr;
            source && source->members.size() == pattern.patterns.size()) {
            for (size_t i = 0; i < source->members.size(); ++i) {
                if (auto* member =
                        source->members[i]->as_if<syntax::NamedStructurePatternMemberSyntax>()) {
                    remember(member->name, *pattern.patterns[i].field);
                }
            }
        }
        visitDefault(pattern);
    }

    void handle(const ast::TaggedUnionExpression& expression) {
        if (auto* source = expression.syntax
                               ? expression.syntax->as_if<syntax::TaggedUnionExpressionSyntax>()
                               : nullptr)
            remember(source->member, expression.member);
        visitDefault(expression);
    }

    void handle(const ast::InvalidExpression& invalid) {
        if (invalid.child)
            invalid.child->visit(*this);
    }
    void handle(const ast::InvalidStatement& invalid) {
        if (invalid.child)
            invalid.child->visit(*this);
    }
    void handle(const ast::InvalidPattern& invalid) {
        if (invalid.child)
            invalid.child->visit(*this);
    }
};
} // namespace

std::optional<SymbolList> ShallowAnalysis::getPatternBindings(const parsing::Token& token,
                                                            const syntax::SyntaxNode& syntax) const {
    using namespace slang::syntax;
    const auto* tagged = syntax.as_if<TaggedUnionExpressionSyntax>();
    const auto* taggedPattern = syntax.as_if<TaggedPatternSyntax>();
    const auto* field = syntax.as_if<NamedStructurePatternMemberSyntax>();
    const bool memberLabel = (tagged && tagged->member == token) ||
                             (taggedPattern && taggedPattern->memberName == token) ||
                             (field && field->name == token);
    if (!memberLabel && syntax.kind != SyntaxKind::IdentifierName &&
        syntax.kind != SyntaxKind::IdentifierSelectName && syntax.kind != SyntaxKind::VariablePattern)
        return std::nullopt;

    const SyntaxNode* region = tagged && tagged->member == token ? &syntax : nullptr;
    for (auto* node = &syntax; node && !region; node = node->parent) {
        const ConditionalPredicateSyntax* predicate = nullptr;
        if (auto* conditional = node->as_if<ConditionalStatementSyntax>())
            predicate = conditional->predicate.get();
        else if (auto* conditional = node->as_if<ConditionalExpressionSyntax>())
            predicate = conditional->predicate.get();
        if (node->kind == SyntaxKind::PatternCaseItem ||
            (predicate && std::ranges::any_of(predicate->conditions, [](const auto* condition) {
                return bool(condition->matchesClause);
            }))) {
            region = node;
        }
        if (MemberSyntax::isKind(node->kind))
            break;
    }
    if (!region)
        return memberLabel ? std::optional<SymbolList>(std::in_place) : std::nullopt;

    if (!m_boundPatternRegions.contains(region)) {
        // Materialize a default generic specialization through the normal query scope path.
        (void)m_symbolIndexer.getScopesForSyntax(*region, getCompilation().get());
        PatternReferenceCollector collect(syntaxes, region->sourceRange(), m_patternBindings);
        for (auto* owner = region; owner; owner = owner->parent) {
            bool found = false;
            for (auto* symbol : m_symbolIndexer.getSymbols(owner)) {
                if (auto* procedure = symbol->as_if<ast::ProceduralBlockSymbol>()) {
                    procedure->getBody().visit(collect);
                    found = true;
                }
                else if (auto* function = symbol->as_if<ast::SubroutineSymbol>()) {
                    function->getBody().visit(collect);
                    found = true;
                }
                else if (auto* type = symbol->getDeclaredType()) {
                    if (auto* initializer = type->getInitializer()) {
                        initializer->visit(collect);
                        found = true;
                    }
                }
            }
            if (found)
                break;
        }
        m_boundPatternRegions.insert(region);
    }
    if (auto actual = m_patternBindings.find(token.location()); actual != m_patternBindings.end())
        return actual->second;
    return memberLabel ? std::optional<SymbolList>(std::in_place) : std::nullopt;
}

const ast::Symbol* ShallowAnalysis::getAssignmentPatternTargetSymbol(
    const syntax::AssignmentPatternExpressionSyntax& pattern) const {
    if (pattern.type)
        return getSymbolAtToken(syntaxes.getTokenAt(pattern.type->getLastToken().location()));
    return getExpressionTargetSymbol(pattern);
}

const SymbolList* ShallowAnalysis::getConstraintLoopBindings(
    const parsing::Token& token, const syntax::SyntaxNode& syntax) const {
    if (syntax.kind != syntax::SyntaxKind::IdentifierName &&
        syntax.kind != syntax::SyntaxKind::IdentifierSelectName) {
        return nullptr;
    }

    bool inConstraintLoop = false;
    const syntax::ConstraintDeclarationSyntax* declaration = nullptr;
    for (auto* node = &syntax; node; node = node->parent) {
        inConstraintLoop |= node->kind == syntax::SyntaxKind::LoopConstraint;
        if (syntax::StatementSyntax::isKind(node->kind))
            break;
        if (syntax::MemberSyntax::isKind(node->kind)) {
            if (inConstraintLoop)
                declaration = node->as_if<syntax::ConstraintDeclarationSyntax>();
            break;
        }
    }
    if (!declaration)
        return nullptr;

    if (m_indexedConstraintLoops.emplace(declaration).second) {
        struct Collector : ast::ASTVisitor<Collector, ast::VisitFlags::Expressions |
                                                         ast::VisitFlags::Bad> {
            const SyntaxIndexer& indexer;
            flat_hash_map<SourceLocation, SymbolList>& bindings;
            flat_hash_set<const ast::IteratorSymbol*> loopVariables;

            void add(SourceLocation location, const ast::IteratorSymbol& variable) {
                auto& symbols = bindings[location];
                if (std::ranges::find(symbols, &variable) == symbols.end())
                    symbols.push_back(&variable);
            }

            void handle(const ast::ForeachConstraint& loop) {
                for (const auto& dimension : loop.loopDims) {
                    if (const auto* variable = dimension.loopVar) {
                        loopVariables.insert(variable);
                        add(variable->location, *variable);
                    }
                }
                visitDefault(loop);
            }

            void handle(const ast::NamedValueExpression& value) {
                const auto* variable = value.symbol.as_if<ast::IteratorSymbol>();
                if (!variable || !loopVariables.contains(variable) ||
                    !value.sourceRange.end().valid()) {
                    return;
                }
                const auto* name = indexer.getTokenBefore(value.sourceRange.end());
                if (name && name->range().end() == value.sourceRange.end() &&
                    name->valueText() == variable->name) {
                    add(name->location(), *variable);
                }
            }

            void handle(const ast::InvalidExpression& invalid) {
                if (invalid.child)
                    invalid.child->visit(*this);
            }

            void handle(const ast::InvalidConstraint& invalid) {
                if (invalid.child)
                    invalid.child->visit(*this);
            }
        } collect{{}, syntaxes, m_constraintLoopBindings, {}};

        (void)m_symbolIndexer.getScopesForSyntax(*declaration, getCompilation().get());
        for (auto* symbol : m_symbolIndexer.getSymbols(declaration)) {
            if (auto* constraint = symbol->as_if<ast::ConstraintBlockSymbol>())
                constraint->getConstraints().visit(collect);
        }
    }
    auto it = m_constraintLoopBindings.find(token.location());
    return it == m_constraintLoopBindings.end() ? nullptr : &it->second;
}

const ast::Symbol* ShallowAnalysis::getExpressionTargetSymbol(
    const syntax::ExpressionSyntax& expression) const {
    auto* parent = expression.parent.get();
    if (!parent)
        return nullptr;

    if (auto* parens = parent->as_if<syntax::ParenthesizedExpressionSyntax>();
        parens && parens->expression == &expression)
        return getExpressionTargetSymbol(*parens);

    if (auto* tagged = parent->as_if<syntax::TaggedUnionExpressionSyntax>();
        tagged && tagged->expr == &expression) {
        auto members = getPatternBindings(tagged->member, *tagged);
        return members && !members->empty() ? members->back() : nullptr;
    }

    if (auto* assignment = parent->as_if<syntax::BinaryExpressionSyntax>();
        assignment && assignment->right.get() == &expression &&
        syntax::SyntaxFacts::isAssignmentOperator(assignment->kind)) {
        const auto last = assignment->left->getLastToken();
        if (last.kind != parsing::TokenKind::CloseBracket)
            return getSymbolAtToken(syntaxes.getTokenAt(last.location()));

        if (const auto* scope = getScopeAt(assignment->left->getFirstToken().location())) {
            ast::ASTContext context(*scope, ast::LookupLocation::max);
            const auto& target = ast::Expression::bind(*assignment->left, context);
            if (!target.bad())
                return target.type.get();
        }
        return nullptr;
    }

    if (auto* value = parent->as_if<syntax::EqualsValueClauseSyntax>();
        value && value->expr.get() == &expression && value->parent) {
        if (auto* declarator = value->parent->as_if<syntax::DeclaratorSyntax>())
            return getSymbolAtToken(&declarator->name);
    }

    if (auto* statement = parent->as_if<syntax::ReturnStatementSyntax>();
        statement && statement->returnValue == &expression) {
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
                    if (item == &expression) {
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
        item && item->expr.get() == &expression && item->parent && item->parent->parent) {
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
        sequence && sequence->expr.get() == &expression) {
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

    auto formals = getArgumentFormals(*arguments);
    if (!formals)
        return nullptr;

    if (auto* named = argument->as_if<syntax::NamedArgumentSyntax>()) {
        auto index = formals->indexOf(named->name.valueText());
        return index ? (*formals)[*index] : nullptr;
    }

    for (size_t index = 0; index < arguments->parameters.size(); index++) {
        if (arguments->parameters[index] == argument)
            return index < formals->size() ? (*formals)[index] : nullptr;
    }
    return nullptr;
}

const ast::Type* ShallowAnalysis::getConstructedType(
    const syntax::NewClassExpressionSyntax& expression) const {
    const ast::Symbol* target = nullptr;
    if (auto* scoped = expression.scopedNew->as_if<syntax::ScopedNameSyntax>()) {
        const auto* leftToken = scoped->left->getLastTokenPtr();
        if (leftToken && leftToken->kind == parsing::TokenKind::SuperKeyword) {
            auto scopes =
                m_symbolIndexer.getScopesForSyntax(expression, getCompilation().get());
            if (scopes.empty())
                return nullptr;

            const auto* containingClass = ast::Lookup::getContainingClass(*scopes.back()).first;
            const auto* baseType = containingClass ? containingClass->getBaseClass() : nullptr;
            return baseType ? &baseType->getCanonicalType() : nullptr;
        }
        target = getSymbolAtToken(leftToken);
    }
    else {
        target = getExpressionTargetSymbol(expression);
    }
    const auto* type = target ? target->as_if<ast::Type>() : nullptr;
    if (auto* value = target ? target->as_if<ast::ValueSymbol>() : nullptr)
        type = &value->getType();
    return type ? &type->getCanonicalType() : nullptr;
}

const ast::Type* ShallowAnalysis::getNewCompletionTarget(const parsing::Token& keywordPrefix) const {
    const auto* node = syntaxes.getTokenParent(&keywordPrefix);
    if (!node || !node->parent)
        return nullptr;
    if (const auto* constructed = node->parent->as_if<syntax::NewClassExpressionSyntax>())
        return getConstructedType(*constructed);

    const auto* name = node->as_if<syntax::IdentifierNameSyntax>();
    if (!name || name->identifier != keywordPrefix)
        return nullptr;
    const syntax::ExpressionSyntax* incomplete = name;
    if (const auto* call = name->parent->as_if<syntax::InvocationExpressionSyntax>();
        call && call->left == name)
        incomplete = call;

    const auto* target = getExpressionTargetSymbol(*incomplete);
    const auto* type = target ? target->as_if<ast::Type>() : nullptr;
    if (const auto* value = target ? target->as_if<ast::ValueSymbol>() : nullptr)
        type = &value->getType();
    return type ? &type->getCanonicalType() : nullptr;
}

size_t ShallowAnalysis::CallFormals::size() const {
    return std::visit([](auto arguments) { return arguments.size(); }, entries);
}

const ast::Symbol* ShallowAnalysis::CallFormals::operator[](size_t index) const {
    return std::visit([index](auto arguments) -> const ast::Symbol* { return arguments[index]; },
                      entries);
}

std::optional<size_t> ShallowAnalysis::CallFormals::indexOf(std::string_view name) const {
    return std::visit([name](auto arguments) -> std::optional<size_t> {
        auto found = std::ranges::find(arguments, name, [](const auto* formal) { return formal->name; });
        if (found == arguments.end())
            return std::nullopt;
        return size_t(found - arguments.begin());
    }, entries);
}

std::optional<ShallowAnalysis::CallFormals> ShallowAnalysis::getCallableFormals(
    const ast::Symbol& target) {
    switch (target.kind) {
        case ast::SymbolKind::Subroutine: {
            const auto& subroutine = target.as<ast::SubroutineSymbol>();
            if (const auto* prototype = subroutine.getPrototype();
                prototype && prototype->flags.has(ast::MethodFlags::InterfaceExtern)) {
                return CallFormals(prototype->getArguments());
            }
            return CallFormals(subroutine.getArguments());
        }
        case ast::SymbolKind::MethodPrototype:
            return CallFormals(target.as<ast::MethodPrototypeSymbol>().getArguments());
        case ast::SymbolKind::Property:
            return CallFormals(target.as<ast::PropertySymbol>().ports);
        case ast::SymbolKind::Sequence:
            return CallFormals(target.as<ast::SequenceSymbol>().ports);
        case ast::SymbolKind::LetDecl:
            return CallFormals(target.as<ast::LetDeclSymbol>().ports);
        case ast::SymbolKind::RandSeqProduction:
            return CallFormals(target.as<ast::RandSeqProductionSymbol>().arguments);
        default:
            return std::nullopt;
    }
}

std::optional<ShallowAnalysis::CallFormals> ShallowAnalysis::getArgumentFormals(
    const syntax::ArgumentListSyntax& arguments) const {
    if (!arguments.parent)
        return std::nullopt;

    if (auto* call = arguments.parent->as_if<syntax::InvocationExpressionSyntax>()) {
        auto* target = getSymbolAtToken(call->left->getLastTokenPtr());
        if (target) {
            if (auto formals = getCallableFormals(*target))
                return formals;
        }
        if (target && target->kind == ast::SymbolKind::Variable) {
            // An unqualified recursive call can initially resolve to the implicit
            // return variable in the body of a non-void function.
            auto* scope = target->getParentScope();
            auto* function = scope ? scope->asSymbol().as_if<ast::SubroutineSymbol>() : nullptr;
            if (function && function->returnValVar == target)
                return CallFormals(function->getArguments());
        }
    }
    else if (auto* constructor = arguments.parent->as_if<syntax::NewClassExpressionSyntax>()) {
        if (auto* type = getConstructedType(*constructor)) {
            if (auto* group = type->as_if<ast::CovergroupType>())
                return CallFormals(group->getArguments());
            if (auto* classType = type->as_if<ast::ClassType>()) {
                if (auto* method = classType->getConstructor())
                    return CallFormals(method->getArguments());
            }
        }
    }
    else if (const auto* item = arguments.parent->as_if<syntax::RsProdItemSyntax>()) {
        if (const auto* production = getSymbolAtToken(&item->name))
            return getCallableFormals(*production);
    }
    return std::nullopt;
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
            // Only an unqualified identifier can name a struct field in a
            // key. Qualified keys must resolve through ordinary type lookup.
            if (isKey && !allowIncompleteKey && item->key->kind != syntax::SyntaxKind::IdentifierName)
                return nullptr;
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
        if (!array || !array->sourceGenvar)
            continue;

        if (!elaboration.source)
            elaboration.source = array->sourceGenvar;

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

const ast::Scope* ShallowAnalysis::getDeclaredAggregateScope(
    const syntax::StructUnionTypeSyntax& type) const {
    const auto* owner = type.parent.get();
    if (!owner)
        return nullptr;

    const auto findAggregate = [&](const ast::Symbol& symbol) -> const ast::Scope* {
        const auto* declared = symbol.as_if<ast::Type>();
        if (const auto* value = symbol.as_if<ast::ValueSymbol>())
            declared = &value->getType();
        else if (const auto* port = symbol.as_if<ast::PortSymbol>())
            declared = &port->getType();
        for (; declared; declared = declared->getArrayElementType()) {
            const auto& canonical = declared->getCanonicalType();
            if (canonical.getSyntax() == &type && (canonical.isStruct() || canonical.isUnion()))
                return &canonical.as<ast::Scope>();
        }
        return nullptr;
    };

    const auto findForDeclaration = [&](const syntax::SyntaxNode& declaration) -> const ast::Scope* {
        for (const auto* symbol : m_symbolIndexer.getSymbols(&declaration)) {
            if (const auto* scope = findAggregate(*symbol))
                return scope;
        }
        return nullptr;
    };

    const auto findForDeclarators = [&](const auto& declarators) -> const ast::Scope* {
        for (const auto* declaration : declarators) {
            if (const auto* scope = findForDeclaration(*declaration))
                return scope;
        }
        return nullptr;
    };

    // If the aggregate belongs to a generic class that has not been queried before,
    // materialize its normal query specialization before looking for its declarators.
    m_symbolIndexer.getScopesForSyntax(*owner, getCompilation().get());
    if (const auto* data = owner->as_if<syntax::DataDeclarationSyntax>())
        return findForDeclarators(data->declarators);
    if (const auto* net = owner->as_if<syntax::NetDeclarationSyntax>())
        return findForDeclarators(net->declarators);
    if (const auto* parameter = owner->as_if<syntax::ParameterDeclarationSyntax>())
        return findForDeclarators(parameter->declarators);
    if (const auto* local = owner->as_if<syntax::LocalVariableDeclarationSyntax>())
        return findForDeclarators(local->declarators);
    if (const auto* port = owner->as_if<syntax::FunctionPortSyntax>())
        return findForDeclaration(*port->declarator);
    if (const auto* port = owner->parent ? owner->parent->as_if<syntax::ImplicitAnsiPortSyntax>()
                                         : nullptr) {
        return findForDeclaration(*port->declarator);
    }
    if (const auto* member = owner->as_if<syntax::StructUnionMemberSyntax>()) {
        const auto* outer = member->parent ? member->parent->as_if<syntax::StructUnionTypeSyntax>()
                                            : nullptr;
        const auto* scope = outer ? getDeclaredAggregateScope(*outer) : nullptr;
        if (scope) {
            for (const auto* declaration : member->declarators) {
                if (const auto* symbol = scope->find(declaration->name.valueText());
                    symbol && symbol->getSyntax() == declaration) {
                    if (const auto* aggregate = findAggregate(*symbol))
                        return aggregate;
                }
            }
        }
        return nullptr;
    }
    return findForDeclaration(*owner);
}

std::optional<ShallowAnalysis::ExternFormalBinding> ShallowAnalysis::getExternFormalBinding(
    const parsing::Token& token, const syntax::SyntaxNode& syntax) const {
    const auto* header = &syntax;
    while (header && !syntax::ModuleHeaderSyntax::isKind(header->kind)) {
        if (syntax::ModuleDeclarationSyntax::isKind(header->kind))
            return {};
        header = header->parent.get();
    }
    const auto* prototype = header && header->parent
                                ? header->parent->as_if<syntax::ExternModuleDeclSyntax>()
                                : nullptr;
    if (!prototype || token.kind != parsing::TokenKind::Identifier || prototype->header->name == token)
        return {};

    auto& compilation = *getCompilation();
    const auto resolved = compilation.tryGetDefinition(prototype->header->name.valueText(),
                                                        compilation.getRoot());
    const auto* definition = resolved.definition ? resolved.definition->as_if<ast::DefinitionSymbol>()
                                                  : nullptr;
    if (!definition || !definition->getSyntax() || !definition->getParentScope())
        return {};
    const auto* matched = compilation.getExternDefinition(definition->name,
                                                           *definition->getParentScope());
    if (matched != prototype &&
        (!matched || matched->kind != syntax::SyntaxKind::ExternModuleDecl ||
         !sameDeclarationLocation(matched->as<syntax::ExternModuleDeclSyntax>().header->name.location(),
                                  prototype->header->name.location(), m_sourceManager)))
        return {};

    const auto& implementation = definition->getSyntax()->as<syntax::ModuleDeclarationSyntax>();
    const bool usesPrototype = implementation.header->ports &&
        implementation.header->ports->kind == syntax::SyntaxKind::WildcardPortList;

    auto prototypeDeclaration = [&](const ast::InstanceBodySymbol& body, const ast::Symbol* symbol)
        -> std::optional<ExternFormalBinding> {
        if (!symbol)
            return {};
        const auto location = getReferenceDeclarationLocation(*symbol);
        const bool isParameter = std::ranges::any_of(definition->parameters, [&](const auto& formal) {
            return formal.isPortParam && formal.name == symbol->name &&
                   sameDeclarationLocation(formal.location, location, m_sourceManager);
        });
        if (!isParameter) {
            const auto* port = body.findPort(symbol->name);
            if (const auto* data = port ? port->as_if<ast::PortSymbol>() : nullptr;
                data && data->internalSymbol && !getExplicitNonAnsiPort(*data))
                port = data->internalSymbol;
            if (!port || !sameDeclarationLocation(getReferenceDeclarationLocation(*port), location,
                                                  m_sourceManager))
                return {};
            symbol = port;
        }

        auto formals = [=](const syntax::ModuleHeaderSyntax& source) -> const syntax::SyntaxNode* {
            if (isParameter)
                return source.parameters;
            return source.ports;
        };
        const auto* originalFormals = formals(*prototype->header);
        const auto* boundFormals = usesPrototype ? originalFormals : formals(*implementation.header);
        if (!originalFormals || !boundFormals ||
            (originalFormals != boundFormals && !originalFormals->isEquivalentTo(*boundFormals)))
            return {};
        auto original = originalFormals->tokens_begin();
        for (auto bound = boundFormals->tokens_begin(); bound != boundFormals->tokens_end();
             ++bound, ++original) {
            if (!sameDeclarationLocation((*bound).location(), location, m_sourceManager))
                continue;
            const auto* name = syntaxes.getTokenAt((*original).location());
            const auto* node = name ? syntaxes.getTokenParent(name) : nullptr;
            if (node && name->valueText() == symbol->name)
                return ExternFormalBinding{symbol, node, *name};
            break;
        }
        return {};
    };

    auto bind = [&](const ast::InstanceBodySymbol& body) -> std::optional<ExternFormalBinding> {
        const auto* named = body.find(token.valueText());
        if (!named)
            named = body.findPort(token.valueText());
        if (auto declaration = prototypeDeclaration(body, named);
            declaration && declaration->prototypeName.location() == token.location())
            return declaration;
        const auto* name = findNameSyntax(syntax);
        if (!name)
            return {};
        ast::LookupResult lookup;
        ast::ASTContext context(body, ast::LookupLocation::max);
        ast::Lookup::name(*name, context, ast::LookupFlags::NoUndeclaredError, lookup);
        if (!lookup.hasError() && lookup.selectors.empty())
            return prototypeDeclaration(body, lookup.found);
        return {};
    };

    for (const auto* scope : m_symbolIndexer.getScopesForSyntax(implementation, &compilation)) {
        const auto* body = scope->asSymbol().as_if<ast::InstanceBodySymbol>();
        if (body && &body->getDefinition() == definition)
            return bind(*body);
    }
    // Reuse a top instance if present in a separate provider buffer.
    for (const auto* instance : compilation.getRoot().topInstances) {
        if (&instance->getDefinition() == definition)
            return bind(instance->body);
    }
    return {};
}

slang::SmallVector<const ast::Symbol*, 2> ShallowAnalysis::getSymbolsAtToken(
    const parsing::Token* declTok, const syntax::SyntaxNode* parent) const {
    slang::SmallVector<const ast::Symbol*, 2> symbols;
    auto addSymbol = [&](const ast::Symbol* symbol) {
        auto addOne = [&](const ast::Symbol* candidate) {
            if (!candidate)
                return;

            if (candidate->kind == ast::SymbolKind::Genvar) {
                if (auto* elaboration = getGenvarElaborationAtToken(declTok))
                    candidate = elaboration->source;
            }

            if (const auto* value = candidate->as_if<ast::VariableSymbol>();
                value && value->flags.has(ast::VariableFlags::CompilerGenerated)) {
                const auto* scope = value->getParentScope();
                const auto* rule = scope ? scope->asSymbol().getSyntax() : nullptr;
                if (rule && rule->kind == syntax::SyntaxKind::RsRule) {
                    const auto* production = scope->asSymbol().getParentScope();
                    const auto* sequence = production ? production->asSymbol().getParentScope()
                                                      : nullptr;
                    const auto* source = sequence ? sequence->find(value->name) : nullptr;
                    if (source && source->kind == ast::SymbolKind::RandSeqProduction)
                        candidate = source;
                }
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
            case ast::SymbolKind::Instance:
                addOne(getSourceNamedInstance(symbol));
                break;
            case ast::SymbolKind::Port: {
                // A separately named external port is a declaration of its own.
                auto& port = symbol->as<ast::PortSymbol>();
                addOne(port.internalSymbol && !getExplicitNonAnsiPort(port) ? port.internalSymbol
                                                                           : symbol);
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

    auto syntax = parent ? parent : syntaxes.getTokenParent(declTok);
    // Note: SuperHandle nodes can cause issues in symbol lookup
    if (!syntax || syntax->kind == syntax::SyntaxKind::SuperHandle) {
        return symbols;
    }

    if (const auto* forward = syntax->as_if<syntax::ForwardTypedefDeclarationSyntax>();
        forward && forward->name == *declTok) {
        for (const auto* scope : m_symbolIndexer.getScopesForSyntax(*forward,
                                                                   getCompilation().get())) {
            const auto* target = scope->find(forward->name.valueText());
            if (!target)
                continue;
            for (auto* decl = getFirstForwardTypedef(*target); decl;
                 decl = decl->getNextForwardDecl()) {
                if (decl->getSyntax() == forward) {
                    addSymbol(target);
                    break;
                }
            }
        }
        return symbols;
    }

    if (const auto* declaration = syntax->as_if<syntax::DeclaratorSyntax>();
        declaration && declaration->name == *declTok && declaration->parent &&
        declaration->parent->kind == syntax::SyntaxKind::StructUnionMember &&
        declaration->parent->parent) {
        if (const auto* aggregate = declaration->parent->parent->as_if<syntax::StructUnionTypeSyntax>()) {
            if (const auto* scope = getDeclaredAggregateScope(*aggregate)) {
                if (const auto* field = scope->find(declTok->valueText());
                    field && field->kind == ast::SymbolKind::Field && field->getSyntax() == declaration) {
                    addSymbol(field);
                    return symbols;
                }
            }
        }
    }

    if (auto binding = getBindSymbolsAtToken(*declTok, *syntax))
        return std::move(*binding);

    if (auto configured = getConfigSymbolsAtToken(*declTok, *syntax))
        return std::move(*configured);

    const auto* header = syntax->as_if<syntax::ModuleHeaderSyntax>();
    const auto* endName = syntax->as_if<syntax::NamedBlockClauseSyntax>();
    if (((header && header->name == *declTok) || (endName && endName->name == *declTok)) &&
        syntax->parent && syntax->parent->kind != syntax::SyntaxKind::PackageDeclaration) {
        if (const auto* declaration = syntax->parent->as_if<syntax::ModuleDeclarationSyntax>()) {
            auto& compilation = *getCompilation();
            for (const auto* scope : m_symbolIndexer.getScopesForSyntax(*declaration, &compilation))
                addSymbol(compilation.getDefinition(*scope, *declaration));
            // Compilation-unit definitions can be recovered by syntax even without a body scope.
            if (symbols.empty())
                addSymbol(compilation.getDefinition(compilation.getRoot(), *declaration));
            return symbols;
        }
    }

    const auto* group = syntax->as_if<syntax::CovergroupDeclarationSyntax>();
    const auto* endGroup = syntax->as_if<syntax::NamedBlockClauseSyntax>();
    if (!group && endGroup && endGroup->parent)
        group = endGroup->parent->as_if<syntax::CovergroupDeclarationSyntax>();
    if (group && ((syntax == group && group->name == *declTok) ||
                  (endGroup && endGroup->name == *declTok))) {
        // Resolve the declared type, even if the enclosing generic class has yet to be queried.
        m_symbolIndexer.getScopesForSyntax(*group, getCompilation().get());
        for (const auto* candidate : m_symbolIndexer.getSymbols(group)) {
            const auto* declared = candidate->as_if<ast::CovergroupType>();
            if (!declared)
                continue;
            if (syntax == group && group->extends) {
                const auto* base = declared->getBaseGroup();
                declared = base ? base->as_if<ast::CovergroupType>() : nullptr;
            }
            if (declared)
                addSymbol(&covergroupNameSymbol(*declared));
        }
        if (!symbols.empty() || group->extends)
            return symbols;
    }

    if (const auto* target = syntax->as_if<syntax::IdWithExprCoverageBinInitializerSyntax>();
        target && target->id == *declTok) {
        for (const auto* scope : m_symbolIndexer.getScopesForSyntax(*syntax, getCompilation().get())) {
            const auto& owner = scope->asSymbol();
            if (owner.kind == ast::SymbolKind::Coverpoint && owner.name == declTok->valueText())
                addSymbol(&owner);
        }
        return symbols;
    }

    if (declTok->valueText() == "item") {
        if (const auto* bin = getCoverageWithBin(syntax, declTok->location())) {
            if (const auto* expression = bin->getWithExpr()) {
                expression->visitSymbolReferences([&](const auto& reference, const auto& symbol) {
                    if (symbol.kind == ast::SymbolKind::Iterator && symbol.name == "item" &&
                        reference.sourceRange == declTok->range()) {
                        addSymbol(&symbol);
                    }
                });
            }
            if (!symbols.empty())
                return symbols;
        }
    }

    const auto* start = syntax->as_if<syntax::RandSequenceStatementSyntax>();
    const auto* item = syntax->as_if<syntax::RsProdItemSyntax>();
    if ((start && start->firstProduction == *declTok) || (item && item->name == *declTok)) {
        for (const auto* scope : m_symbolIndexer.getScopesForSyntax(*syntax, getCompilation().get())) {
            // Rule result variables live in the rule block. Production items, however, are
            // resolved from the enclosing production, as in createProdItem.
            for (; scope; scope = scope->asSymbol().getParentScope()) {
                const auto* owner = scope->asSymbol().getSyntax();
                if (!owner || (owner->kind != syntax::SyntaxKind::RandSequenceStatement &&
                               owner->kind != syntax::SyntaxKind::Production)) {
                    continue;
                }
                const auto* symbol = scope->lookupName(declTok->valueText(), ast::LookupLocation::max,
                                                       ast::LookupFlags::AllowDeclaredAfter);
                if (symbol && symbol->kind == ast::SymbolKind::RandSeqProduction)
                    addSymbol(symbol);
                break;
            }
        }
        return symbols;
    }

    if (const auto* reference = syntax->as_if<syntax::DefaultClockingReferenceSyntax>();
        reference && reference->name == *declTok) {
        auto& compilation = *getCompilation();
        for (const auto* scope : m_symbolIndexer.getScopesForSyntax(*syntax, &compilation)) {
            const auto* resolved = compilation.getDefaultClocking(*scope);
            if (!resolved || resolved->name != reference->name.valueText())
                resolved = scope->lookupName(reference->name.valueText());
            if (resolved && resolved->kind == ast::SymbolKind::ClockingBlock)
                addSymbol(resolved);
        }
        return symbols;
    }

    if (auto bindings = getImplicitClockingSignals(*declTok); !bindings.empty()) {
        for (const auto& binding : bindings)
            addSymbol(binding.source);
        return symbols;
    }

    const auto* udpInitial = syntax->as_if<syntax::UdpInitialStmtSyntax>();
    const auto* udpReg = syntax->as_if<syntax::UdpOutputPortDeclSyntax>();
    if ((udpInitial && udpInitial->name == *declTok) ||
        (udpReg && udpReg->reg && !udpReg->keyword && udpReg->name == *declTok)) {
        const auto* body = syntax->parent.get();
        const auto* declaration = body && body->parent
                                      ? body->parent->as_if<syntax::UdpDeclarationSyntax>()
                                      : nullptr;
        if (declaration) {
            for (const auto* owner : m_symbolIndexer.getSymbols(declaration)) {
                const auto* primitive = owner->as_if<ast::PrimitiveSymbol>();
                if (!primitive || primitive->ports.empty())
                    continue;
                const auto* output = primitive->ports.front();
                if (output->direction == ast::PrimitivePortDirection::OutReg &&
                    output->name == declTok->valueText()) {
                    addSymbol(output);
                }
            }
        }
        return symbols;
    }

    if (const auto* hierarchy = syntax->as_if<syntax::HierarchyInstantiationSyntax>();
        hierarchy && *declTok == hierarchy->type) {
        for (const auto* instance : hierarchy->instances) {
            if (const auto* checker = getCheckerInstance(*instance))
                addSymbol(&checker->body.checker);
        }
        if (!symbols.empty())
            return symbols;

        for (auto* symbol : m_symbolIndexer.getSymbols(declTok)) {
            if (symbol->kind == ast::SymbolKind::Definition ||
                symbol->kind == ast::SymbolKind::Primitive)
                addSymbol(symbol);
        }
        if (symbols.empty()) {
            auto& compilation = *getCompilation();
            auto scopes = m_symbolIndexer.getScopesForSyntax(*syntax, &compilation);
            if (scopes.empty())
                scopes.push_back(&compilation.getRoot());
            for (auto* scope : scopes)
                addSymbol(compilation.tryGetDefinition(declTok->valueText(), *scope).definition);
        }
        return symbols;
    }

    if (const auto* connection = syntax->as_if<syntax::NamedPortConnectionSyntax>();
        connection && *declTok == connection->name && syntax->parent) {
        const auto* instance = syntax->parent->as_if<syntax::HierarchicalInstanceSyntax>();
        const auto* checkerInstance = instance ? getCheckerInstance(*instance) : nullptr;
        if (checkerInstance) {
            const auto name = connection->name.valueText();
            const auto& ports = checkerInstance->body.checker.ports;
            auto formal = std::ranges::find_if(ports, [name](const auto* port) {
                return port->name == name;
            });
            if (formal == ports.end())
                return symbols;
            if (!connection->openParen) {
                if (const auto* scope = checkerInstance->getParentScope())
                    addSymbol(scope->lookupName(name, ast::LookupLocation::after(*checkerInstance)));
            }
            addSymbol(*formal);
            return symbols;
        }
    }

    if (const auto* dpiExport = syntax->as_if<syntax::DPIExportSyntax>()) {
        if (*declTok != dpiExport->name)
            return symbols;

        const auto expected = dpiExport->functionOrTask.kind == parsing::TokenKind::TaskKeyword
                                  ? ast::SubroutineKind::Task : ast::SubroutineKind::Function;
        for (auto* scope : m_symbolIndexer.getScopesForSyntax(*syntax, getCompilation().get())) {
            const auto* symbol = scope->find(dpiExport->name.valueText());
            const auto* subroutine = symbol ? symbol->as_if<ast::SubroutineSymbol>() : nullptr;
            if (subroutine && subroutine->subroutineKind == expected &&
                subroutine->getParentScope() == scope &&
                !subroutine->flags.has(ast::MethodFlags::DPIImport)) {
                addSymbol(subroutine);
            }
        }
        return symbols;
    }

    if (auto site = getRandomizeSite(*syntax, declTok->location())) {
        if (auto found = site->call->bindings.find(declTok->location());
            found != site->call->bindings.end()) {
            addSymbol(found->second);
            return symbols;
        }
        if (site->region != RandomizeRegion::Body)
            return symbols;
    }

    if (auto* named = syntax->as_if<syntax::NamedArgumentSyntax>();
        named && *declTok == named->name && named->parent) {
        if (auto* arguments = named->parent->as_if<syntax::ArgumentListSyntax>()) {
            if (auto formals = getArgumentFormals(*arguments)) {
                if (auto index = formals->indexOf(named->name.valueText())) {
                    const auto* formal = (*formals)[*index];
                    // Prototype stubs and synthesized methods copy the parameters
                    // and link their types back to the source declarations.
                    while (formal->kind == ast::SymbolKind::FormalArgument && !formal->getSyntax()) {
                        const auto* linked = formal->getDeclaredType()->getLinkedSymbol();
                        const auto* source = linked ? linked->as_if<ast::FormalArgumentSymbol>()
                                                    : nullptr;
                        if (!source || source->location != formal->location ||
                            source->name != formal->name)
                            break;
                        formal = source;
                    }
                    addSymbol(formal);
                }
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
            const auto* type = getConstructedType(*constructor);
            if (const auto* classType = type ? type->as_if<ast::ClassType>() : nullptr)
                addSymbol(classType->getConstructor());
            return symbols;
        }
    }

    const auto* enclosingMember = declTok->kind == parsing::TokenKind::Identifier ? syntax : nullptr;
    while (enclosingMember && !syntax::MemberSyntax::isKind(enclosingMember->kind) &&
           !syntax::StatementSyntax::isKind(enclosingMember->kind)) {
        enclosingMember = enclosingMember->parent;
    }
    if (const auto* selection = enclosingMember
                                    ? enclosingMember->as_if<syntax::BinsSelectionSyntax>()
                                    : nullptr) {
        struct CrossReferences : ast::ASTVisitor<CrossReferences, ast::VisitFlags::Expressions |
                                                                 ast::VisitFlags::Bad> {
            const parsing::Token& token;
            const ast::Scope& body;
            const ast::CoverCrossSymbol& cross;
            const ast::Symbol* bound = nullptr;

            CrossReferences(const parsing::Token& token, const ast::Scope& body,
                            const ast::CoverCrossSymbol& cross) :
                token(token), body(body), cross(cross) {}

            void handle(const ast::ConditionBinsSelectExpr& select) {
                using ConditionSyntax = syntax::BinsSelectConditionExprSyntax;
                const auto* condition = select.syntax ? select.syntax->as_if<ConditionSyntax>()
                                                      : nullptr;
                if (!condition)
                    return;
                if (condition->name->getLastToken() == token) {
                    bound = &select.target;
                }
                else if (const auto* scoped = condition->name->as_if<syntax::ScopedNameSyntax>();
                         scoped && scoped->left->getLastToken() == token &&
                         select.target.kind == ast::SymbolKind::CoverageBin) {
                    bound = &select.target.getParentScope()->asSymbol();
                }
            }

            void handle(const ast::BinSelectWithFilterExpr& select) {
                if (!select.filter.sourceRange.contains(token.location())) {
                    select.expr.visit(*this);
                    return;
                }
                select.filter.visitSymbolReferences([&](const ast::Expression& expression,
                                                        const ast::Symbol& symbol) {
                    if (expression.sourceRange.end() != token.range().end() ||
                        symbol.name != token.valueText())
                        return;
                    bound = &symbol;
                    if (symbol.kind != ast::SymbolKind::Iterator ||
                        symbol.getParentScope() != &body)
                        return;
                    for (const auto* point : cross.targets) {
                        if (point->location == symbol.location && point->name == symbol.name) {
                            bound = point;
                            break;
                        }
                    }
                });
            }

            void handle(const ast::InvalidBinsSelectExpr& select) {
                if (select.child)
                    select.child->visit(*this);
            }
        };

        m_symbolIndexer.getScopesForSyntax(*selection, getCompilation().get());
        for (const auto* symbol : m_symbolIndexer.getSymbols(selection)) {
            const auto* bin = symbol->as_if<ast::CoverageBinSymbol>();
            const auto* body = bin ? bin->getParentScope() : nullptr;
            const auto* crossScope = body ? body->asSymbol().getParentScope() : nullptr;
            const auto* cross = crossScope ? crossScope->asSymbol().as_if<ast::CoverCrossSymbol>()
                                           : nullptr;
            if (const auto* expression = cross ? bin->getCrossSelectExpr() : nullptr) {
                CrossReferences resolver(*declTok, *body, *cross);
                expression->visit(resolver);
                addSymbol(resolver.bound);
            }
        }
        if (!symbols.empty())
            return symbols;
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
                const auto* scope = point.getParentScope();
                for (auto* current = scope; current;
                     current = current->asSymbol().getParentScope()) {
                    const auto* checker = current->asSymbol().as_if<ast::CheckerInstanceBodySymbol>();
                    if (!checker)
                        continue;

                    // Elaboration substitutes the connection in the initializer. A written
                    // use in the checker still names its source port, even with many instances.
                    const auto* lexical = scope->lookupName(declTok->valueText(),
                                                            ast::LookupLocation::before(point));
                    if (lexical) {
                        for (const auto* port : checker->checker.ports) {
                            if (symbolsMatch(port, lexical)) {
                                addSymbol(port);
                                return;
                            }
                        }
                    }
                    break;
                }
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
                    else if (target && target->kind != ast::SymbolKind::CoverCross) {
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

    if (const auto* parameter = syntax->as_if<syntax::NamedParamAssignmentSyntax>();
        parameter && *declTok == parameter->name && parameter->parent &&
        parameter->parent->parent) {
        if (const auto* className =
                parameter->parent->parent->as_if<syntax::ClassNameSyntax>()) {
            auto compilation = getCompilation();
            auto scopes = m_symbolIndexer.getScopesForSyntax(*className, compilation.get());
            if (scopes.empty())
                scopes.push_back(&compilation->getRoot().as<ast::Scope>());
            for (const auto* scope : scopes) {
                ast::ASTContext context(*scope, ast::LookupLocation::max);
                const auto* generic = findGenericClass(*className, context);
                if (!generic)
                    continue;
                const auto declarations = generic->getParameterDecls();
                const auto declaration = std::ranges::find(
                    declarations, declTok->valueText(), &ast::DefinitionSymbol::ParameterDecl::name);
                if (declaration == declarations.end() || declaration->isLocalParam)
                    continue;
                const auto* type = generic->getSpecialization(context, *className->parameters)
                                       .as_if<ast::ClassType>();
                if (!type)
                    type = generic->getInvalidSpecialization(context).as_if<ast::ClassType>();
                if (type)
                    addSymbol(type->find(declaration->name));
            }
            return symbols;
        }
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
    else if (const auto* bound = getConstraintLoopBindings(*declTok, *syntax)) {
        for (auto* symbol : *bound)
            addSymbol(symbol);
        return symbols;
    }
    else if (auto bound = getPatternBindings(*declTok, *syntax)) {
        for (auto* symbol : *bound)
            addSymbol(symbol);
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
            if (auto* iterator = receiver->as_if<ast::IteratorSymbol>();
                iterator && name == iterator->indexMethodName)
                return true;
            if (auto* receiverScope = getScopeFromSym(receiver))
                addSymbol(receiverScope->find(name));
        }
        return false;
    };

    if (syntax->kind == syntax::SyntaxKind::MemberAccessExpression) {
        auto& access = syntax->as<syntax::MemberAccessExpressionSyntax>();
        if (access.name == *declTok) {
            // Expression receivers, such as calls and conditionals, get their member
            // scope from the result type. Their final token need not name a symbol.
            if (const auto* receiver = getMemberReceiver(access.dot, false)) {
                if (auto* value = receiver->as_if<ast::NamedValueExpression>(); value) {
                    if (auto* iterator = value->symbol.as_if<ast::IteratorSymbol>();
                        iterator && access.name.valueText() == iterator->indexMethodName)
                        return symbols;
                }
                if (const auto* receiverScope = getScopeFromSym(receiver->type.get()))
                    addSymbol(receiverScope->find(access.name.valueText()));
            }
            if (symbols.empty() && recoverMembers(*access.left, access.name.valueText()))
                return symbols;
            if (!symbols.empty())
                return symbols;
        }
    }
    else if (syntax->kind == syntax::SyntaxKind::IdentifierName && syntax->parent) {
        auto scoped = syntax->parent->as_if<syntax::ScopedNameSyntax>();
        if (scoped && scoped->right == syntax &&
            scoped->separator.kind == parsing::TokenKind::Dot) {
            if (recoverMembers(*scoped->left, declTok->valueText()) || !symbols.empty())
                return symbols;
        }
    }

    auto* iteratorScope = getArrayIteratorScope(*syntax, declTok->location());
    auto scopes = iteratorScope
                      ? SmallVector<const ast::Scope*, 2>{iteratorScope}
                      : m_symbolIndexer.getScopesForSyntax(*syntax, getCompilation().get());

    // Finding the enclosing scope may have just materialized a generic class
    // specialization. Its formal and parameter declarations were not present
    // when the syntax index was first checked above.
    const auto* declarator = syntax->as_if<syntax::DeclaratorSyntax>();
    const auto* typeDeclarator = syntax->as_if<syntax::TypeAssignmentSyntax>();
    if ((declarator && declarator->name == *declTok) ||
        (typeDeclarator && typeDeclarator->name == *declTok)) {
        for (const auto* declaration : m_symbolIndexer.getSymbols(declTok)) {
            if (sameDeclarationLocation(getReferenceDeclarationLocation(*declaration),
                                        declTok->location(), m_sourceManager))
                addSymbol(declaration);
        }
        if (!symbols.empty())
            return symbols;
    }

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
        auto lookupLocation = ast::LookupLocation::max;
        if (scope->asSymbol().kind == ast::SymbolKind::ClockingBlock) {
            const auto& block = scope->asSymbol();
            lookupLocation = ast::LookupLocation::before(block);
            scope = block.getParentScope();
            if (!scope)
                return nullptr;
        }
        // Perform name lookup; this should be most gotos.
        auto nameSyntax = findNameSyntax(*syntax);
        if (!nameSyntax) {
            if (declTok->kind != parsing::TokenKind::Identifier ||
                syntax->kind == syntax::SyntaxKind::AttributeSpec) {
                return nullptr;
            }
            if (syntax->kind == syntax::SyntaxKind::DotMemberClause)
                return handleInterfacePortHeader(declTok, syntax, scope);
            if (auto* declarator = syntax->as_if<syntax::DeclaratorSyntax>();
                declarator && declarator->name == *declTok && declarator->parent &&
                declarator->parent->kind == syntax::SyntaxKind::LocalVariableDeclaration) {
                if (auto* local = getAssertionLocal(*scope, declTok->valueText(), declTok->location()))
                    return local;
            }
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

        ast::ASTContext context(*scope, lookupLocation);
        ast::LookupResult result;
        auto* call = nameSyntax->parent->as_if<syntax::InvocationExpressionSyntax>();
        auto flags = call && call->left == nameSyntax && call->arguments
                         ? ast::LookupFlags::AllowDeclaredAfter |
                               ast::LookupFlags::AlwaysAllowUpward
                         : bitmask<ast::LookupFlags>{};
        const syntax::SyntaxNode* operand = nameSyntax;
        while (operand->parent && operand->parent->kind == syntax::SyntaxKind::ScopedName)
            operand = operand->parent.get();
        if (operand->parent && operand->parent->kind == syntax::SyntaxKind::NamedType)
            operand = operand->parent.get();
        while (operand->parent && operand->parent->kind == syntax::SyntaxKind::ParenthesizedExpression)
            operand = operand->parent.get();
        const auto* typeRef = operand->parent
                                  ? operand->parent->as_if<syntax::TypeReferenceSyntax>()
                                  : nullptr;
        if (typeRef && typeRef->expr.get() == operand) {
            context.flags |= ast::ASTFlags::TypeOperator;
            if (scope->getCompilation().languageVersion() >= LanguageVersion::v1800_2023)
                flags |= ast::LookupFlags::AllowIncompleteForwardTypedefs |
                         ast::LookupFlags::TypeReference;
        }
        if (scope->asSymbol().kind == ast::SymbolKind::Property ||
            scope->asSymbol().kind == ast::SymbolKind::Sequence) {
            auto first = nameSyntax->getFirstToken();
            if (first.kind == parsing::TokenKind::Identifier) {
                if (auto* local = getAssertionLocal(*scope, first.valueText(), first.location())) {
                    ast::AssertionInstanceDetails locals;
                    locals.localVars.emplace(local->name, local);
                    context.assertionInstance = &locals;
                    ast::LookupResult localLookup;
                    if (ast::Lookup::findAssertionLocalVar(context, *nameSyntax, localLookup))
                        result = std::move(localLookup);
                    context.assertionInstance = nullptr;
                }
            }
        }
        if (!result.found)
            ast::Lookup::name(*nameSyntax, context,
                              flags | ast::LookupFlags::AllowDefaultGenericClassScope, result);
        if (!result.found && nameSyntax->kind == syntax::SyntaxKind::IdentifierName) {
            // A single identifier cannot perform the upward search of its dotted name.
            // Read the first segment of the actual resolved path when querying that identifier.
            const auto* qualified = nameSyntax->parent->as_if<syntax::ScopedNameSyntax>();
            if (qualified && qualified->left == nameSyntax &&
                qualified->separator.kind == parsing::TokenKind::Dot) {
                const auto* fullName = findNameSyntax(*qualified);
                ast::LookupResult hierarchical;
                if (fullName) {
                    ast::Lookup::name(*fullName, context,
                                      flags | ast::LookupFlags::AllowDefaultGenericClassScope,
                                      hierarchical);
                }
                if (hierarchical.found && !hierarchical.path.empty()) {
                    const auto* head = hierarchical.path.front().symbol.get();
                    if (head->name == declTok->valueText())
                        return head;
                }
            }
        }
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
    ast::ASTContext context(*scope, ast::LookupLocation::max);
    auto& expression = ast::Expression::bind(*receiver, context);
    return m_memberReceivers.emplace(&dot, &expression).first->second;
}

const ast::Type* ShallowAnalysis::getMemberReceiverType(const parsing::Token& dot,
                                                       bool macroOnly) const {
    const auto* receiver = getMemberReceiver(dot, macroOnly);
    return receiver ? receiver->type.get() : nullptr;
}

std::string_view ShallowAnalysis::getArrayIteratorIndexMethod(const parsing::Token& dot,
                                                             parsing::Token* declaration) const {
    const auto* parent = syntaxes.getTokenParent(&dot);
    const syntax::SyntaxNode* receiver = nullptr;
    if (auto* scoped = parent ? parent->as_if<syntax::ScopedNameSyntax>() : nullptr)
        receiver = scoped->left;
    else if (auto* member = parent ? parent->as_if<syntax::MemberAccessExpressionSyntax>() : nullptr)
        receiver = member->left;
    const auto* identifier = receiver ? receiver->as_if<syntax::IdentifierNameSyntax>() : nullptr;
    if (!identifier)
        return {};
    const auto receiverName = identifier->identifier.valueText();
    for (auto* node = parent; node; node = node->parent) {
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
        auto indexName = "index"sv;
        parsing::Token iteratorToken, indexToken;
        if (invocation && invocation->arguments && !invocation->arguments->parameters.empty()) {
            const auto& args = invocation->arguments->parameters;
            const auto* arg = args[0]->as_if<syntax::OrderedArgumentSyntax>();
            if (!arg || arg->expr->getFirstToken().kind != parsing::TokenKind::Identifier ||
                arg->expr->getFirstToken() != arg->expr->getLastToken())
                continue;
            iteratorToken = arg->expr->getFirstToken();
            iteratorName = iteratorToken.valueText();
            if (args.size() == 2 &&
                getCompilation()->languageVersion() >= LanguageVersion::v1800_2023) {
                const auto* index = args[1]->as_if<syntax::OrderedArgumentSyntax>();
                if (!index || index->expr->getFirstToken().kind != parsing::TokenKind::Identifier ||
                    index->expr->getFirstToken() != index->expr->getLastToken())
                    continue;
                indexToken = index->expr->getFirstToken();
                indexName = indexToken.valueText();
            }
        }
        if (receiverName != iteratorName)
            continue;
        if (const auto* scope = getArrayIteratorScope(*identifier,
                                                      identifier->identifier.location())) {
            const auto* symbol = scope->lookupName(receiverName);
            const auto* iterator = symbol ? symbol->as_if<ast::IteratorSymbol>() : nullptr;
            if (iterator) {
                if (iterator->indexMethodName == indexName &&
                    (!iteratorToken || iterator->location == iteratorToken.location())) {
                    if (declaration)
                        *declaration = indexToken;
                    return indexName;
                }
                // An enclosing iterator with the same spelling may be shadowed here.
                // Syntax recovery must not link the access to that declaration.
                continue;
            }
        }
        const auto methodToken = method.getLastToken();
        const auto* separator = syntaxes.getTokenBefore(methodToken.location());
        if (!separator || separator->kind != parsing::TokenKind::Dot)
            continue;
        const auto* type = getMemberReceiverType(*separator, false);
        if (!type)
            continue;
        const auto* builtin = getCompilation()->getSystemMethod(type->getCanonicalType().kind,
                                                                methodToken.valueText());
        if (builtin && builtin->withClauseMode == ast::SystemSubroutine::WithClauseMode::Iterator)
            return indexName;
    }
    return {};
}

const ast::Expression& ShallowAnalysis::bindArrayMethodCall(
    const syntax::ExpressionSyntax& syntax, const ast::Scope& scope) const {
    if (auto cached = m_arrayMethodCalls.find(&syntax); cached != m_arrayMethodCalls.end())
        return *cached->second;
    ast::ASTContext context(scope, ast::LookupLocation::max);
    auto& bound = ast::Expression::bind(syntax, context);
    return *m_arrayMethodCalls.emplace(&syntax, &bound).first->second;
}

std::optional<lsp::SignatureInformation> ShallowAnalysis::getArrayMethodSignature(
    const parsing::Token& dot, const ast::Type& receiver, const ast::SystemSubroutine& method,
    const SystemTaskDoc& docs) const {
    using Name = parsing::KnownSystemName;
    lsp::SignatureInformation signature{.documentation = std::string(docs.description),
                                        .parameters = std::vector<lsp::ParameterInformation>{}};

    if (method.withClauseMode != ast::SystemSubroutine::WithClauseMode::Iterator) {
        const auto* index = receiver.isAssociativeArray() ? receiver.getAssociativeIndexType()
                                                           : nullptr;
        if (!index)
            return {};
        auto parameter = fmt::format("{} index", getTypeString(*index));
        switch (method.knownNameId) {
            case Name::First:
            case Name::Last:
            case Name::Next:
            case Name::Prev:
                parameter.insert(0, "ref ");
                break;
            case Name::Exists:
                break;
            case Name::Delete:
                parameter = fmt::format("[{}]", parameter);
                break;
            default:
                return {};
        }
        const auto returnType = method.knownNameId == Name::Delete ? "void" : "int";
        signature.label = fmt::format("function {} array.{}({})", returnType, method.name,
                                      parameter);
        signature.parameters->push_back({.label = std::move(parameter)});
        return signature;
    }

    const auto* access = syntaxes.getTokenParent(&dot);
    const auto* expression = access ? access->as_if<syntax::ExpressionSyntax>() : nullptr;
    if (!expression)
        return {};
    const auto* invocation = expression->parent
                                 ? expression->parent->as_if<syntax::InvocationExpressionSyntax>()
                                 : nullptr;
    if (invocation && invocation->left == expression)
        expression = invocation;
    else
        invocation = nullptr;
    const auto* with = expression->parent
                           ? expression->parent->as_if<syntax::ArrayOrRandomizeMethodExpressionSyntax>()
                           : nullptr;
    if (with && with->method == expression)
        expression = with;
    else
        with = nullptr;

    const bool indexQueue = method.knownNameId == Name::FindIndex ||
                            method.knownNameId == Name::FindFirstIndex ||
                            method.knownNameId == Name::FindLastIndex ||
                            method.knownNameId == Name::UniqueIndex;
    const bool requiresWith = method.knownNameId == Name::Map || method.knownNameId == Name::Find ||
                              method.knownNameId == Name::FindFirst ||
                              method.knownNameId == Name::FindLast ||
                              (indexQueue && method.knownNameId != Name::UniqueIndex);

    std::string resultType;
    if (const auto* scope = getScopeAt(dot.location());
        scope && &scope->getCompilation() == getCompilation().get()) {
        const auto& bound = bindArrayMethodCall(*expression, *scope).unwrapImplicitConversions();
        if (auto* call = bound.as_if<ast::CallExpression>();
            call && call->getKnownSystemName() == method.knownNameId && !call->type->isError())
            resultType = getTypeString(*call->type);
    }
    if (resultType.empty()) {
        // An incomplete `with` expression does not yet determine the result.
        if (indexQueue) {
            const auto* index = receiver.isAssociativeArray() ? receiver.getAssociativeIndexType()
                                                               : &getCompilation()->getIntType();
            resultType = index ? getTypeString(*index) + "[$]" : "index_type[$]";
        }
        else {
            const auto prefixEnd = docs.signature.find(" array.");
            resultType = prefixEnd == std::string_view::npos
                             ? "result_type"
                             : docs.signature.substr(sizeof("function ") - 1,
                                                     prefixEnd - (sizeof("function ") - 1));
        }
    }

    const auto* arguments = invocation ? invocation->arguments : nullptr;
    const bool allowsIterators = with || requiresWith ||
                                 (arguments && (arguments->closeParen.isMissing() ||
                                                !arguments->parameters.empty()));
    std::string_view writtenParameters;
    if (allowsIterators) {
        signature.parameters->push_back({.label = std::string("iterator")});
        writtenParameters = "[iterator]";
        if (getCompilation()->languageVersion() >= LanguageVersion::v1800_2023) {
            signature.parameters->push_back({.label = std::string("index_method")});
            writtenParameters = "[iterator [, index_method]]";
        }
    }
    signature.label = fmt::format("function {} {}.{}({}){}", resultType,
                                  receiver.isQueue() ? "queue" : "array", method.name,
                                  writtenParameters,
                                  requiresWith ? " with (expression)" : " [with (expression)]");
    return signature;
}

const SystemTaskDoc* ShallowAnalysis::getBuiltinCallDoc(
    const parsing::Token& name,
    std::optional<lsp::SignatureInformation>* arraySignature,
    parsing::Token* declaration) const {
    const auto* parent = syntaxes.getTokenParent(&name);
    if (name.kind == parsing::TokenKind::SystemIdentifier) {
        if (parent && parent->kind == syntax::SyntaxKind::SystemTimingCheck)
            return getTimingCheckDoc(name.valueText());
        auto known = name.systemName();
        if (!getCompilation()->getSystemSubroutine(known))
            return nullptr;
        if (known == parsing::KnownSystemName::Cast || known == parsing::KnownSystemName::Stacktrace) {
            // Only the direct call in a statement uses the task form. In expressions such as
            // an assignment or an argument to another call, the result remains available.
            const auto* call = parent;
            if (call && call->parent && call->parent->kind == syntax::SyntaxKind::InvocationExpression)
                call = call->parent;
            const auto* statement = call ? call->parent.get() : nullptr;
            if (statement && statement->kind == syntax::SyntaxKind::ExpressionStatement)
                return getSystemTaskStatementDoc(known);
        }
        return getSystemTaskDoc(known);
    }

    const auto* separator = syntaxes.getTokenBefore(name.location());
    const bool memberAccess = separator && separator->kind == parsing::TokenKind::Dot;
    const auto methodName = name.valueText();
    parsing::Token iteratorIndexDeclaration;
    const auto indexMethod = memberAccess
                                 ? getArrayIteratorIndexMethod(
                                       *separator, declaration ? &iteratorIndexDeclaration : nullptr)
                                 : std::string_view{};
    if (!indexMethod.empty() && methodName == indexMethod) {
        if (declaration)
            *declaration = iteratorIndexDeclaration;
        const auto* docs = getSystemMethodDoc(parsing::KnownSystemName::Index,
                                              ast::SymbolKind::Iterator);
        if (arraySignature && docs) {
            const auto* receiver = getMemberReceiver(*separator, false);
            const auto* symbol = receiver ? receiver->getSymbolReference() : nullptr;
            if (const auto* iterator = symbol ? symbol->as_if<ast::IteratorSymbol>() : nullptr) {
                const auto* index = iterator->arrayType.isAssociativeArray()
                                        ? iterator->arrayType.getAssociativeIndexType()
                                        : &getCompilation()->getIntType();
                if (index) {
                    const auto spelling = escapeIdentifier(methodName).value_or(
                        std::string(methodName));
                    *arraySignature = lsp::SignatureInformation{
                        .label = fmt::format("function {} item.{}([int dimension])",
                                             getTypeString(*index), spelling),
                        .documentation = std::string(docs->description),
                        .parameters = std::vector<lsp::ParameterInformation>{
                            {.label = std::string("int dimension")}}};
                }
            }
        }
        return docs;
    }
    if (methodName == "randomize") {
        const SystemTaskDoc* docs = nullptr;
        for (const auto* symbol : getSymbolsAtToken(&name, parent)) {
            const auto* method = symbol->as_if<ast::SubroutineSymbol>();
            const auto* found = method ? getRandomizeDoc(*method) : nullptr;
            if (!found || (docs && docs != found))
                return nullptr;
            docs = found;
        }
        if (docs)
            return docs;

        // Member-expression recovery can still know the receiver type even
        // when the terminal name did not resolve through shallow lookup.
        const auto* receiver = memberAccess ? getMemberReceiver(*separator, false) : nullptr;
        const auto* type = receiver ? receiver->type->getCanonicalType().as_if<ast::ClassType>()
                                    : nullptr;
        const auto* member = type ? type->find(methodName) : nullptr;
        const auto* method = member ? member->as_if<ast::SubroutineSymbol>() : nullptr;
        return method ? getRandomizeDoc(*method) : nullptr;
    }
    if (!memberAccess)
        return nullptr;

    const auto* receiverToken = syntaxes.getTokenBefore(separator->location());
    const auto* receiverSymbol = [&]() {
        return receiverToken && methodName == "constraint_mode"
                   ? getSymbolAtToken(receiverToken)
                   : nullptr;
    }();
    const ast::Type* receiverType = nullptr;
    auto kind = ast::SymbolKind::Unknown;
    if (receiverSymbol && receiverSymbol->kind == ast::SymbolKind::ConstraintBlock) {
        kind = receiverSymbol->kind;
    }
    else if (const auto* receiver = getMemberReceiver(*separator, false)) {
        receiverType = &receiver->type->getCanonicalType();
        kind = receiverType->kind;
        if (methodName == "rand_mode" && receiver->isRandomVariable()) {
            if (kind == ast::SymbolKind::ClassType) {
                // The named class method remains the target of calls with an argument.
                const auto* access = syntaxes.getTokenParent(separator);
                const auto* call = access && access->parent
                                       ? access->parent->as_if<syntax::InvocationExpressionSyntax>()
                                       : nullptr;
                if (call && call->left == access && call->arguments &&
                    !call->arguments->parameters.empty())
                    return nullptr;
            }
            kind = ast::SymbolKind::ClassProperty;
        }
    }
    const auto* method = getCompilation()->getSystemMethod(kind, methodName);
    const auto* docs = method ? getSystemMethodDoc(method->knownNameId, kind) : nullptr;
    if (arraySignature && docs && receiverType && receiverType->isUnpackedArray())
        *arraySignature = getArrayMethodSignature(*separator, *receiverType, *method, *docs);
    return docs;
}

const ast::Scope* ShallowAnalysis::getArrayIteratorScope(const syntax::SyntaxNode& syntax,
                                                         SourceLocation loc) const {
    const syntax::ArrayOrRandomizeMethodExpressionSyntax* outer = nullptr;
    for (auto* node = &syntax; node; node = node->parent) {
        if (auto* call = node->as_if<syntax::ArrayOrRandomizeMethodExpressionSyntax>();
            call && call->args && !call->constraints) {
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
            const auto& expression = bindArrayMethodCall(*outer, *current);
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
                local.indexMethodName = compilation->languageVersion() >= LanguageVersion::v1800_2023
                                            ? iterator->indexMethodName
                                            : "index"sv;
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

std::optional<ShallowAnalysis::RandomizeSite> ShallowAnalysis::getRandomizeSite(
    const syntax::SyntaxNode& syntax, SourceLocation loc) const {
    using namespace slang::syntax;
    const auto contains = [&](const SyntaxNode* node) {
        if (!node)
            return false;
        auto range = node->sourceRange();
        return range.start().buffer() == loc.buffer() && range.start() <= loc && loc <= range.end();
    };

    for (auto* node = &syntax; node; node = node->parent) {
        if (StatementSyntax::isKind(node->kind) || MemberSyntax::isKind(node->kind))
            break;
        const auto* invocation = node->as_if<InvocationExpressionSyntax>();
        const auto* with = node->as_if<ArrayOrRandomizeMethodExpressionSyntax>();
        if (!invocation && !with)
            continue;
        const auto* method = invocation ? invocation->left.get() : with->method.get();
        if (!invocation) {
            invocation = method->as_if<InvocationExpressionSyntax>();
            if (invocation)
                method = invocation->left;
        }
        if (method->getLastToken().valueText() != "randomize")
            continue;

        auto region = RandomizeRegion::Arguments;
        if (!with && invocation && contains(invocation->arguments)) {
            const auto* parent = node->parent
                                     ? node->parent->as_if<ArrayOrRandomizeMethodExpressionSyntax>()
                                     : nullptr;
            if (parent && parent->method == invocation)
                with = parent;
        }
        else if (with && contains(with->args)) {
            region = RandomizeRegion::Restrictions;
        }
        else if (with && contains(with->constraints)) {
            region = RandomizeRegion::Body;
        }
        else if (!invocation || !contains(invocation->arguments)) {
            continue;
        }

        const SyntaxNode* call = with ? static_cast<const SyntaxNode*>(with) : invocation;
        if (!call)
            continue;
        auto [entry, inserted] = m_randomizeCalls.try_emplace(call);
        auto& query = entry->second;
        if (inserted)
            bindRandomizeCall(query, *method, invocation, with);
        if (query.objectClass)
            return RandomizeSite{&query, region};
    }
    return std::nullopt;
}

void ShallowAnalysis::bindRandomizeCall(
    RandomizeCallQuery& query, const syntax::ExpressionSyntax& method,
    const syntax::InvocationExpressionSyntax* invocation,
    const syntax::ArrayOrRandomizeMethodExpressionSyntax* with) const {
    using namespace slang::syntax;
    const auto& callSyntax = with ? static_cast<const ExpressionSyntax&>(*with) : *invocation;

    auto compilation = getCompilation();
    auto scopes = m_symbolIndexer.getScopesForSyntax(callSyntax, compilation.get());
    if (scopes.empty() || &scopes.back()->getCompilation() != compilation.get())
        return;
    ast::ASTContext context(*scopes.back(), ast::LookupLocation::max);
    const auto boundCall = [](const ast::Expression* expression) {
        while (auto* invalid = expression ? expression->as_if<ast::InvalidExpression>()
                                           : nullptr)
            expression = invalid->child;
        return expression ? expression->as_if<ast::CallExpression>() : nullptr;
    };
    const auto* call = boundCall(&ast::Expression::bind(callSyntax, context));
    const bool recovered = !call;
    if (!call && invocation) {
        InvocationExpressionSyntax calleeOnly(*invocation);
        calleeOnly.arguments = nullptr;
        call = boundCall(&ast::CallExpression::fromSyntax(*compilation, calleeOnly, nullptr,
                                                         context));
    }
    else if (!call) {
        call = boundCall(&ast::Expression::bind(method, context));
    }
    if (!call || !call->isSystemCall())
        return;
    const auto& info = std::get<ast::CallExpression::SystemCallInfo>(call->subroutine);
    if (&*info.subroutine != compilation->getSystemMethod(ast::SymbolKind::ClassType,
                                                         "randomize"))
        return;

    const auto* arguments = invocation ? invocation->arguments : nullptr;
    const size_t argumentCount = !recovered && arguments ? arguments->parameters.size() : 0;
    if (call->arguments().size() > argumentCount) {
        query.objectClass = call->arguments().front()->type->getCanonicalType().as_if<ast::ClassType>();
    }
    else if (auto* name = method.as_if<NameSyntax>()) {
        ast::LookupResult result;
        ast::Lookup::name(*name, context, ast::LookupFlags::AllowDeclaredAfter, result);
        query.objectClass = result.found ? result.found->getParentScope() : nullptr;
    }
    if (!query.objectClass || query.objectClass->asSymbol().kind != ast::SymbolKind::ClassType) {
        query.objectClass = nullptr;
        return;
    }

    query.caller = info.scope;
    if (with && with->args)
        query.restrictions = with->args;
    const auto remember = [&](SourceRange range, const ast::Symbol& symbol) {
        if (!range.end().valid())
            return;
        auto* token = syntaxes.getTokenBefore(range.end());
        if (token && token->range().end() == range.end() && token->valueText() == symbol.name)
            query.bindings.try_emplace(token->location(), &symbol);
    };
    struct Collector : ast::ASTVisitor<Collector, ast::VisitFlags::AllGood |
                                                     ast::VisitFlags::Bad> {
        const decltype(remember)& bind;
        std::vector<RandomizeCallQuery::ConstraintLoop>& loops;

        void handle(const ast::NamedValueExpression& value) {
            bind(value.sourceRange, value.symbol);
        }
        void handle(const ast::HierarchicalValueExpression& value) {
            bind(value.sourceRange, value.symbol);
        }
        void handle(const ast::MemberAccessExpression& access) {
            bind(access.sourceRange, access.member);
            visitDefault(access);
        }
        void handle(const ast::CallExpression& call) {
            auto* invocation = call.syntax ? call.syntax->as_if<InvocationExpressionSyntax>()
                                           : nullptr;
            auto* subroutine = std::get_if<const ast::SubroutineSymbol*>(&call.subroutine);
            if (invocation && subroutine)
                bind(invocation->left->getLastToken().range(), **subroutine);
            visitDefault(call);
        }
        void handle(const ast::ForeachConstraint& loop) {
            if (loop.body.syntax) {
                auto& entry = loops.emplace_back(loop.body.syntax->sourceRange());
                for (const auto& dimension : loop.loopDims) {
                    if (auto* variable = dimension.loopVar)
                        entry.variables.push_back(variable);
                }
            }
            visitDefault(loop);
        }
        void handle(const ast::InvalidExpression& invalid) {
            if (invalid.child)
                invalid.child->visit(*this);
        }
        void handle(const ast::InvalidConstraint& invalid) {
            if (invalid.child)
                invalid.child->visit(*this);
        }
    } collect{{}, remember, query.loops};
    for (auto* argument : call->arguments())
        argument->visit(collect);
    if (recovered && arguments) {
        ast::ASTContext::RandomizeDetails details;
        details.classType = query.objectClass;
        context.randomizeDetails = &details;
        for (const auto* parameter : arguments->parameters) {
            auto* ordered = parameter->as_if<OrderedArgumentSyntax>();
            auto* expr = ordered ? context.requireSimpleExpr(*ordered->expr) : nullptr;
            if (auto* name = expr ? expr->as_if<IdentifierNameSyntax>() : nullptr) {
                ast::LookupResult result;
                if (ast::Lookup::withinClassRandomize(context, *name, {}, result) &&
                    result.found && result.found->kind == ast::SymbolKind::ClassProperty)
                    remember(name->sourceRange(), *result.found);
            }
        }
    }
    if (const auto* randomize = std::get_if<ast::CallExpression::RandomizeCallInfo>(&info.extraInfo)) {
        query.restrictedNames.append(randomize->constraintRestrictions.begin(),
                                     randomize->constraintRestrictions.end());
        if (randomize->inlineConstraints)
            randomize->inlineConstraints->visit(collect);
    }
    if (query.restrictions) {
        for (auto* item : query.restrictions->expressions) {
            if (auto* name = item->as_if<IdentifierNameSyntax>()) {
                if (recovered)
                    query.restrictedNames.push_back(name->identifier.valueText());
                if (const auto* member = query.objectClass->find(name->identifier.valueText()))
                    query.bindings.try_emplace(name->identifier.location(), member);
            }
        }
    }
}

std::optional<ShallowAnalysis::RandomizeCompletions> ShallowAnalysis::getRandomizeCompletions(
    SourceLocation loc, bool localOnly) const {
    const auto* syntax = syntaxes.getSyntaxAt(loc);
    auto site = syntax ? getRandomizeSite(*syntax, loc) : std::nullopt;
    if (!site || (localOnly && site->region != RandomizeRegion::Body))
        return std::nullopt;

    RandomizeCompletions result;
    const auto& call = *site->call;
    if (site->region == RandomizeRegion::Body)
        result.caller = call.caller;
    if (localOnly)
        return result;

    ast::ASTContext::RandomizeDetails details;
    if (site->region == RandomizeRegion::Body) {
        if (call.restrictions)
            details.nameRestrictions = std::span<const std::string_view>(call.restrictedNames);
        for (const auto& loop : std::views::reverse(call.loops)) {
            if (loop.body.start().buffer() == loc.buffer() && loop.body.start() <= loc &&
                loc <= loop.body.end()) {
                result.members.insert(result.members.end(), loop.variables.begin(),
                                      loop.variables.end());
            }
        }
    }
    flat_hash_set<const ast::Symbol*> seen;
    for (auto& member : call.objectClass->members()) {
        if (member.name.empty() || !details.permitsClassLookup(member.name))
            continue;
        auto* resolved = call.objectClass->find(member.name);
        if (!resolved || !seen.insert(resolved).second ||
            !ast::Lookup::isVisibleFrom(*resolved, *call.objectClass))
            continue;
        if (site->region == RandomizeRegion::Arguments &&
            resolved->kind != ast::SymbolKind::ClassProperty)
            continue;
        result.members.push_back(resolved);
    }
    return result;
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

static constexpr std::string_view pathPulsePrefix = "PATHPULSE$";

static std::optional<std::pair<std::string_view, std::string_view>> splitPathPulse(
    std::string_view path) {
    if (!path.starts_with(pathPulsePrefix))
        return std::nullopt;
    path.remove_prefix(pathPulsePrefix.size());
    const auto separator = path.find('$');
    if (separator == path.npos || separator == 0 || separator + 1 == path.size())
        return std::nullopt;
    return std::pair{path.substr(0, separator), path.substr(separator + 1)};
}

SmallVector<ShallowAnalysis::PathPulseTerminal, 2> ShallowAnalysis::getPathPulseTerminals(
    const parsing::Token& token) const {
    SmallVector<PathPulseTerminal, 2> result;
    const auto path = splitPathPulse(token.valueText());
    if (!path)
        return result;

    const auto begin = token.location() + pathPulsePrefix.size() +
                       size_t(token.rawText().starts_with('\\'));
    const auto boundary = begin + path->first.size();
    for (auto* symbol : m_symbolIndexer.getSymbols(&token)) {
        if (const auto* parameter = symbol->as_if<ast::SpecparamSymbol>();
            parameter && parameter->isPathPulse && parameter->location == token.location()) {
            result.push_back({parameter->getPathSource(), {begin, boundary}});
            result.push_back({parameter->getPathDest(), {boundary + 1, token.range().end()}});
        }
    }
    return result;
}

void ShallowAnalysis::addLocalReferences(std::vector<lsp::Location>& references,
                                         SourceLocation targetLocation, std::string_view targetName,
                                         const lsp::RequestContext& ctx) const {
    // Get the token and symbol at the target location (may be in a different buffer)

    auto it = syntaxes.collected.begin();
    auto end = syntaxes.collected.end();

    const ast::Symbol* targetSymbol = nullptr;
    const auto addPathTerminals = [&](const parsing::Token& token) {
        for (const auto& terminal : getPathPulseTerminals(token)) {
            if (terminal.symbol && terminal.symbol->name == targetName &&
                sameDeclarationLocation(getReferenceDeclarationLocation(*terminal.symbol),
                                        targetLocation, m_sourceManager)) {
                references.push_back(toOriginalLocation(terminal.range, m_sourceManager));
            }
        }
    };
    // First loop: find the target symbol by matching the token location
    for (; it != end; ++it) {
        ctx.checkpoint("during local reference token scan");
        const auto* token = *it;
        if (token->valueText() != targetName) {
            addPathTerminals(*token);
            continue;
        }

        // Check if this is the token at the target location
        auto tokenSymbols = getReferenceSymbolsAtToken(token);
        auto targetIt = std::ranges::find_if(tokenSymbols, [&](const ast::Symbol* symbol) {
            return sameDeclarationLocation(getReferenceDeclarationLocation(*symbol),
                                           targetLocation, m_sourceManager);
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
            addPathTerminals(*token);
            continue;
        }

        auto tokenSymbols = getReferenceSymbolsAtToken(token);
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

namespace {
template<typename Visitor>
bool visitExpandedName(const syntax::SyntaxTree& tree, std::string_view name,
                       const lsp::RequestContext& ctx, Visitor&& visit, bool enumFamily = false) {
    const auto& sources = tree.sourceManager();
    std::vector<const syntax::SyntaxNode*> pending{&tree.root()};
    while (!pending.empty()) {
        const auto* node = pending.back();
        pending.pop_back();
        ctx.checkpoint("during macro rename expansion scan");
        for (size_t i = 0; i < node->getChildCount(); ++i) {
            if (auto* child = node->childNode(i)) {
                pending.push_back(child);
                continue;
            }
            auto* token = const_cast<syntax::SyntaxNode*>(node)->childTokenPtr(i);
            if (!token || token->kind != parsing::TokenKind::Identifier ||
                !sources.isMacroLoc(token->location()))
                continue;
            auto written = token->valueText();
            if (enumFamily) {
                if (!written.starts_with(name) || written.size() == name.size() ||
                    !std::ranges::all_of(written.substr(name.size()), isDecimalDigit))
                    continue;
            }
            else if (written != name) {
                const auto* declarator = node->as_if<syntax::SpecparamDeclaratorSyntax>();
                if (!declarator || declarator->name != *token)
                    continue;
                const auto path = splitPathPulse(written);
                if (!path || (path->first != name && path->second != name))
                    continue;
            }
            if (!visit(*token, *node))
                return false;
        }
    }
    return true;
}
} // namespace

bool ShallowAnalysis::hasExpandedName(const syntax::SyntaxTree& tree, std::string_view name,
                                      const lsp::RequestContext& ctx) {
    return !tree.getMacroRefs().empty() &&
           !visitExpandedName(tree, name, ctx, [](const auto&, const auto&) { return false; });
}

bool ShallowAnalysis::hasExpandedEnumUse(SourceLocation target, std::string_view base,
                                         const lsp::RequestContext& ctx) const {
    const auto& tree = *getSyntaxTree();
    if (tree.getMacroRefs().empty())
        return false;
    return !visitExpandedName(
        tree, base, ctx,
        [&](const auto& token, const auto& parent) {
            if (m_sourceManager.getFullyExpandedLoc(token.location()).buffer() != m_buffer)
                return true;
            auto symbols = getSymbolsAtToken(&token, &parent);
            return !symbols.empty() && std::ranges::none_of(symbols, [&](const auto* symbol) {
                return symbol->kind == ast::SymbolKind::EnumValue &&
                       sameDeclarationLocation(symbol->location, target, m_sourceManager);
            });
        },
        true);
}

bool ShallowAnalysis::hasExpandedEnumName(const syntax::SyntaxTree& tree, std::string_view base,
                                          const lsp::RequestContext& ctx) {
    return !tree.getMacroRefs().empty() &&
           !visitExpandedName(
               tree, base, ctx, [](const auto&, const auto&) { return false; }, true);
}

std::optional<SourceRange> ShallowAnalysis::editableMacroArgument(
    SourceLocation location, std::string_view name, const SourceManager& sources) {
    while (sources.isMacroLoc(location)) {
        if (!sources.isMacroArgLoc(location))
            return std::nullopt;
        location = sources.getOriginalLoc(location);
    }
    if (!location || !sources.isFileLoc(location) ||
        sources.getFullPath(location.buffer()).empty())
        return std::nullopt;

    const auto contents = sources.getSourceText(location.buffer());
    if (location.offset() >= contents.size())
        return std::nullopt;
    auto spelling = contents.substr(location.offset());
    const bool escaped = spelling.starts_with('\\');
    if (escaped)
        spelling.remove_prefix(1);
    if (name.empty() || !spelling.starts_with(name))
        return std::nullopt;

    spelling.remove_prefix(name.size());
    if (!spelling.empty() && spelling.front() != '\0' &&
        (escaped ? !isWhitespace(spelling.front())
                 : isValidCIdChar(spelling.front()) || spelling.front() == '$'))
        return std::nullopt;
    return SourceRange(location, location + name.size() + size_t(escaped));
}

bool ShallowAnalysis::collectMacroRenameUses(std::span<const SourceLocation> targets,
                                            std::string_view name,
                                            std::vector<lsp::Location>& edits,
                                            std::vector<lsp::Location>& otherBindings,
                                            const lsp::RequestContext& ctx) const {
    auto isTarget = [&](SourceLocation location) {
        return std::ranges::any_of(targets, [&](SourceLocation target) {
            return sameDeclarationLocation(target, location, m_sourceManager);
        });
    };

    return visitExpandedName(*getSyntaxTree(), name, ctx,
                             [&](const parsing::Token& token, const syntax::SyntaxNode& parent) {
        if (m_sourceManager.getFullyExpandedLoc(token.location()).buffer() != m_buffer)
            return true;

        // A macro can supply the entire packed identifier or form it with token pasting.
        // Editing an encoded terminal inside that expansion requires a separate proof.
        if (token.valueText() != name)
            return false;

        bool isRenamed = isTarget(token.location());
        bool hasOtherBinding = false;
        if (!isRenamed) {
            auto symbols = getSymbolsAtToken(&token, &parent);
            if (symbols.empty())
                return false;
            for (auto* symbol : symbols) {
                if (isTarget(getReferenceDeclarationLocation(*symbol)))
                    isRenamed = true;
                else
                    hasOtherBinding = true;
            }
        }

        auto physical = editableMacroArgument(token.location(), name, m_sourceManager);
        if (!physical)
            return !isRenamed;

        auto location = toOriginalLocation(*physical, m_sourceManager);
        if (isRenamed)
            edits.push_back(location);
        if (hasOtherBinding)
            otherBindings.push_back(std::move(location));
        return true;
    });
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
        auto range = m_sourceManager.getFullyExpandedRange(inc.syntax->fileName.range());
        if (range.start().buffer() != m_buffer || range.end().buffer() != m_buffer)
            continue;
        auto target = inc.buffer.id;
        if (!target.valid())
            target = getIncludeTarget(*inc.syntax, ctx);
        if (!target.valid())
            continue;
        links.push_back(lsp::DocumentLink{
            .range = toRange(range, m_sourceManager),
            .target = URI::fromFile(m_sourceManager.getFullPath(target)),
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
