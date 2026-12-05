//------------------------------------------------------------------------------
// SymbolTreeVisitor.h
// Syntax visitor for building LSP document symbol trees
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#pragma once

#include "lsp/LspTypes.h"
#include "lsp/RequestContext.h"
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/SourceManager.h"

namespace server {

class SymbolTreeVisitor : public slang::syntax::SyntaxVisitor<SymbolTreeVisitor> {
public:
    explicit SymbolTreeVisitor(const slang::SourceManager& sourceManager, slang::BufferID buffer);

    std::vector<lsp::DocumentSymbol> getSymbols(std::shared_ptr<slang::syntax::SyntaxTree> tree,
                                                bool macros, slang::BufferID buffer = {},
                                                const lsp::RequestContext& ctx = {});
    void invalidate() {
        m_symbols.clear();
        m_symbolsValid = false;
    }

    template<typename T>
    void visit(const T& node) {
        if (m_requestCtx)
            m_requestCtx->checkpoint("during document symbol traversal");
        slang::syntax::SyntaxVisitor<SymbolTreeVisitor>::visit(node);
    }

    void handle(const slang::syntax::GenerateBlockSyntax& node);

    // ModuleDeclarationSyntax captures:
    //   - module
    //   - interface
    //   - package
    //   - program
    void handle(const slang::syntax::ModuleDeclarationSyntax& node);
    void handle(const slang::syntax::ExternModuleDeclSyntax& node);
    void handle(const slang::syntax::ClassDeclarationSyntax& node);
    void handle(const slang::syntax::TypedefDeclarationSyntax& node);
    void handle(const slang::syntax::ForwardTypedefDeclarationSyntax& node);

    void handle(const slang::syntax::HierarchyInstantiationSyntax& node);
    void handle(const slang::syntax::HierarchicalInstanceSyntax& node);

    void handle(const slang::syntax::ProceduralBlockSyntax& node);
    void handle(const slang::syntax::StatementSyntax& node);
    void handle(const slang::syntax::BlockStatementSyntax& node);
    void handle(const slang::syntax::ConditionalStatementSyntax& node);
    void handle(const slang::syntax::ElseClauseSyntax& node);
    void handle(const slang::syntax::ForLoopStatementSyntax& node);
    void handle(const slang::syntax::CaseStatementSyntax& node);
    void handle(const slang::syntax::RandSequenceStatementSyntax& node);

    // FunctionDeclarationSyntax captures:
    //   - function
    //   - task
    void handle(const slang::syntax::FunctionDeclarationSyntax& node);
    void handle(const slang::syntax::DPIImportSyntax& node);
    void handle(const slang::syntax::DPIExportSyntax& node);

    void handle(const slang::syntax::CheckerDeclarationSyntax& node);
    void handle(const slang::syntax::ClockingDeclarationSyntax& node);
    void handle(const slang::syntax::ClockingItemSyntax& node);
    void handle(const slang::syntax::PropertyDeclarationSyntax& node);
    void handle(const slang::syntax::SequenceDeclarationSyntax& node);
    void handle(const slang::syntax::LetDeclarationSyntax& node);
    void handle(const slang::syntax::ImmediateAssertionStatementSyntax& node);
    void handle(const slang::syntax::ConcurrentAssertionStatementSyntax& node);
    void handle(const slang::syntax::CovergroupDeclarationSyntax& node);
    void handle(const slang::syntax::CoverpointSyntax& node);
    void handle(const slang::syntax::CoverageBinsSyntax& node);
    void handle(const slang::syntax::BinsSelectionSyntax& node);
    void handle(const slang::syntax::ConstraintDeclarationSyntax& node);
    void handle(const slang::syntax::ConstraintPrototypeSyntax& node);
    void handle(const slang::syntax::ProductionSyntax& node);
    void handle(const slang::syntax::UdpDeclarationSyntax& node);
    void handle(const slang::syntax::ExternUdpDeclSyntax& node);
    void handle(const slang::syntax::ModportDeclarationSyntax& node);
    void handle(const slang::syntax::SpecparamDeclarationSyntax& node);
    void handle(const slang::syntax::ConfigDeclarationSyntax& node);

    void handle(const slang::syntax::NetDeclarationSyntax& node);
    void handle(const slang::syntax::LocalVariableDeclarationSyntax& node);
    void handle(const slang::syntax::DataDeclarationSyntax& node);
    void handle(const slang::syntax::StructUnionMemberSyntax& node);
    void handle(const slang::syntax::EnumTypeSyntax& node);
    void handle(const slang::syntax::PortDeclarationSyntax& node);
    void handle(const slang::syntax::ImplicitAnsiPortSyntax& node);
    void handle(const slang::syntax::ParameterDeclarationStatementSyntax& node);
    // ParameterDeclarationSyntax captures:
    //   - parameter
    //   - localparam
    void handle(const slang::syntax::ParameterDeclarationSyntax& node);

    void handle(const slang::syntax::MemberSyntax& node);

private:
    [[nodiscard]] bool extractRange(const slang::parsing::Token& token, lsp::DocumentSymbol& symbol,
                                    std::optional<std::string> overrideName = std::nullopt,
                                    bool allowMacroLocation = false);
    void handleModule(const auto& node);
    void handleTypedef(const auto& node, lsp::SymbolKind kind);
    void handleDeclList(const auto& node, lsp::SymbolKind kind);
    void handleStatement(const slang::syntax::StatementSyntax& node,
                         const slang::parsing::Token& keyword);
    void handleNamed(const slang::syntax::SyntaxNode& node, const slang::parsing::Token& name,
                     lsp::SymbolKind kind, std::optional<std::string> detail = std::nullopt);
    void handleNamedItems(const slang::syntax::SyntaxNode& declaration, const auto& items,
                          lsp::SymbolKind kind);
    void handleSubroutine(const slang::syntax::SyntaxNode& node,
                           const slang::syntax::FunctionPrototypeSyntax& prototype,
                           std::optional<std::string> detail = std::nullopt);
    void handleRecursive(const slang::syntax::SyntaxNode& node, lsp::DocumentSymbol& symbol);

    const slang::SourceManager& m_sourceManager;
    /// Source buffer whose declarations are shown in this document's outline.
    slang::BufferID m_buffer;
    const lsp::RequestContext* m_requestCtx = nullptr;
    bool m_symbolsValid = false;
    bool m_includeMacros = false;
    std::vector<lsp::DocumentSymbol> m_symbols;
    std::vector<lsp::DocumentSymbol>* m_currentSymbols = &m_symbols;
};

} // namespace server
