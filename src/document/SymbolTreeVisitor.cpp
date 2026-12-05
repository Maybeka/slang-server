//------------------------------------------------------------------------------
// SymbolTreeVisitor.cpp
// Implementation of symbol tree visitor for document symbols
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "document/SymbolTreeVisitor.h"

#include "lsp/LspTypes.h"
#include "util/Converters.h"
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "slang/parsing/Token.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxNode.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"

namespace server {
using namespace slang::syntax;

SymbolTreeVisitor::SymbolTreeVisitor(const slang::SourceManager& sourceManager,
                                     slang::BufferID buffer) :
    m_sourceManager(sourceManager), m_buffer(buffer) {
}

std::vector<lsp::DocumentSymbol> SymbolTreeVisitor::getSymbols(
    std::shared_ptr<slang::syntax::SyntaxTree> tree, const bool macros, slang::BufferID buffer,
    const lsp::RequestContext& ctx) {
    ctx.checkpoint("before document symbols");
    buffer = buffer ? buffer : tree->getSourceBufferIds()[0];
    if (!m_symbolsValid || m_buffer != buffer || m_includeMacros != macros) {
        // Recursive traversal points at stack-local child vectors. Never expose a
        // partially traversed visitor or its pointers if cancellation unwinds it.
        SymbolTreeVisitor candidate(m_sourceManager, buffer);
        candidate.m_requestCtx = &ctx;
        candidate.visit(tree->root());
        if (macros) {
            for (const DefineDirectiveSyntax* macro : tree->getDefinedMacros()) {
                ctx.checkpoint("during document macro symbol collection");
                if (macro && macro->name.range().start() != slang::SourceLocation::NoLocation) {
                    lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Constant};
                    if (candidate.extractRange(macro->name, symbol, std::nullopt, true)) {
                        symbol.range = toRange(macro->sourceRange(), m_sourceManager);
                        candidate.m_symbols.push_back(std::move(symbol));
                    }
                }
            }
        }
        ctx.checkpoint("before document symbol cache publication");
        m_symbols = std::move(candidate.m_symbols);
        m_buffer = buffer;
        m_includeMacros = macros;
        m_symbolsValid = true;
    }
    ctx.checkpoint("before publishing document symbols");
    return m_symbols;
}

// Initialize the symbol from its name token; callers widen `range` to the full declaration.
[[nodiscard]] bool SymbolTreeVisitor::extractRange(const slang::parsing::Token& token,
                                                   lsp::DocumentSymbol& symbol,
                                                   std::optional<std::string> overrideName,
                                                   bool allowMacroLocation) {

    if (m_sourceManager.getFullyOriginalLoc(token.location()).buffer() != m_buffer ||
        (!allowMacroLocation && m_sourceManager.isMacroLoc(token.range().start()))) {
        return false;
    }
    symbol.name = token.valueText();
    if (symbol.name.empty()) {
        if (overrideName) {
            symbol.name = *overrideName;
        }
        else {
            return false;
        }
    }
    symbol.range = toRange(token.range(), m_sourceManager);
    symbol.selectionRange = symbol.range;
    return true;
}

// Deal with recursing down through child nodes
void SymbolTreeVisitor::handleRecursive(const SyntaxNode& node, lsp::DocumentSymbol& symbol) {
    if (m_sourceManager.isMacroLoc(node.sourceRange().start())) {
        return;
    }

    symbol.range = toRange(node.sourceRange(), m_sourceManager);
    // A synthesized child can anchor the syntax range after the physical name.
    // This occurs with the implicit data type of a labeled coverpoint.
    if (symbol.selectionRange.start < symbol.range.start)
        symbol.range.start = symbol.selectionRange.start;
    if (symbol.range.end < symbol.selectionRange.end)
        symbol.range.end = symbol.selectionRange.end;

    if (node.getChildCount() != 0) {
        // Store the pointer to the current hierarchy level
        std::vector<lsp::DocumentSymbol>* parentSymbols = m_currentSymbols;

        // Walk down the hierarchy until a matching `handle` is hit
        std::vector<lsp::DocumentSymbol> children;
        m_currentSymbols = &children;
        visitDefault(node);

        if (!children.empty())
            symbol.children = children;

        m_currentSymbols = parentSymbols;
    }

    // LSP rejects symbols with empty names
    if (symbol.name.empty()) {
        return;
    }
    m_currentSymbols->push_back(symbol);
}

