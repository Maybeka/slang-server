//------------------------------------------------------------------------------
// KeywordCompletions.cpp
// SystemVerilog keyword completions.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "completions/KeywordCompletions.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

#include "slang/parsing/LexerFacts.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/SyntaxTree.h"

namespace server::completions {

void addKeywordCompletions(std::vector<lsp::CompletionItem>& results,
                           const slang::syntax::SyntaxTree& tree, slang::SourceLocation cursor) {
    using slang::parsing::LexerFacts;
    using slang::parsing::PreprocessorMetadata;
    using slang::parsing::PreprocessorOptions;

    const auto* options = tree.options().get<PreprocessorOptions>();
    auto version = LexerFacts::getDefaultKeywordVersion(
        options ? options->languageVersion : slang::LanguageVersion::Default);
    const auto& changes = tree.getPreprocessorMetadata().keywordVersionChanges;
    if (auto it = changes.find(cursor.buffer()); it != changes.end()) {
        const auto& states = it->second;
        auto next = std::ranges::upper_bound(states, cursor.offset(), {},
                                            &PreprocessorMetadata::KeywordVersionChange::offset);
        if (next != states.begin())
            version = (next - 1)->version;
    }
    const auto& keywords = *LexerFacts::getKeywordTable(version);

    static constexpr std::array moduleMemberKeywords{"logic", "assign", "wire", "reg"};
    for (std::string_view keyword : moduleMemberKeywords) {
        if (!keywords.contains(keyword))
            continue;
        results.push_back(lsp::CompletionItem{
            .label = std::string(keyword),
            .kind = lsp::CompletionItemKind::Keyword,
            .documentation = std::nullopt,
            .filterText = std::string(keyword),
        });
    }

    static constexpr std::array snippets{
        std::pair{"always_ff", "always_ff @($0) begin\n\t\nend"},
        std::pair{"always_comb", "always_comb begin\n\t$0\nend"},
        std::pair{"always_latch", "always_latch begin\n\t$0\nend"},
    };
    for (const auto& [keyword, snippet] : snippets) {
        if (!keywords.contains(keyword))
            continue;
        results.push_back(lsp::CompletionItem{
            .label = keyword,
            .kind = lsp::CompletionItemKind::Snippet,
            .documentation = std::nullopt,
            .filterText = keyword,
            .insertText = snippet,
            .insertTextFormat = lsp::InsertTextFormat::Snippet,
        });
    }
}

} // namespace server::completions
