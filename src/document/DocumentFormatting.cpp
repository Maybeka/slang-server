// SPDX-License-Identifier: MIT
#include "document/DocumentFormatting.h"

#include "util/Converters.h"
#include <algorithm>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "slang/parsing/Lexer.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

namespace server {
namespace {

using namespace slang;
using namespace slang::parsing;
using namespace slang::syntax;

bool horizontal(char ch) {
    return ch == ' ' || ch == '\t';
}

struct Line {
    size_t start;
    size_t end;
    size_t next;
    bool protectedText = false;
    bool indentAnchor = false;
    int indentChange = 0;
};

std::vector<Line> splitLines(std::string_view text) {
    std::vector<Line> result;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find_first_of("\r\n", start);
        if (end == text.npos)
            end = text.size();
        size_t next = end;
        if (next < text.size()) {
            ++next;
            if (text[end] == '\r' && next < text.size() && text[next] == '\n')
                ++next;
        }
        result.push_back({start, end, next});
        start = next;
    }
    if (result.empty() || result.back().next > result.back().end)
        result.push_back({text.size(), text.size(), text.size()});
    return result;
}

size_t lineAt(const std::vector<Line>& lines, size_t offset) {
    return size_t(std::ranges::upper_bound(lines, offset, {}, &Line::start) - lines.begin() - 1);
}

struct PhysicalToken {
    size_t offset;
    size_t end;
    TokenKind kind;
    SyntaxKind directive;
    size_t line;
};

struct RawSource {
    SourceManager sources;
    SourceBuffer buffer;
    std::vector<PhysicalToken> tokens;
    std::vector<std::pair<TriviaKind, std::string_view>> comments;
    std::vector<DiagCode> diagnostics;

    RawSource(std::string_view text, std::vector<Line>& lines, const lsp::RequestContext& ctx) :
        buffer(sources.assignText(text)) {
        BumpAllocator allocator;
        Diagnostics lexerDiagnostics;
        LexerOptions lexerOptions;
        lexerOptions.maxErrors = std::numeric_limits<uint32_t>::max();
        Lexer lexer(buffer, allocator, lexerDiagnostics, sources, lexerOptions);
        for (size_t decoded = 0;; ++decoded) {
            if ((decoded & 1023) == 0)
                ctx.throwIfCancelled("lexing formatter source");
            auto token = lexer.lex();
            for (const auto& trivia : token.trivia()) {
                if (trivia.kind != TriviaKind::LineComment &&
                    trivia.kind != TriviaKind::BlockComment)
                    continue;
                auto raw = trivia.getRawText();
                comments.emplace_back(trivia.kind, raw);
                const size_t start = size_t(raw.data() - buffer.data.data());
                const size_t first = lineAt(lines, start);
                const size_t last = lineAt(lines, start + raw.size() - 1);
                if (first != last)
                    protect(lines, first, last);
            }
            if (token.kind == TokenKind::EndOfFile)
                break;
            const size_t start = token.location().offset();
            const size_t end = start + token.rawText().size();
            const size_t first = lineAt(lines, start);
            const size_t last = lineAt(lines, end > start ? end - 1 : start);
            if (first != last)
                protect(lines, first, last);
            tokens.push_back(
                {start, end, token.kind,
                 token.kind == TokenKind::Directive ? token.directiveKind() : SyntaxKind::Unknown,
                 first});
        }
        for (const auto& diag : lexerDiagnostics)
            diagnostics.push_back(diag.code);
        protectPreprocessor(lines, ctx);
    }

    static void protect(std::vector<Line>& lines, size_t first, size_t last) {
        for (size_t line = first; line <= last; ++line)
            lines[line].protectedText = true;
    }

    void protectPreprocessor(std::vector<Line>& lines, const lsp::RequestContext& ctx) const {
        // Use raw tokens here, including unknown macro names and arguments in inactive code.
        // Skip the whole physical invocation line and any multiline argument list.
        for (size_t i = 0; i < tokens.size(); ++i) {
            if ((i & 1023) == 0)
                ctx.throwIfCancelled("protecting formatter directives");
            const auto& token = tokens[i];
            if (token.kind == TokenKind::LineContinuation) {
                protect(lines, token.line, std::min(token.line + 1, lines.size() - 1));
                continue;
            }
            if (token.kind != TokenKind::Directive)
                continue;
            lines[token.line].protectedText = true;
            if (token.directive != SyntaxKind::MacroUsage || i + 1 == tokens.size() ||
                tokens[i + 1].kind != TokenKind::OpenParenthesis)
                continue;

            const size_t first = token.line;
            size_t depth = 1;
            i += 2;
            while (i < tokens.size() && depth) {
                if ((i & 1023) == 0)
                    ctx.throwIfCancelled("protecting formatter macro arguments");
                if (tokens[i].kind == TokenKind::OpenParenthesis)
                    ++depth;
                else if (tokens[i].kind == TokenKind::CloseParenthesis)
                    --depth;
                ++i;
            }
            if (!depth)
                protect(lines, first, tokens[--i].line);
            else
                protect(lines, first, lines.size() - 1);
        }
    }

