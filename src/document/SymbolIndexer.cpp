//------------------------------------------------------------------------------
// SymbolIndexer.cpp
// Implementation of symbol indexer for AST visitors
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "document/SymbolIndexer.h"

#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include <algorithm>

#include "slang/ast/Compilation.h"
#include "slang/ast/Scope.h"
#include "slang/ast/Symbol.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/CoverSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxNode.h"
#include "slang/util/SmallVector.h"
#include "slang/util/Util.h"

namespace server {

using namespace slang;

/// Find the name token in a syntax node, 1 layer deep.
void findNames(SmallVector<const parsing::Token*>& result, std::string_view name,
               const slang::syntax::SyntaxNode& node) {
    // Look through tokens first
    for (size_t childInd = 0; childInd < node.getChildCount(); childInd++) {
        auto child = const_cast<slang::syntax::SyntaxNode&>(node).childTokenPtr(childInd);
        if (child && child->kind == slang::parsing::TokenKind::Identifier) {
            if (child->valueText() == name) {
                result.push_back(child);
            }
        }
    }
    // Look through syntax nodes
    for (size_t childInd = 0; childInd < node.getChildCount(); childInd++) {
        auto child = node.childNode(childInd);
        if (child) {
            if (result.size() == 0 || child->kind == slang::syntax::SyntaxKind::NamedBlockClause) {
                findNames(result, name, *child);
            }
        }
    }
}

SymbolIndexer::SymbolIndexer(slang::BufferID buffer) : m_buffer(buffer) {
}

const slang::ast::Symbol* SymbolIndexer::getSymbol(const slang::parsing::Token* node) const {
    auto symbols = getSymbols(node);
    if (symbols.empty()) {
        return nullptr;
    }
    return symbols.back();
}

const slang::ast::Symbol* SymbolIndexer::getSymbol(const slang::syntax::SyntaxNode* node) const {
    auto symbols = getSymbols(node);
    return symbols.empty() ? nullptr : symbols.back();
}

std::span<const ast::Symbol* const> SymbolIndexer::getSymbols(const syntax::SyntaxNode* node) const {
    auto found = syntex.find(node);
    return found == syntex.end() ? std::span<const ast::Symbol* const>{}
                                 : std::span<const ast::Symbol* const>(found->second);
}

std::span<const slang::ast::Symbol* const> SymbolIndexer::getSymbols(
    const slang::parsing::Token* node) const {
    auto it = symdex.find(node);
    if (it == symdex.end()) {
        return {};
    }
    return {it->second.data(), it->second.size()};
}

void SymbolIndexer::addSymbol(const slang::parsing::Token* token,
                              const slang::ast::Symbol& symbol) {
    auto& symbols = symdex[token];
    if (std::ranges::find(symbols, &symbol) == symbols.end())
        symbols.push_back(&symbol);
}

void SymbolIndexer::addSymbol(const slang::syntax::SyntaxNode* syntax,
                              const slang::ast::Symbol& symbol) {
    auto& symbols = syntex[syntax];
    if (std::ranges::find(symbols, &symbol) == symbols.end())
        symbols.push_back(&symbol);
}

slang::SmallVector<const slang::ast::Scope*, 2> SymbolIndexer::getScopesForSyntax(
    const slang::syntax::SyntaxNode& syntax, const ast::Compilation* query) {

    const slang::syntax::SyntaxNode* current = &syntax;
    const slang::syntax::SyntaxNode* child = nullptr;
    while (current != nullptr) {
        auto it = syntex.find(current);
        if (it != syntex.end()) {
            if (query && current->kind == syntax::SyntaxKind::ClassDeclaration &&
                it->second.size() == 1) {
                auto* generic = it->second.front()->as_if<ast::GenericClassDefSymbol>();
                if (generic && &generic->getParentScope()->getCompilation() == query) {
                    auto* type = generic->getDefaultSpecialization(*generic->getParentScope());
                    if (!type)
                        type = &generic->getInvalidSpecialization();
                    if (type->isClass()) {
                        type->visit(*this);
                        return getScopesForSyntax(syntax);
                    }
                }
            }
            if (auto* loop = current->as_if<syntax::LoopGenerateSyntax>();
                query && loop && child == loop->block.get()) {
                auto arrays = it->second;
                bool recovered = false;
                for (auto* symbol : arrays) {
                    auto* array = symbol->as_if<ast::GenerateBlockArraySymbol>();
                    if (!array || array->valid || !array->entries.empty() ||
                        &array->getCompilation() != query || m_queryGenerateBodies.contains(array))
                        continue;
                    auto& block = *array->getCompilation().emplace<ast::GenerateBlockSymbol>(
                        array->getCompilation(), "", array->location, array->constructIndex, true);
                    block.setSyntax(*loop->block);
                    block.setParent(*array, ast::LookupLocation::max.getIndex());
                    block.branchKind = ast::GenerateBranchKind::LoopIteration;
                    m_queryGenerateBodies.emplace(array, &block);
                    if (!loop->identifier.isMissing()) {
                        auto name = loop->identifier.valueText();
                        auto* genvar = array->find(name);
                        if (!genvar && array->getParentScope())
                            genvar = array->getParentScope()->lookupName(name);
                        if (genvar && genvar->kind == ast::SymbolKind::Genvar)
                            block.addMember(
                                *array->getCompilation().emplace<ast::TransparentMemberSymbol>(
                                    *genvar));
                    }
                    if (auto* list = loop->block->as_if<syntax::GenerateBlockSyntax>()) {
                        for (auto* member : list->members)
                            block.addMembers(*member);
                    }
                    else {
                        block.addMembers(*loop->block);
                    }
                    // Record a lexical view for editor lookups without publishing a hierarchy
                    // entry.
                    block.visit(*this);
                    recovered = true;
                }
                if (recovered)
                    return getScopesForSyntax(syntax, query);
                it = syntex.find(current);
            }
            slang::SmallVector<const slang::ast::Scope*, 2> result;
            for (const auto* symbol : it->second) {
                const slang::ast::Scope* scope = nullptr;
                if (auto* covergroup = symbol->as_if<ast::CovergroupType>();
                    covergroup && child &&
                    current->kind == syntax::SyntaxKind::CovergroupDeclaration &&
                    syntax::MemberSyntax::isKind(child->kind)) {
                    scope = &covergroup->getBody();
                }
                else if (symbol->isScope()) {
                    scope = &symbol->as<slang::ast::Scope>();
                }
                else
                    scope = symbol->getParentScope();

                if (scope && std::ranges::find(result, scope) == result.end())
                    result.push_back(scope);
            }
            if (!result.empty())
                return result;
        }
        child = current;
        current = current->parent;
    }

    return {};
}

void SymbolIndexer::indexInstanceSyntax(const slang::syntax::HierarchicalInstanceSyntax& instSyntax,
                                        const slang::ast::InstanceBodySymbol& body,
                                        const slang::ast::DefinitionSymbol& definition,
                                        const slang::ast::InstanceSymbol* instance,
                                        const slang::ast::Scope* parentScope) {

    // Mark ports
    for (auto port : instSyntax.connections) {
        switch (port->kind) {
            case slang::syntax::SyntaxKind::NamedPortConnection: {
                auto& portSyntax = port->as<slang::syntax::NamedPortConnectionSyntax>();
                auto name = portSyntax.name.valueText();
                if (name.empty()) {
                    continue;
                }
                const slang::ast::Symbol* maybePortSym = body.findPort(portSyntax.name.valueText());
                if (!maybePortSym) {
                    continue;
                }

                // `.name` is shorthand for `.name(name)`, so its single token denotes both the
                // formal port and the value in the instance's parent scope.
                if (!portSyntax.openParen) {
                    auto addConnection = [&](const slang::ast::Symbol* outer,
                                             const slang::ast::Symbol* inner) {
                        if (!outer || !inner)
                            return false;

                        auto& symbols = symdex[&portSyntax.name];
                        for (size_t i = 0; i + 1 < symbols.size(); i += 2) {
                            if (symbols[i] == outer && symbols[i + 1] == inner)
                                return true;
                        }
                        symbols.push_back(outer);
                        symbols.push_back(inner);
                        return true;
                    };

                    bool indexedConnection = false;
                    if (instance && instance->getSyntax()) {
                        for (auto* connection : instance->getPortConnections()) {
                            bool matchesFormal = &connection->port == maybePortSym;
                            if (auto* multiPort =
                                    maybePortSym->as_if<slang::ast::MultiPortSymbol>()) {
                                matchesFormal = std::ranges::find(multiPort->ports,
                                                                  &connection->port) !=
                                                multiPort->ports.end();
                            }
                            if (!matchesFormal)
                                continue;

                            const slang::ast::Symbol* outer = nullptr;
                            if (parentScope) {
                                outer = parentScope->lookupName(
                                    name, slang::ast::LookupLocation::after(*instance));
                            }
                            if (!outer) {
                                if (auto* expression = connection->getExpression())
                                    outer = expression->getSymbolReference();
                            }
                            if (!outer &&
                                connection->port.kind == slang::ast::SymbolKind::InterfacePort) {
                                outer = connection->getIfaceConn().first;
                            }

                            const slang::ast::Symbol* inner = &connection->port;
                            if (auto* port = connection->port.as_if<slang::ast::PortSymbol>();
                                port && port->internalSymbol && !getExplicitNonAnsiPort(*port)) {
                                inner = port->internalSymbol;
                            }
                            indexedConnection |= addConnection(outer, inner);
                        }
                    }
                    else {
                        const slang::ast::Symbol* connected = nullptr;
                        if (parentScope) {
                            auto location = instance && instance->getParentScope() == parentScope
                                                ? slang::ast::LookupLocation::after(*instance)
                                                : slang::ast::LookupLocation::max;
                            connected = parentScope->lookupName(name, location);
                        }

                        const slang::ast::Symbol* inner = maybePortSym;
                        if (auto* port = maybePortSym->as_if<slang::ast::PortSymbol>();
                            port && port->internalSymbol && !getExplicitNonAnsiPort(*port)) {
                            inner = port->internalSymbol;
                        }
                        indexedConnection = addConnection(connected, inner);
                    }

                    if (indexedConnection)
                        continue;
                }

                // Keep the formal last because single-symbol lookup selects the last entry.
                addSymbol(&portSyntax.name, *maybePortSym);

            } break;
            default:
                break;
        }
    }

    if (instSyntax.parent == nullptr) {
        return;
    }

    // Mark module type and parameters. The definition is normally shared, while elaborated
    // parameter symbols can differ for each instance that shares this syntax.
    auto& paramInst = instSyntax.parent->as<slang::syntax::HierarchyInstantiationSyntax>();
    addSymbol(&paramInst.type, definition);

    if (paramInst.parameters == nullptr) {
        return;
    }

    // Mark parameters
    for (auto param : paramInst.parameters->parameters) {
        switch (param->kind) {
            case slang::syntax::SyntaxKind::NamedParamAssignment: {
                auto& paramSyntax = param->as<slang::syntax::NamedParamAssignmentSyntax>();
                auto name = paramSyntax.name.valueText();
                if (!name.empty()) {
                    if (const auto* paramSym = body.find(name);
                        paramSym && (paramSym->kind == slang::ast::SymbolKind::Parameter ||
                                     paramSym->kind == slang::ast::SymbolKind::TypeParameter)) {
                        addSymbol(&paramSyntax.name, *paramSym);
                    }
                }
            } break;
            default:
                break;
        }
    }
}

void SymbolIndexer::indexSymbolName(const slang::ast::Symbol& symbol, bool isUnnamed) {
    checkpoint();
    if (symbol.getSyntax() != nullptr) {
        addSymbol(symbol.getSyntax(), symbol);

        auto& syntax = *symbol.getSyntax();
        if (!isUnnamed && syntax.sourceRange().start().buffer() == m_buffer &&
            !symbol.name.empty()) {
            SmallVector<const parsing::Token*> tokens;
            findNames(tokens, symbol.name, syntax);
            if (tokens.empty()) {
                // We want to avoid this case, since we may recurse through many layers
                WARN("No tokens found for symbol '{} : {}' with syntax kind {}", symbol.name,
                     toString(symbol.kind), toString(syntax.kind));
            }

            for (auto* tok : tokens) {
                addSymbol(tok, symbol);
            }
        }
    }
}

void SymbolIndexer::indexDataPort(const ast::Symbol& symbol) {
    const auto* declaration = getExplicitNonAnsiPort(symbol);
    if (!declaration) {
        indexSymbolName(symbol);
        return;
    }

    checkpoint();
    addSymbol(declaration, symbol);
    if (declaration->name.location().buffer() == m_buffer && !declaration->name.isMissing())
        addSymbol(&declaration->name, symbol);

    auto indexInternal = [&](const ast::PortSymbol& port) {
        if (!port.internalSymbol || !port.getSyntax())
            return;
        auto* reference = port.getSyntax()->as_if<syntax::PortReferenceSyntax>();
        if (reference && reference->name.location().buffer() == m_buffer) {
            addSymbol(reference, *port.internalSymbol);
            addSymbol(&reference->name, *port.internalSymbol);
        }
    };
    if (auto* multi = symbol.as_if<ast::MultiPortSymbol>()) {
        for (auto* port : multi->ports)
            indexInternal(*port);
    }
    else {
        indexInternal(symbol.as<ast::PortSymbol>());
    }
}

void SymbolIndexer::handle(const ast::PortSymbol& symbol) {
    indexDataPort(symbol);
}

void SymbolIndexer::handle(const ast::MultiPortSymbol& symbol) {
    indexDataPort(symbol);
}

void SymbolIndexer::handle(const slang::ast::PackageSymbol& sym) {
    indexSymbolName(sym);
    bool containsEditedFile = sym.location.buffer() == m_buffer;
    // The package declaration is in its root file, while a class can be in an included
    // buffer. Follow that include occurrence back to the enclosing package, without
    // walking unrelated packages merely because they are compilation dependencies.
    auto* syntax = sym.getSyntax();
    auto* sourceManager = sym.getCompilation().getSourceManager();
    if (!containsEditedFile && syntax && sourceManager) {
        auto range = sourceManager->getFullyExpandedRange(syntax->sourceRange());
        for (auto location = sourceManager->getIncludedFrom(m_buffer); location.valid();
             location = sourceManager->getIncludedFrom(location.buffer())) {
            if (range.contains(location)) {
                containsEditedFile = true;
                break;
            }
        }
    }
    if (containsEditedFile)
        visitDefault(sym);
}

void SymbolIndexer::handle(const slang::ast::InstanceArraySymbol& sym) {
    // Index based on syntax, looking up definition from parent scope if needed
    if (sym.getSyntax() == nullptr || sym.location.buffer() != m_buffer ||
        sym.getSyntax()->kind != slang::syntax::SyntaxKind::HierarchicalInstance) {
        return;
    }

    auto& instSyntax = sym.getSyntax()->as<slang::syntax::HierarchicalInstanceSyntax>();
    addSymbol(&instSyntax, sym);
    addSymbol(&instSyntax.decl->name, sym);

    // Get definition and body - either from first element or by lookup
    if (!sym.elements.empty() && sym.elements[0]->kind == slang::ast::SymbolKind::Instance) {
        // Use first element if available
        auto& firstInst = sym.elements[0]->as<slang::ast::InstanceSymbol>();
        indexInstanceSyntax(instSyntax, firstInst.body, firstInst.getDefinition(), &firstInst,
                            firstInst.getParentScope());
    }
    else if (instSyntax.parent != nullptr &&
             instSyntax.parent->kind == slang::syntax::SyntaxKind::HierarchyInstantiation) {
        // Create an invalid instance to use for lookups
        auto& paramInst = instSyntax.parent->as<slang::syntax::HierarchyInstantiationSyntax>();
        auto parentScope = sym.getParentScope();
        if (!parentScope) {
            return;
        }
        auto result = parentScope->getCompilation().tryGetDefinition(paramInst.type.valueText(),
                                                                     *parentScope);
        if (!result.definition) {
            return;
        }
        auto& definition = result.definition->as<slang::ast::DefinitionSymbol>();
        auto& inst = slang::ast::InstanceSymbol::createInvalid(parentScope->getCompilation(),
                                                               definition);
        indexInstanceSyntax(instSyntax, inst.body, definition, &inst, sym.getParentScope());
    }
}

/// Module instances- module name, parameters, ports
void SymbolIndexer::handle(const slang::ast::InstanceSymbol& sym) {
    if (sym.getSyntax() == nullptr) {
        // This means it's the top level- just index the module name
        auto& modName =
            sym.getDefinition().getSyntax()->as<slang::syntax::ModuleDeclarationSyntax>();
        addSymbol(&modName.header->name, sym.getDefinition());
        visitDefault(sym);
        return;
    }
    else if (sym.location.buffer() != m_buffer) {
        return;
    }

    indexSymbolName(sym);

    switch (sym.getSyntax()->kind) {
        case slang::syntax::SyntaxKind::HierarchicalInstance: {
            auto& instSyntax = sym.getSyntax()->as<slang::syntax::HierarchicalInstanceSyntax>();
            addSymbol(&instSyntax.decl->name, sym);
            indexInstanceSyntax(instSyntax, sym.body, sym.getDefinition(), &sym,
                                sym.getParentScope());
        } break;
        default: {
            WARN("Unknown instance symbol kind: {}", toString(sym.getSyntax()->kind));
        }
    }
    if (sym.getDefinition().location.buffer() == m_buffer &&
        sym.instanceDepth < MAX_INSTANCE_DEPTH) {
        visitDefault(sym);
    }
}

void SymbolIndexer::handle(const slang::ast::EnumValueSymbol& sym) {
    const auto* syntax = sym.getSyntax();
    if (!syntax) {
        return;
    }
    const auto& declarator = syntax->as<slang::syntax::DeclaratorSyntax>();
    if (declarator.dimensions.empty()) {
        addSymbol(&declarator.name, sym);
    }
}

void SymbolIndexer::handle(const ast::ConstraintBlockSymbol& symbol) {
    indexSymbolName(symbol);

    if (symbol.flags.has(ast::ConstraintBlockFlags::Extern) &&
        !symbol.flags.has(ast::ConstraintBlockFlags::Pure)) {
        const auto* classScope = symbol.getParentScope();
        const auto* outer = classScope ? classScope->asSymbol().getParentScope() : nullptr;
        if (outer) {
            const auto* definition = std::get<0>(outer->getCompilation().findOutOfBlockDecl(
                *outer, classScope->asSymbol().name, symbol.name));
            if (const auto* body = definition ? definition->as_if<syntax::ConstraintDeclarationSyntax>()
                                               : nullptr) {
                // The body is a second source site for the prototype's existing scope and name.
                // No new semantic symbol is needed for references inside or to the body.
                addSymbol(body, symbol);
                if (const auto* name = body->name->getLastTokenPtr())
                    addSymbol(name, symbol);
            }
        }
    }

    if (shouldVisit(symbol.location.buffer()))
        visitDefault(symbol);
}

void SymbolIndexer::handle(const slang::ast::TypeAliasType& value) {
    if (value.location.buffer() != m_buffer) {
        return;
    }
    // Check if already indexed to prevent infinite loops with circular type references
    if (value.getSyntax() && syntex.find(value.getSyntax()) != syntex.end()) {
        return;
    }
    indexSymbolName(value);
    unwrapErrorType(value.getDeclaredType()->getType()).visit(*this);
}

// These are not in the buffer, but should be visited
void SymbolIndexer::handle(const slang::ast::RootSymbol& sym) {
    visitDefault(sym);
}

void SymbolIndexer::handle(const slang::ast::CompilationUnitSymbol& sym) {
    // A declaration's type syntax can be a sibling of every indexed declarator.
    // Its nearest indexed ancestor then needs to supply the actual $unit scope.
    if (const auto* syntax = sym.getSyntax())
        addSymbol(syntax, sym);
    visitDefault(sym);
}

} // namespace server