std::string nodeStr(const SyntaxNode& node) {
    auto ret = SyntaxPrinter().setIncludeComments(false).print(node).str();
    // Ignore leading trivia when using printed text as a label or detail.
    auto firstChar = ret.find_first_not_of(" \t\n\r\v\f");
    if (firstChar != std::string::npos) {
        ret = ret.substr(firstChar);
    }
    return ret;
}

// Common method for iterating over lists of declarations.
void SymbolTreeVisitor::handleDeclList(const auto& node, lsp::SymbolKind kind) {

    for (const DeclaratorSyntax* decl : node.declarators) {
        if (decl) {
            lsp::DocumentSymbol symbol{.detail = nodeStr(*node.type), .kind = kind};
            bool ok = extractRange(decl->name, symbol);
            if (ok) {
                handleRecursive(*decl, symbol);
            }
        }
    }
}

/*
 * Catches all types of begin : end generate blocks
 * The SV LRM allows block names on either side of the begin statement:
 *   myblock: begin
 *   ...
 * or
 *   begin: myblock
 *   ...
 * Slang allows either usage, but not both concurrently.
 * If neither are given, add the block to the symbol tree anonymously.
 */
void SymbolTreeVisitor::handle(const GenerateBlockSyntax& node) {
    lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Struct};

    // Label after `begin` keyword
    bool ok;
    if (node.beginName) {
        ok = extractRange(node.beginName->name, symbol);
    }
    // Label before `begin` keyword
    else if (node.label) {
        ok = extractRange(node.label->name, symbol);
    }
    else {
        ok = extractRange(node.begin, symbol, "<anonymous block>");
    }

    if (ok) {
        handleRecursive(node, symbol);
    }
}

// Handle module and external module declarations
void SymbolTreeVisitor::handleModule(const auto& node) {
    if (node.header) {
        lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Module};
        bool ok = extractRange(node.header->name, symbol);
        if (ok) {
            handleRecursive(node, symbol);
        }
        else {
            visitDefault(node);
        }
    }
}

void SymbolTreeVisitor::handle(const ModuleDeclarationSyntax& node) {
    handleModule(node);
}

void SymbolTreeVisitor::handle(const ExternModuleDeclSyntax& node) {
    handleModule(node);
}

void SymbolTreeVisitor::handle(const ClassDeclarationSyntax& node) {
    lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Class};

    bool ok = extractRange(node.name, symbol);
    if (ok) {
        handleRecursive(node, symbol);
    }
    else {
        visitDefault(node);
    }
}

void SymbolTreeVisitor::handleTypedef(const auto& node, lsp::SymbolKind kind) {
    lsp::DocumentSymbol symbol{.kind = kind};
    bool ok = extractRange(node.name, symbol);
    if (ok) {
        symbol.selectionRange = toRange(node.typedefKeyword.range(), m_sourceManager);
        handleRecursive(node, symbol);
    }
}

void SymbolTreeVisitor::handle(const TypedefDeclarationSyntax& node) {
    handleTypedef(node, node.type->kind == SyntaxKind::EnumType ? lsp::SymbolKind::Enum
                                                                : lsp::SymbolKind::Struct);
}

void SymbolTreeVisitor::handle(const ForwardTypedefDeclarationSyntax& node) {
    handleTypedef(node, lsp::SymbolKind::Struct);
}

// Handle hierarchical instantiations; e.g., module instances
void SymbolTreeVisitor::handle(const HierarchyInstantiationSyntax& node) {
    lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Module};
    if (node.parameters) {
        symbol.detail = nodeStr(*node.parameters);
    }
    bool ok = extractRange(node.type, symbol);
    if (ok) {
        handleRecursive(node, symbol);
    }
}

void SymbolTreeVisitor::handle(const HierarchicalInstanceSyntax& node) {
    if (node.decl) {
        lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Object};
        bool ok = extractRange(node.decl->name, symbol);
        if (ok) {
            handleRecursive(node, symbol);
        }
    }
}

void SymbolTreeVisitor::handle(const ProceduralBlockSyntax& node) {
    lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Event};
    bool ok = extractRange(node.keyword, symbol);
    if (ok) {
        handleRecursive(node, symbol);
    }
}

void SymbolTreeVisitor::handle(const StatementSyntax& node) {
    if (node.label)
        handleNamed(node, node.label->name, lsp::SymbolKind::Object);
    else
        visitDefault(node);
}

void SymbolTreeVisitor::handle(const BlockStatementSyntax& node) {
    if (node.blockName)
        handleNamed(node, node.blockName->name, lsp::SymbolKind::Object);
    else
        handle(static_cast<const StatementSyntax&>(node));
}