    void protectConditionals(std::vector<Line>& lines) const {
        size_t depth = 0;
        size_t first = 0;
        for (const auto& token : tokens) {
            if (token.directive == SyntaxKind::IfDefDirective ||
                token.directive == SyntaxKind::IfNDefDirective) {
                if (depth++ == 0)
                    first = token.line;
            }
            else if (token.directive == SyntaxKind::EndIfDirective && depth && --depth == 0) {
                protect(lines, first, token.line);
            }
        }
        if (depth)
            protect(lines, first, lines.size() - 1);
    }

    std::string_view raw(const PhysicalToken& token) const {
        return buffer.data.substr(token.offset, token.end - token.offset);
    }

    bool sameTokens(const RawSource& other, const lsp::RequestContext& ctx) const {
        if (tokens.size() != other.tokens.size() || diagnostics != other.diagnostics ||
            comments != other.comments)
            return false;
        for (size_t i = 0; i < tokens.size(); ++i) {
            if ((i & 1023) == 0)
                ctx.throwIfCancelled("checking formatter output");
            if (tokens[i].kind != other.tokens[i].kind ||
                raw(tokens[i]) != other.raw(other.tokens[i]))
                return false;
        }
        return true;
    }
};

bool physical(Token token, BufferID buffer, size_t length) {
    return token && !token.isMissing() && token.location().buffer() == buffer &&
           token.location().offset() < length;
}

bool isOpeningDelimiter(TokenKind kind) {
    return kind == TokenKind::OpenParenthesis || kind == TokenKind::OpenBracket ||
           kind == TokenKind::OpenBrace;
}

bool matchingDelimiter(TokenKind open, TokenKind close) {
    return (open == TokenKind::OpenParenthesis && close == TokenKind::CloseParenthesis) ||
           (open == TokenKind::OpenBracket && close == TokenKind::CloseBracket) ||
           (open == TokenKind::OpenBrace && close == TokenKind::CloseBrace);
}

struct Region {
    Token open;
    Token close;
};

Region bodyRegion(const SyntaxNode& node) {
    if (const auto* declaration = node.as_if<ModuleDeclarationSyntax>())
        return {declaration->header->semi, declaration->endmodule};
    if (const auto* declaration = node.as_if<ClassDeclarationSyntax>())
        return {declaration->semi, declaration->endClass};
    if (const auto* declaration = node.as_if<FunctionDeclarationSyntax>())
        return {declaration->semi, declaration->end};
    if (const auto* declaration = node.as_if<CovergroupDeclarationSyntax>())
        return {declaration->semi, declaration->endgroup};
    if (const auto* declaration = node.as_if<SequenceDeclarationSyntax>())
        return {declaration->semi, declaration->end};
    if (const auto* declaration = node.as_if<PropertyDeclarationSyntax>())
        return {declaration->semi, declaration->end};
    if (const auto* declaration = node.as_if<CheckerDeclarationSyntax>())
        return {declaration->semi, declaration->end};
    if (const auto* block = node.as_if<BlockStatementSyntax>())
        return {block->begin, block->end};
    if (const auto* block = node.as_if<GenerateBlockSyntax>())
        return {block->begin, block->end};
    if (const auto* block = node.as_if<GenerateRegionSyntax>())
        return {block->keyword, block->endgenerate};
    if (const auto* statement = node.as_if<CaseStatementSyntax>())
        return {statement->matchesOrInside ? statement->matchesOrInside : statement->closeParen,
                statement->endcase};
    if (const auto* statement = node.as_if<CaseGenerateSyntax>())
        return {statement->closeParen, statement->endCase};
    return {};
}

void addIndent(Region region, BufferID buffer, std::string_view text, std::vector<Line>& lines) {
    if (!physical(region.open, buffer, text.size()) || !physical(region.close, buffer, text.size()))
        return;
    const size_t open = region.open.location().offset();
    const size_t close = region.close.location().offset();
    if (open >= close)
        return;
    const size_t first = lineAt(lines, open) + 1;
    size_t last = lineAt(lines, close);
    const auto prefix = text.substr(lines[last].start, close - lines[last].start);
    if (std::ranges::all_of(prefix, horizontal))
        lines[last].indentAnchor = true;
    else
        ++last;
    if (first < last) {
        ++lines[first].indentChange;
        if (last < lines.size())
            --lines[last].indentChange;
    }
}

struct SyntaxTokens {
    std::vector<size_t> physicalOffsets;
    std::vector<size_t> binaryOperators;
};

SyntaxTokens readLayout(const SyntaxTree& tree, BufferID buffer, std::string_view text,
                        std::vector<Line>& lines, const lsp::RequestContext& ctx) {
    SyntaxTokens tokens;
    // The worklist lives on the heap. Long left-associated expressions have deep CSTs.
    std::vector<const SyntaxNode*> pending{&tree.root()};
    for (size_t visited = 0; !pending.empty(); ++visited) {
        if ((visited & 1023) == 0)
            ctx.throwIfCancelled("traversing formatter syntax");
        const auto& node = *pending.back();
        pending.pop_back();
        if (MemberSyntax::isKind(node.kind) || StatementSyntax::isKind(node.kind)) {
            auto first = node.tokens_begin();
            if (first != node.tokens_end() && physical(*first, buffer, text.size())) {
                auto token = *first;
                const auto offset = token.location().offset();
                auto& line = lines[lineAt(lines, offset)];
                if (std::ranges::all_of(text.substr(line.start, offset - line.start), horizontal))
                    line.indentAnchor = true;
            }
        }
        addIndent(bodyRegion(node), buffer, text, lines);
        if (const auto* binary = node.as_if<BinaryExpressionSyntax>();
            binary && physical(binary->operatorToken, buffer, text.size())) {
            tokens.binaryOperators.push_back(binary->operatorToken.location().offset());
        }
        Token opener;
        for (size_t i = 0, count = node.getChildCount(); i < count; ++i) {
            if (auto* child = node.childNode(i)) {
                pending.push_back(child);
                continue;
            }
            auto token = node.childToken(i);
            if (!physical(token, buffer, text.size()))
                continue;
            tokens.physicalOffsets.push_back(token.location().offset());
            if (isOpeningDelimiter(token.kind))
                opener = token;
            else if (opener && matchingDelimiter(opener.kind, token.kind)) {
                addIndent({opener, token}, buffer, text, lines);
                opener = {};
            }
        }
    }
    std::ranges::sort(tokens.physicalOffsets);
    std::ranges::sort(tokens.binaryOperators);
    return tokens;
}

bool controlKeyword(TokenKind kind) {
    switch (kind) {
        case TokenKind::IfKeyword:
        case TokenKind::CaseKeyword:
        case TokenKind::CaseXKeyword:
        case TokenKind::CaseZKeyword:
        case TokenKind::ForKeyword:
        case TokenKind::ForeachKeyword:
        case TokenKind::RepeatKeyword:
        case TokenKind::WhileKeyword:
        case TokenKind::WaitKeyword:
            return true;
        default:
            return false;
    }
}

std::optional<std::string_view> whitespaceBetween(const PhysicalToken& left,
                                                  const PhysicalToken& right,
                                                  const SyntaxTokens& syntax) {
    using enum TokenKind;
    if (right.kind == Comma || right.kind == Semicolon || right.kind == CloseParenthesis ||
        right.kind == CloseBracket || left.kind == OpenParenthesis || left.kind == OpenBracket)
        return "";
    if (left.kind == Comma || (left.kind == Semicolon && right.kind != Semicolon) ||
        (controlKeyword(left.kind) && right.kind == OpenParenthesis) || left.kind == Equals ||
        right.kind == Equals || std::ranges::binary_search(syntax.binaryOperators, left.offset) ||
        std::ranges::binary_search(syntax.binaryOperators, right.offset))
        return " ";
    return std::nullopt;
}

std::string formatLine(std::string_view text, const Line& line,
                       std::span<const PhysicalToken> tokens, const SyntaxTokens& syntax,
                       const lsp::FormattingOptions& options, size_t depth) {
    std::string output;
    const auto first = tokens.front().offset;
    auto prefix = text.substr(line.start, first - line.start);
    // Preserve leading comments and continuation alignment already deeper than the block.
    if (std::ranges::all_of(prefix, horizontal)) {
        size_t width = 0;
        for (char ch : prefix)
            width += ch == '\t' ? options.tabSize - width % options.tabSize : 1;
        const size_t indent = depth * options.tabSize;
        if (width > indent && !line.indentAnchor) {
            output.append(prefix);
        }
        else {
            output.append(options.insertSpaces ? indent : depth, options.insertSpaces ? ' ' : '\t');
        }
    }
    else {
        output.append(prefix);
    }
    output.append(text.substr(first, tokens.front().end - first));
    for (size_t i = 1; i < tokens.size(); ++i) {
        const auto& left = tokens[i - 1];
        const auto& right = tokens[i];
        auto gap = text.substr(left.end, right.offset - left.end);
        if (text[left.offset] != '\\' && std::ranges::all_of(gap, horizontal)) {
            if (auto spacing = whitespaceBetween(left, right, syntax))
                gap = *spacing;
        }
        output.append(gap);
        output.append(text.substr(right.offset, right.end - right.offset));
    }
    auto suffix = text.substr(tokens.back().end, line.end - tokens.back().end);
    if (options.trimTrailingWhitespace.value_or(false) && text[tokens.back().offset] != '\\' &&
        std::ranges::all_of(suffix, horizontal))
        suffix = {};
    output.append(suffix);
    return output;
}

} // namespace

