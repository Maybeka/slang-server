//------------------------------------------------------------------------------
// MemberCompletions.h
// Lexical, member-access, and scoped-access completions.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "completions/CompletionContext.h"
#include "lsp/LspTypes.h"
#include "lsp/RequestContext.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "slang/ast/Symbol.h"

namespace slang::ast {
class PackageSymbol;
}

namespace slang::parsing {
class Token;
}

namespace server::completions {

/// Base for queries that produce AST member candidates and resolve their deferred data.
class MemberCompletionQuery : public CompletionQuery {
public:
    static std::unique_ptr<CompletionQuery> createLexical(lsp::Range replacementRange,
                                                          slang::SourceLocation cursor,
                                                          bool followedByCall,
                                                          bool followedByInstantiation,
                                                          const slang::parsing::Token*
                                                              constructorPrefix = nullptr);

    static std::unique_ptr<CompletionQuery> createMemberAccess(lsp::Range replacementRange,
                                                               const slang::parsing::Token* dot,
                                                               bool followedByCall);

    static std::unique_ptr<CompletionQuery> createScopedAccess(
        lsp::Range replacementRange, const slang::parsing::Token* receiverToken,
        bool followedByCall);

    static void retainReceiverText(lsp::CompletionItem& item, const SlangDoc& doc);

    /// Resolve a member completion received through completionItem/resolve.
    static void resolveLogical(CompletionDispatch& dispatch, lsp::CompletionItem& item,
                               const lsp::RequestContext& ctx);

    static void resolve(CompletionDispatch& dispatch, lsp::CompletionItem& item,
                        const lsp::RequestContext& ctx,
                        std::shared_ptr<ShallowAnalysis> analysis = {});

    /// Populate deferred member properties while the symbol is already available.
    static void resolve(const slang::ast::Symbol& symbol, lsp::CompletionItem& item,
                        bool resolveCallableEdit = false);

protected:
    using CompletionQuery::CompletionQuery;

    static void addCompletions(std::vector<lsp::CompletionItem>& results,
                               const slang::ast::Scope* scope, CompletionContextKind contextKind,
                               const slang::ast::Scope* originalScope, std::string_view documentUri,
                               bool labelOnly = false, bool deferCallableEdit = false,
                               bool includeImports = true);

    static void addPackageCompletions(std::vector<lsp::CompletionItem>& results,
                                      const slang::ast::PackageSymbol& package,
                                      CompletionContextKind kind,
                                      const slang::ast::Scope* originalScope,
                                      std::string_view documentUri, bool labelOnly,
                                      bool deferCallableEdit);

    static lsp::CompletionItem getHierarchicalCompletion(
        const slang::ast::Symbol& parentSymbol, const slang::ast::Symbol& symbol,
        std::string_view documentUri, bool labelOnly = false, bool deferCallableEdit = false,
        std::string_view completionLabel = {}, const slang::parsing::Token* receiver = nullptr);

    static lsp::CompletionItem getCompletion(const slang::ast::Symbol& symbol,
                                             const slang::ast::Scope* currentScope,
                                             std::string_view documentUri, bool labelOnly,
                                             bool deferCallableEdit);

private:
    struct CompletionData {
        std::string documentUri;
        std::string symbolPath;
        std::string symbolName;
        uint32_t bufferId = 0;
        uint64_t offset = 0;
        slang::ast::SymbolKind symbolKind = slang::ast::SymbolKind::Unknown;
        bool labelOnly = false;
        std::optional<uint32_t> receiverBufferId;
        std::optional<uint64_t> receiverOffset;
        std::optional<uint64_t> receiverTextIdentity;
    };

    static lsp::CompletionItemKind getCompletionKind(const slang::ast::Symbol& symbol);
};

} // namespace server::completions
