//------------------------------------------------------------------------------
// Converters.cpp
// Type conversion utilities for LSP server, primarily between slang and LSP types
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "util/Converters.h"

#include "lsp/PositionEncoding.h"
#include "util/Formatting.h"
#include <algorithm>
#include <cstdint>
#include <fmt/format.h>

#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/text/CharInfo.h"
#include "slang/text/SourceLocation.h"

namespace server {

using namespace slang;

// Runs dfs on the syntax node to find the name token, which will point to the same memory
std::optional<const parsing::Token> findNameToken(const syntax::SyntaxNode* node,
                                                  std::string_view name) {
    // The name and token will occupy the same memory, so match on that
    for (size_t i = 0; i < node->getChildCount(); i++) {
        // check if the child is a token
        auto token = node->childToken(i);
        if (token) {
            if (token.valueText().data() == name.data()) {
                return token;
            }
            continue;
        }
        // check if the child is a node
        auto child = node->childNode(i);
        if (child) {
            auto token = findNameToken(child, name);
            if (token)
                return token;
        }
    }
    return std::nullopt;
}

namespace {
thread_local const BodySourceProjection* bodyProjection = nullptr;
}
BodySourceProjection::BodySourceProjection(
    const SourceManager& sm, BufferID current, BufferID query, size_t oldEnd, size_t newEnd,
    uint32_t baselineBufferLimit, std::span<const ast::SubroutineSymbol* const> queryScopes,
    std::string_view displayedScope) :
    previous(bodyProjection), sources(sm), current(current), query(query), oldEnd(oldEnd),
    newEnd(newEnd), baselineBufferLimit(baselineBufferLimit), queryScopes(queryScopes),
    displayedScope(displayedScope) {
    bodyProjection = this;
}
BodySourceProjection::~BodySourceProjection() {
    bodyProjection = previous;
}
SourceLocation BodySourceProjection::project(SourceLocation location,
                                             const SourceManager& sm) const {
    if (&sm != &sources || !location || location.buffer() == query ||
        location.buffer() == current || location.buffer().getId() >= baselineBufferLimit ||
        sm.getFullPath(location.buffer()) != sm.getFullPath(current))
        return location;
    auto offset = location.offset();
    if (offset >= oldEnd)
        offset = newEnd + (offset - oldEnd);
    return SourceLocation(current, offset);
}

std::string BodySourceProjection::projectLexicalPath(const ast::Symbol& symbol,
                                                     const SourceManager& sm) const {
    auto path = symbol.getLexicalPath();
    if (&sm != &sources || displayedScope.empty())
        return path;
    for (const auto* current = &symbol; current;) {
        for (auto query : queryScopes)
            if (current == query) {
                const auto prefix = query->getLexicalPath();
                if (path.starts_with(prefix))
                    return std::string(displayedScope) + path.substr(prefix.size());
                return path;
            }
        const auto parent = current->getParentScope();
        current = parent ? &parent->asSymbol() : nullptr;
    }
    return path;
}

std::string bodyQueryLexicalPath(const ast::Symbol& symbol, const SourceManager& sources) {
    return bodyProjection ? bodyProjection->projectLexicalPath(symbol, sources)
                          : symbol.getLexicalPath();
}

namespace {
size_t utf16Length(std::string_view text) {
    size_t units = 0;
    for (size_t offset = 0; offset < text.size();) {
        const char c = text[offset];
        if (isNewline(c) || c == '\0')
            break;
        auto length = isASCII(c) ? size_t(1)
                                 : std::max(size_t(1), validUtf8SequenceLength(text.substr(offset)));
        units += length == 4 ? 2 : 1;
        offset += length;
    }
    return units;
}

lsp::Position positionFromPhysicalLocation(SourceLocation location,
                                            const SourceManager& sourceManager) {
    const auto line = sourceManager.getRawLineNumber(location);
    const auto byteColumn = sourceManager.getColumnNumber(location);
    size_t character = byteColumn ? byteColumn - 1 : 0;
    if (character && !lsp::PositionEncodingScope::usesUtf8()) {
        const auto text = sourceManager.getSourceText(location.buffer());
        character = utf16Length(text.substr(location.offset() - character, character));
    }
    return {static_cast<lsp::uint>(line ? line - 1 : 0), static_cast<lsp::uint>(character)};
}

lsp::Position positionFromExpandedLocation(SourceLocation actualLoc,
                                           const SourceManager& sourceManager) {
    if (bodyProjection)
        actualLoc = bodyProjection->project(actualLoc, sourceManager);
    return positionFromPhysicalLocation(actualLoc, sourceManager);
}
} // namespace

lsp::Position toPosition(const SourceLocation& loc, const SourceManager& sourceManager) {
    return positionFromExpandedLocation(sourceManager.getFullyExpandedLoc(loc), sourceManager);
}

std::optional<SourceLocation> toSourceLocation(BufferID buffer, const lsp::Position& position,
                                               const SourceManager& sourceManager) {
    const auto line = size_t(position.line) + 1;
    const bool utf8 = lsp::PositionEncodingScope::usesUtf8();
    if (utf8) {
        auto location = sourceManager.getSourceLocation(buffer, line,
                                                         size_t(position.character) + 1);
        if (location)
            return location;
    }
    const auto lineStart = sourceManager.getSourceLocation(buffer, line, 1);
    if (!lineStart)
        return std::nullopt;
    const auto text = sourceManager.getSourceText(buffer).substr(lineStart->offset());
    return *lineStart + protocolColumnToByte(text, position.character, utf8);
}

size_t utf16ColumnToByte(std::string_view line, uint32_t character) {
    constexpr size_t supplementaryUtf8Length = 4;
    constexpr size_t surrogatePairUtf16Length = 2;
    size_t byteOffset = 0;
    size_t utf16Column = 0;
    while (byteOffset < line.size() && utf16Column < character) {
        char c = line[byteOffset];
        if (isNewline(c) || c == '\0')
            break;
        if (isASCII(c)) {
            byteOffset++;
            utf16Column++;
            continue;
        }
        auto byteLength = std::max(size_t(1), validUtf8SequenceLength(line.substr(byteOffset)));
        utf16Column += byteLength == supplementaryUtf8Length ? surrogatePairUtf16Length : 1;
        byteOffset += byteLength;
    }
    return byteOffset;
}

size_t protocolColumnToByte(std::string_view line, uint32_t character, bool utf8) {
    if (!utf8)
        return utf16ColumnToByte(line, character);

    const auto prefix = line.substr(0, character);
    const auto end = prefix.find_first_of(std::string_view("\r\n\0", 3));
    return end == std::string_view::npos ? prefix.size() : end;
}

namespace {
lsp::Range rangeFromExpandedStart(const SourceRange& range, const SourceManager& sourceManager) {
    const auto start = positionFromExpandedLocation(range.start(), sourceManager);
    if (range.start() == range.end())
        return {start, start};
    // Slang expands the range's start. An end in another buffer may still
    // require macro expansion of its own.
    const auto end = range.start().buffer() == range.end().buffer()
                         ? positionFromExpandedLocation(range.end(), sourceManager)
                         : toPosition(range.end(), sourceManager);
    return {start, end};
}
} // namespace

lsp::Range toRange(const SourceRange& range, const SourceManager& sourceManager) {
    return rangeFromExpandedStart(sourceManager.getFullyExpandedRange(range), sourceManager);
}

lsp::Location toOriginalLocation(const SourceRange& range, const SourceManager& sourceManager) {
    auto origRange = sourceManager.getFullyOriginalRange(range);
    return lsp::Location{
        .uri = URI::fromFile(sourceManager.getFullPath(origRange.start().buffer())),
        .range = toRange(origRange, sourceManager),
    };
}

lsp::Range toRange(const SourceLocation& loc, const SourceManager& sourceManager,
                   const size_t length) {
    auto physical = sourceManager.getFullyExpandedLoc(loc);
    if (bodyProjection)
        physical = bodyProjection->project(physical, sourceManager);
    auto start = positionFromPhysicalLocation(physical, sourceManager);
    lsp::Position end{start};
    if (lsp::PositionEncodingScope::usesUtf8()) {
        end.character += length;
    }
    else if (physical && sourceManager.isFileLoc(physical)) {
        auto text = sourceManager.getSourceText(physical.buffer());
        if (physical.offset() < text.size())
            end.character += utf16Length(text.substr(physical.offset(), length));
    }
    return lsp::Range{.start = start, .end = end};
}

lsp::Location toLocation(const SourceRange& range, const SourceManager& sourceManager,
                         slang::function_ref<URI(BufferID)> sourceUri) {
    auto declRange = sourceManager.getFullyExpandedRange(range);
    const auto buffer = declRange.start().buffer();
    return lsp::Location{.uri = sourceUri ? sourceUri(buffer)
                                         : URI::fromFile(sourceManager.getFullPath(buffer)),
                         .range = rangeFromExpandedStart(declRange, sourceManager)};
}

lsp::Location toLocation(const SourceLocation& loc, const SourceManager& sourceManager,
                         slang::function_ref<URI(BufferID)> sourceUri) {
    auto actualLoc = sourceManager.getFullyExpandedLoc(loc);
    const auto position = positionFromExpandedLocation(actualLoc, sourceManager);
    const auto buffer = actualLoc.buffer();
    return lsp::Location{.uri = sourceUri ? sourceUri(buffer)
                                         : URI::fromFile(sourceManager.getFullPath(buffer)),
                         .range = lsp::Range{.start = position, .end = position}};
}

lsp::SymbolKind toSymbolKind(const syntax::SyntaxKind& kind) {
    switch (kind) {
        case syntax::SyntaxKind::InterfaceDeclaration:
            return lsp::SymbolKind::Interface;
        case syntax::SyntaxKind::ModuleDeclaration:
        case syntax::SyntaxKind::CheckerDeclaration:
        case syntax::SyntaxKind::ProgramDeclaration:
            return lsp::SymbolKind::Module;
        case syntax::SyntaxKind::PackageDeclaration:
            return lsp::SymbolKind::Package;
        case syntax::SyntaxKind::ClassDeclaration:
            return lsp::SymbolKind::Class;
        case syntax::SyntaxKind::FunctionDeclaration:
        case syntax::SyntaxKind::TaskDeclaration:
            return lsp::SymbolKind::Function;
        default:
            return lsp::SymbolKind::Null;
    }
}

lsp::MarkupContent markdown(std::string& md) {
    return lsp::MarkupContent{.kind = lsp::MarkupKindOptions::from_name<"markdown">().str(),
                              .value = md};
}

std::string subroutineString(ast::SubroutineKind kind) {
    switch (kind) {
        case ast::SubroutineKind::Function:
            return "function";
        case ast::SubroutineKind::Task:
            return "task";
        default:
            SLANG_UNREACHABLE;
    }
}

} // namespace server