std::vector<lsp::TextEdit> formatDocument(std::string_view text, const SyntaxTree& tree,
                                          BufferID physicalBuffer,
                                          const lsp::FormattingOptions& options,
                                          const lsp::RequestContext& ctx,
                                          bool preserveConditionals) {
    if (!options.tabSize || options.tabSize > 256)
        throw lsp::RequestFailed("Formatting tab size must be between 1 and 256");
    auto lines = splitLines(text);
    RawSource raw(text, lines, ctx);
    if (preserveConditionals)
        raw.protectConditionals(lines);
    auto syntax = readLayout(tree, physicalBuffer, text, lines, ctx);
    std::vector<lsp::TextEdit> edits;
    std::string formatted;
    formatted.reserve(text.size());
    int depth = 0;
    size_t tokenBegin = 0;
    std::optional<size_t> lastEditableLine;
    auto addEdit = [&](size_t start, size_t end, std::string replacement) {
        edits.push_back({toRange({{raw.buffer.id, start}, {raw.buffer.id, end}}, raw.sources),
                         std::move(replacement)});
    };
    for (size_t index = 0; index < lines.size(); ++index) {
        if ((index & 1023) == 0)
            ctx.throwIfCancelled("laying out formatter lines");
        const auto& line = lines[index];
        depth += line.indentChange;
        size_t tokenEnd = tokenBegin;
        while (tokenEnd < raw.tokens.size() && raw.tokens[tokenEnd].line == index)
            ++tokenEnd;
        const auto tokens = std::span(raw.tokens).subspan(tokenBegin, tokenEnd - tokenBegin);
        tokenBegin = tokenEnd;
        const auto original = text.substr(line.start, line.end - line.start);
        if (!line.protectedText && !tokens.empty() &&
            std::ranges::all_of(tokens, [&](const auto& token) {
                return std::ranges::binary_search(syntax.physicalOffsets, token.offset);
            })) {
            lastEditableLine = index;
            auto replacement = formatLine(text, line, tokens, syntax, options,
                                          size_t(std::max(0, depth)));
            formatted.append(replacement);
            if (replacement != original)
                addEdit(line.start, line.end, std::move(replacement));
        }
        else {
            formatted.append(original);
        }
        formatted.append(text.substr(line.end, line.next - line.end));
    }
    if (lastEditableLine == lines.size() - 1 && options.insertFinalNewline.value_or(false) &&
        text.back() != '\n' && text.back() != '\r' && text.back() != '\\') {
        // Preserve the existing newline convention. Fold the append into an adjacent edit.
        const auto first = lines.front();
        auto newline = first.next > first.end ? text.substr(first.end, first.next - first.end)
                                              : std::string_view("\n");
        auto end = toPosition({raw.buffer.id, text.size()}, raw.sources);
        if (!edits.empty() && edits.back().range.end == end)
            edits.back().newText.append(newline);
        else
            addEdit(text.size(), text.size(), std::string(newline));
        formatted.append(newline);
    }
    if (options.trimFinalNewlines.value_or(false) && lines.size() > 2) {
        size_t trailing = lines.size() - 1;
        while (trailing && lines[trailing - 1].start == lines[trailing - 1].end &&
               !lines[trailing - 1].protectedText) {
            --trailing;
        }
        // Leave the terminator of the last nonempty line in place.
        if (trailing && trailing != lines.size() - 1 && lastEditableLine == trailing - 1) {
            const size_t remove = text.size() - lines[trailing].start;
            addEdit(lines[trailing].start, text.size(), {});
            formatted.resize(formatted.size() - remove);
        }
    }
    if (!edits.empty()) {
        auto afterLines = splitLines(formatted);
        RawSource after(formatted, afterLines, ctx);
        if (!raw.sameTokens(after, ctx))
            return {};
    }
    return edits;
}

} // namespace server
