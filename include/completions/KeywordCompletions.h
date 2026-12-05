//------------------------------------------------------------------------------
// KeywordCompletions.h
// SystemVerilog keyword completions.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "lsp/LspTypes.h"
#include <vector>

namespace slang {
class SourceLocation;
namespace syntax {
class SyntaxTree;
}
} // namespace slang

namespace server::completions {

void addKeywordCompletions(std::vector<lsp::CompletionItem>& results,
                           const slang::syntax::SyntaxTree& tree, slang::SourceLocation cursor);

} // namespace server::completions
