// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#pragma once

#include "Config.h"
#include "lsp/LspTypes.h"
#include "lsp/RequestContext.h"
#include <vector>

#include "slang/ast/Compilation.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxFwd.h"

namespace slang {
class SourceManager;
namespace syntax {
struct NamedPortConnectionSyntax;
struct WildcardPortConnectionSyntax;
struct OrderedPortConnectionSyntax;
struct OrderedParamAssignmentSyntax;
struct InvocationExpressionSyntax;
} // namespace syntax
} // namespace slang

namespace server {

class ShallowAnalysis;

/// Collects syntax nodes for inlay hints and generates hints on demand
class InlayHintCollector {
public:
    InlayHintCollector(const ShallowAnalysis& analysis, lsp::Range range,
                       const Config::InlayHints& config, const lsp::RequestContext& ctx = {});
    /// Get all inlay hints in the specified range
    std::vector<lsp::InlayHint> result;

    void collectHints();

private:
    const ShallowAnalysis& m_analysis;
    const lsp::RequestContext m_ctx;
    lsp::Range m_range;
    slang::ast::Compilation tempComp;

    // Cached config values
    bool m_portTypes;
    bool m_assignmentPatternTypes;
    bool m_activeParameterValues;
    bool m_orderedInstanceNames;
    bool m_wildcardNames;
    int m_funcArgNames;
    int m_macroArgNames;

    /// Handle instances- will show port/param names if ordered, names for wildcards, and types for
    /// named ports
    void handle(const slang::syntax::HierarchyInstantiationSyntax& syntax);
    void handle(const slang::syntax::ParameterDeclarationSyntax& syntax);

    void handle(const slang::syntax::ArgumentListSyntax& syntax);
    void handle(const slang::syntax::SystemTimingCheckSyntax& syntax);
    void addArgumentHint(const slang::syntax::SyntaxNode& argument, std::string_view name);

    /// Handle macro usages- will show argument names for calls with more than one arg
    void handle(const slang::syntax::MacroUsageSyntax& syntax);

    void handle(const slang::syntax::ClassNameSyntax& syntax);

    void handle(const slang::syntax::AssignmentPatternExpressionSyntax& syntax);
};

} // namespace server