void SymbolTreeVisitor::handleStatement(const StatementSyntax& node,
                                        const slang::parsing::Token& keyword) {
    handleNamed(node, node.label ? node.label->name : keyword, lsp::SymbolKind::Object);
}

void SymbolTreeVisitor::handle(const ConditionalStatementSyntax& node) {
    if (!node.label && node.parent && node.parent->kind == SyntaxKind::ElseClause) {
        visitDefault(node);
        return;
    }
    handleStatement(node, node.ifKeyword);
}

void SymbolTreeVisitor::handle(const ElseClauseSyntax& node) {
    lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Object};
    bool ok = extractRange(node.elseKeyword, symbol);
    if (ok) {
        if (const auto* conditional = node.clause->as_if<ConditionalStatementSyntax>()) {
            symbol.name = "else if";
            symbol.selectionRange =
                toRange(slang::SourceRange(node.elseKeyword.range().start(),
                                           conditional->ifKeyword.range().end()),
                        m_sourceManager);
        }
        handleRecursive(node, symbol);
    }
}

void SymbolTreeVisitor::handle(const ForLoopStatementSyntax& node) {
    handleStatement(node, node.forKeyword);
}

void SymbolTreeVisitor::handle(const CaseStatementSyntax& node) {
    handleStatement(node, node.caseKeyword);
}

void SymbolTreeVisitor::handleNamed(const SyntaxNode& node, const slang::parsing::Token& name,
                                    lsp::SymbolKind kind, std::optional<std::string> detail) {
    lsp::DocumentSymbol symbol{.detail = std::move(detail), .kind = kind};
    if (extractRange(name, symbol))
        handleRecursive(node, symbol);
    else
        visitDefault(node);
}

void SymbolTreeVisitor::handleNamedItems(const SyntaxNode& declaration, const auto& items,
                                         lsp::SymbolKind kind) {
    for (auto* item : items)
        handleNamed(items.size() == 1 ? declaration : static_cast<const SyntaxNode&>(*item),
                    item->name, kind);
}

void SymbolTreeVisitor::handleSubroutine(const SyntaxNode& node,
                                        const FunctionPrototypeSyntax& prototype,
                                        std::optional<std::string> detail) {
    if (!prototype.name || node.getFirstToken().location().buffer() != m_buffer) {
        visitDefault(node);
        return;
    }

    auto& name = *prototype.name;
    lsp::DocumentSymbol symbol{.detail = std::move(detail), .kind = lsp::SymbolKind::Function};
    if (!extractRange(name.getLastToken(), symbol)) {
        visitDefault(node);
        return;
    }
    if (name.kind == SyntaxKind::ScopedName) {
        // Preserve qualified names and their selection while keeping source trivia out of the label.
        symbol.name = nodeStr(name);
        symbol.selectionRange = toRange(name.sourceRange(), m_sourceManager);
    }
    handleRecursive(node, symbol);
}

void SymbolTreeVisitor::handle(const FunctionDeclarationSyntax& node) {
    if (node.prototype) {
        handleSubroutine(node, *node.prototype);
    }
}

void SymbolTreeVisitor::handle(const DPIImportSyntax& node) {
    handleSubroutine(node, *node.method, nodeStr(node));
}

void SymbolTreeVisitor::handle(const DPIExportSyntax& node) {
    // A written C alias declares a second name. The SV name refers to the existing subroutine.
    if (node.c_identifier)
        handleNamed(node, node.c_identifier, lsp::SymbolKind::Function, nodeStr(node));
}

void SymbolTreeVisitor::handle(const CheckerDeclarationSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Class);
}

void SymbolTreeVisitor::handle(const ClockingDeclarationSyntax& node) {
    if (node.blockName)
        handleNamed(node, node.blockName, lsp::SymbolKind::Object);
    else
        handle(static_cast<const MemberSyntax&>(node));
}

void SymbolTreeVisitor::handle(const ClockingItemSyntax& node) {
    handleNamedItems(node, node.decls, lsp::SymbolKind::Variable);
}

void SymbolTreeVisitor::handle(const PropertyDeclarationSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Property);
}

void SymbolTreeVisitor::handle(const SequenceDeclarationSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Function);
}

void SymbolTreeVisitor::handle(const LetDeclarationSyntax& node) {
    handleNamed(node, node.identifier, lsp::SymbolKind::Function);
}

void SymbolTreeVisitor::handle(const ImmediateAssertionStatementSyntax& node) {
    if (node.label && (!node.parent || node.parent->kind != SyntaxKind::ImmediateAssertionMember))
        handleNamed(node, node.label->name, lsp::SymbolKind::Event);
    else
        visitDefault(node);
}

