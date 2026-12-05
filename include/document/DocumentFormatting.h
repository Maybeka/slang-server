// SPDX-License-Identifier: MIT
#pragma once

#include "lsp/LspTypes.h"
#include "lsp/RequestContext.h"
#include <string_view>
#include <vector>

#include "slang/text/SourceLocation.h"

namespace slang::syntax {
class SyntaxTree;
}

namespace server {

/// Format whitespace backed by physical tokens in the current document.
std::vector<lsp::TextEdit> formatDocument(std::string_view text,
                                          const slang::syntax::SyntaxTree& tree,
                                          slang::BufferID physicalBuffer,
                                          const lsp::FormattingOptions& options,
                                          const lsp::RequestContext& ctx,
                                          bool preserveConditionals = false);

} // namespace server
