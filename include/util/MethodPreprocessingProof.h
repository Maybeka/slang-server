// SPDX-License-Identifier: MIT
#pragma once
#include "lsp/RequestContext.h"
#include <span>
#include <string_view>
namespace slang::parsing {
struct MacroRefMetadata;
}
namespace slang::syntax {
struct DefineDirectiveSyntax;
}
namespace server {
void validateBodyPreprocessing(std::string_view);
void validateMacroPreprocessing(
    const slang::parsing::MacroRefMetadata&);
void validateMacroPreprocessing(
    std::span<const slang::parsing::MacroRefMetadata>,
    std::span<const slang::syntax::DefineDirectiveSyntax* const> inherited,
    const lsp::RequestContext& ctx = {});
} // namespace server