void SymbolTreeVisitor::handle(const ConcurrentAssertionStatementSyntax& node) {
    if (node.label && (!node.parent || node.parent->kind != SyntaxKind::ConcurrentAssertionMember))
        handleNamed(node, node.label->name, lsp::SymbolKind::Event);
    else
        visitDefault(node);
}

void SymbolTreeVisitor::handle(const CovergroupDeclarationSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Class);
}

void SymbolTreeVisitor::handle(const CoverpointSyntax& node) {
    if (node.label)
        handleNamed(node, node.label->name, lsp::SymbolKind::Field);
    else
        visitDefault(node);
}

void SymbolTreeVisitor::handle(const CoverageBinsSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Field);
}

void SymbolTreeVisitor::handle(const BinsSelectionSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Field);
}

void SymbolTreeVisitor::handle(const ConstraintDeclarationSyntax& node) {
    handleNamed(node, node.name->getLastToken(), lsp::SymbolKind::Object);
}

void SymbolTreeVisitor::handle(const ConstraintPrototypeSyntax& node) {
    handleNamed(node, node.name->getLastToken(), lsp::SymbolKind::Object);
}

void SymbolTreeVisitor::handle(const ProductionSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Function);
}

void SymbolTreeVisitor::handle(const RandSequenceStatementSyntax& node) {
    handleStatement(node, node.randsequence);
}

void SymbolTreeVisitor::handle(const UdpDeclarationSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Module);
}

void SymbolTreeVisitor::handle(const ExternUdpDeclSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Module);
}

void SymbolTreeVisitor::handle(const ModportDeclarationSyntax& node) {
    handleNamedItems(node, node.items, lsp::SymbolKind::Interface);
}

void SymbolTreeVisitor::handle(const SpecparamDeclarationSyntax& node) {
    handleNamedItems(node, node.declarators, lsp::SymbolKind::Constant);
}

void SymbolTreeVisitor::handle(const ConfigDeclarationSyntax& node) {
    handleNamed(node, node.name, lsp::SymbolKind::Object);
}

void SymbolTreeVisitor::handle(const NetDeclarationSyntax& node) {
    handleDeclList(node, lsp::SymbolKind::Variable);
}

void SymbolTreeVisitor::handle(const LocalVariableDeclarationSyntax& node) {
    handleDeclList(node, lsp::SymbolKind::Variable);
}

void SymbolTreeVisitor::handle(const DataDeclarationSyntax& node) {
    handleDeclList(node, lsp::SymbolKind::Variable);
}

void SymbolTreeVisitor::handle(const StructUnionMemberSyntax& node) {
    handleDeclList(node, lsp::SymbolKind::Field);
}

void SymbolTreeVisitor::handle(const EnumTypeSyntax& node) {
    for (const DeclaratorSyntax* decl : node.members) {
        if (decl) {
            lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::EnumMember};
            bool ok = extractRange(decl->name, symbol);
            if (ok) {
                handleRecursive(*decl, symbol);
            }
        }
    }
}

void SymbolTreeVisitor::handle(const PortDeclarationSyntax& node) {
    for (const DeclaratorSyntax* decl : node.declarators) {
        if (decl) {
            lsp::DocumentSymbol symbol{.detail = nodeStr(*node.header),
                                       .kind = lsp::SymbolKind::Interface};
            bool ok = extractRange(decl->name, symbol);
            if (ok) {
                handleRecursive(*decl, symbol);
            }
        }
    }
}

void SymbolTreeVisitor::handle(const ImplicitAnsiPortSyntax& node) {
    lsp::DocumentSymbol symbol{.detail = nodeStr(*node.header), .kind = lsp::SymbolKind::Interface};
    bool ok = extractRange(node.declarator->name, symbol);
    if (ok && !m_sourceManager.isMacroLoc(node.sourceRange().start())) {
        symbol.range = toRange(node.sourceRange(), m_sourceManager);
        m_currentSymbols->push_back(symbol);
    }
}

void SymbolTreeVisitor::handle(const ParameterDeclarationStatementSyntax& node) {
    visitDefault(node);
}

void SymbolTreeVisitor::handle(const ParameterDeclarationSyntax& node) {
    handleDeclList(node, lsp::SymbolKind::TypeParameter);
}

void SymbolTreeVisitor::handle(const MemberSyntax& node) {
    lsp::DocumentSymbol symbol{.kind = lsp::SymbolKind::Object};
    bool ok = extractRange(node.getFirstToken(), symbol);
    if (ok) {
        handleRecursive(node, symbol);
    }
}

} // namespace server
