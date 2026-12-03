// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#pragma once

#include "ast/InstanceIndexer.h"
#include <optional>
#include <string_view>
#include <unordered_map>

namespace lsp {
class RequestContext;
}

namespace server {

// Owned by the analysis whose semantic graph supplied the representatives.
// The index stores paths and counts. Occurrence-specific symbols are resolved
// from the current graph by callers that actually need them.
class ProjectedInstanceHierarchy {
public:
    struct Module {
        size_t count = 0;
        const slang::ast::DefinitionSymbol* definition = nullptr;
        std::string preferredPath;
        size_t preferredDepth = 0;
        slang::SourceLocation preferredLocation;
    };
    struct Occurrence {
        const slang::ast::InstanceSymbol* representative;
        std::string path;
    };
    using Modules = std::map<std::string_view, Module, std::less<>>;

    explicit ProjectedInstanceHierarchy(slang::ast::Compilation& compilation);
    bool build(const lsp::RequestContext& ctx);
    const Modules& modules() const { return m_modules; }
    std::optional<std::vector<Occurrence>> collect(std::string_view module,
                                                   const lsp::RequestContext& ctx) const;

private:
    slang::ast::Compilation& m_compilation;
    instance_hierarchy::Traversal m_traversal;
    Modules m_modules;
    std::unordered_map<const slang::ast::InstanceBodySymbol*, Modules> m_subtrees;
};

} // namespace server
