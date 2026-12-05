// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "ServerDriver.h"

#include "document/ShallowAnalysis.h"
#include "document/SlangDoc.h"
#include "util/Converters.h"
#include <algorithm>
#include <set>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/syntax/AllSyntax.h"

namespace server {
namespace {

struct Callable {
    lsp::CallHierarchyItem item;
    const ast::SubroutineSymbol* body;
};

const syntax::FunctionPrototypeSyntax* getPrototypeSyntax(const syntax::SyntaxNode& node) {
    if (const auto* declaration = node.as_if<syntax::FunctionDeclarationSyntax>())
        return declaration->prototype;
    if (const auto* method = node.as_if<syntax::ClassMethodDeclarationSyntax>())
        return method->declaration->prototype;
    if (const auto* prototype = node.as_if<syntax::ClassMethodPrototypeSyntax>())
        return prototype->prototype;
    if (const auto* dpi = node.as_if<syntax::DPIImportSyntax>())
        return dpi->method;
    return node.as_if<syntax::FunctionPrototypeSyntax>();
}

std::optional<Callable> describeCallable(const ast::Symbol& symbol, const SourceManager& sources) {
    const auto* subroutine = symbol.as_if<ast::SubroutineSymbol>();
    const auto* prototype = symbol.as_if<ast::MethodPrototypeSymbol>();
    if (!subroutine && !prototype)
        return {};
    if (prototype)
        subroutine = prototype->getSubroutine();
    else if (!subroutine->getSyntax())
        prototype = subroutine->getPrototype();

    // Prefer the implementation for extern methods. Abstract prototypes and
    // imported functions can have incoming calls even though they have no body.
    const auto* declaration = subroutine ? subroutine->getSyntax() : nullptr;
    if (!declaration && prototype)
        declaration = prototype->getSyntax();
    const auto* header = declaration ? getPrototypeSyntax(*declaration) : nullptr;
    if (!header)
        return {};
    const auto name = header->name->getLastToken();
    if (!name || name.isMissing())
        return {};
    const auto selected = sources.getFullyExpandedRange(name.range());
    if (!selected.start().valid())
        return {};
    const auto& file = sources.getFullPath(selected.start().buffer());
    if (file.empty())
        return {};

    const auto full = sources.getFullyExpandedRange(declaration->sourceRange());
    const auto selection = toRange(selected, sources);
    auto range = selection;
    if (full.start().buffer() == selected.start().buffer() &&
        full.end().buffer() == selected.end().buffer()) {
        const auto extent = toRange(full, sources);
        if (extent.start <= selection.start && selection.end <= extent.end)
            range = extent;
    }
    auto kind = prototype ? lsp::SymbolKind::Method : lsp::SymbolKind::Function;
    if (name.kind == parsing::TokenKind::NewKeyword) {
        kind = lsp::SymbolKind::Constructor;
    }
    else if (const auto* parent = symbol.getParentScope();
             parent && parent->asSymbol().kind == ast::SymbolKind::ClassType) {
        kind = lsp::SymbolKind::Method;
    }

    return Callable{
        .item = {.name = std::string(name.valueText()),
                 .kind = kind,
                 .uri = URI::fromFile(file),
                 .range = range,
                 .selectionRange = selection},
        .body = declaration->as_if<syntax::FunctionDeclarationSyntax>() ? subroutine : nullptr,
    };
}

bool sameDeclaration(const lsp::CallHierarchyItem& left, const lsp::CallHierarchyItem& right) {
    return left.uri == right.uri && left.selectionRange == right.selectionRange &&
           left.name == right.name;
}

std::optional<Callable> resolveCallable(const DefinitionInfo& definition,
                                       const lsp::CallHierarchyItem& wanted) {
    for (const auto& target : definition.targets) {
        if (const auto* symbol = std::get_if<DefinitionInfo::SymbolTarget>(&target)) {
            if (auto current = describeCallable(*symbol->symbol, definition.sourceManager.get());
                current && sameDeclaration(current->item, wanted)) {
                return current;
            }
        }
    }
    return {};
}

parsing::Token getCalleeToken(const ast::CallExpression& call) {
    const auto* node = call.syntax;
    while (node) {
        const auto* parentheses = node->as_if<syntax::ParenthesizedExpressionSyntax>();
        if (!parentheses)
            break;
        node = parentheses->expression;
    }
    if (const auto* invocation = node ? node->as_if<syntax::InvocationExpressionSyntax>() : nullptr)
        node = invocation->left;
    return node ? node->getLastToken() : parsing::Token{};
}

template<typename Callback>
void visitBoundCalls(const Callable& caller, const SourceManager& sources,
                     const lsp::RequestContext& ctx, Callback&& visitCall) {
    if (!caller.body)
        return;
    ctx.checkpoint("before resolving a callable body");
    auto visitor = ast::makeVisitor([&](auto& visitor, const ast::CallExpression& call) {
        ctx.checkpoint("while collecting calls from a resolved body");
        if (!call.isSystemCall()) {
            const auto* symbol = std::get<const ast::SubroutineSymbol*>(call.subroutine);
            const auto name = getCalleeToken(call);
            if (name && name.valueText() == symbol->name) {
                const auto source = sources.getFullyExpandedRange(name.range());
                if (source.start().valid() &&
                    sources.getFullPath(source.start().buffer()) == caller.item.uri.getPath()) {
                    if (auto callee = describeCallable(*symbol, sources))
                        visitCall(std::move(callee->item), toRange(source, sources));
                }
            }
        }
        visitor.visitDefault(call);
    });
    caller.body->getBody().visit(visitor);
}

void addRange(std::vector<lsp::Range>& ranges, const lsp::Range& candidate) {
    if (std::ranges::find(ranges, candidate) == ranges.end())
        ranges.push_back(candidate);
}

const ast::SubroutineSymbol* getEnclosingSubroutine(const ast::Scope* scope) {
    while (scope) {
        const auto& symbol = scope->asSymbol();
        if (const auto* subroutine = symbol.as_if<ast::SubroutineSymbol>())
            return subroutine;
        scope = symbol.getParentScope();
    }
    return nullptr;
}

} // namespace

std::vector<lsp::CallHierarchyItem> ServerDriver::getCallableHierarchyItems(
    const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx) {
    std::vector<lsp::CallHierarchyItem> result;
    auto definition = getDefinitionInfoAt(uri, position, ctx);
    if (!definition)
        return result;

    for (const auto& target : definition->targets) {
        if (const auto* symbol = std::get_if<DefinitionInfo::SymbolTarget>(&target)) {
            auto callable = describeCallable(*symbol->symbol, definition->sourceManager.get());
            if (callable && std::ranges::none_of(result, [&](const auto& item) {
                    return sameDeclaration(item, callable->item);
                })) {
                result.push_back(std::move(callable->item));
            }
        }
    }
    return result;
}

std::vector<lsp::CallHierarchyIncomingCall> ServerDriver::getCallableHierarchyIncoming(
    const lsp::CallHierarchyItem& item, const lsp::RequestContext& ctx) {
    std::vector<lsp::CallHierarchyIncomingCall> result;
    auto target = getDefinitionInfoAt(item.uri, item.selectionRange.start, ctx);
    if (!target || !resolveCallable(*target, item))
        return result;

    auto references = getDocReferences(item.uri, item.selectionRange.start, false, ctx);
    if (!references)
        return result;

    // The reference service uses the configured and open document indexes.
    // Rebind the caller's body to distinguish calls from other name uses.
    std::set<std::pair<std::string, lsp::Range>> visited;
    for (const auto& reference : *references) {
        ctx.checkpoint("while collecting callers from references");
        auto document = getDocument(reference.uri);
        if (!document)
            continue;
        auto analysis = document->getAnalysis(ctx);
        const auto& sources = analysis->getSourceManager();
        const auto position = toSourceLocation(analysis->getBuffer(), reference.range.start,
                                               sources);
        const auto* caller = position ? getEnclosingSubroutine(analysis->getScopeAt(*position))
                                      : nullptr;
        if (!caller)
            continue;
        auto source = describeCallable(*caller, sources);
        if (!source ||
            !visited.emplace(source->item.uri.str(), source->item.selectionRange).second)
            continue;
        std::vector<lsp::Range> ranges;
        visitBoundCalls(*source, sources, ctx, [&](const auto& callee, const auto& range) {
            if (sameDeclaration(callee, item))
                addRange(ranges, range);
        });
        if (!ranges.empty())
            result.push_back({.from = std::move(source->item), .fromRanges = std::move(ranges)});
    }
    return result;
}

std::vector<lsp::CallHierarchyOutgoingCall> ServerDriver::getCallableHierarchyOutgoing(
    const lsp::CallHierarchyItem& item, const lsp::RequestContext& ctx) {
    std::vector<lsp::CallHierarchyOutgoingCall> result;
    auto target = getDefinitionInfoAt(item.uri, item.selectionRange.start, ctx);
    if (!target)
        return result;
    auto source = resolveCallable(*target, item);
    if (!source)
        return result;

    visitBoundCalls(*source, target->sourceManager.get(), ctx,
                    [&](lsp::CallHierarchyItem callee, const lsp::Range& range) {
        auto existing = std::ranges::find_if(result, [&](const auto& call) {
            return sameDeclaration(call.to, callee);
        });
        if (existing == result.end())
            result.push_back({.to = std::move(callee), .fromRanges = {range}});
        else
            addRange(existing->fromRanges, range);
    });
    return result;
}

} // namespace server
