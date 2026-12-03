// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "ast/ProjectedInstanceHierarchy.h"
#include "lsp/RequestContext.h"
#include <algorithm>
#include <tuple>
#include <unordered_set>

namespace server {
namespace {
using namespace slang::ast;

std::optional<std::string_view> instanceSuffix(std::string_view path, std::string_view base) {
    if (!path.starts_with(base) || path.size() <= base.size() || path[base.size()] != '.')
        return std::nullopt;
    return path.substr(base.size());
}

bool compatible(const Compilation& owner, const InstanceSymbol& instance,
                const InstanceBodySymbol& representative) {
    return representative.parentInstance && &representative.getCompilation() == &owner &&
           &representative.getDefinition() == &instance.getDefinition() &&
           representative.flags == instance.body.flags && !representative.hierarchyOverrideNode &&
           !instance.body.hierarchyOverrideNode;
}

void considerPreferred(ProjectedInstanceHierarchy::Module& module, std::string path,
                       slang::SourceLocation location) {
    auto rank = [](size_t depth, slang::SourceLocation loc, std::string_view path) {
        return std::tuple{depth, !loc.valid(),
                          loc.valid() ? loc : slang::SourceLocation::NoLocation, path};
    };
    const size_t depth = std::ranges::count(path, '.');
    if (module.preferredPath.empty() || rank(depth, location, path) <
            rank(module.preferredDepth, module.preferredLocation, module.preferredPath)) {
        module.preferredPath = std::move(path);
        module.preferredDepth = depth;
        module.preferredLocation = location;
    }
}
} // namespace

ProjectedInstanceHierarchy::ProjectedInstanceHierarchy(Compilation& compilation) :
    m_compilation(compilation),
    m_traversal{.deferLeafElaboration = true,
                .skipInactiveGenerate = !compilation.hasFlag(CompilationFlags::CheckUninstantiated)} {
}

bool ProjectedInstanceHierarchy::build(const lsp::RequestContext& ctx) {
    std::unordered_set<const InstanceBodySymbol*> building;
    bool supported = true;
    auto walk = [&](auto&& self, const Scope& scope, Modules& modules) -> void {
        m_traversal.visitChildren(scope, [&](const InstanceSymbol& occurrence) {
            ctx.checkpoint("during projected hierarchy publication");
            if (!supported || occurrence.body.flags.has(InstanceFlags::Uninstantiated))
                return;
            auto& definition = occurrence.getDefinition();
            auto& module = modules[definition.name];
            if (++module.count == 1)
                module.definition = &definition;
            auto path = occurrence.getHierarchicalPath();
            const auto* syntax = occurrence.getSyntax();
            considerPreferred(module, path, syntax ? syntax->sourceRange().start()
                                                     : occurrence.location);

            const auto* representative = m_compilation.getCanonicalInstanceBody(occurrence);
            if (!representative || representative == &occurrence.body) {
                self(self, occurrence.body, modules);
                return;
            }
            if (!compatible(m_compilation, occurrence, *representative) ||
                building.contains(representative)) {
                supported = false;
                return;
            }
            auto [entry, inserted] = m_subtrees.try_emplace(representative);
            const auto& subtree = entry->second;
            if (inserted) {
                building.insert(representative);
                self(self, *representative, entry->second);
                building.erase(representative);
            }
            const auto base = representative->parentInstance->getHierarchicalPath();
            for (const auto& [name, child] : subtree) {
                ctx.checkpoint("during projected hierarchy merge");
                auto& result = modules[name];
                if (!result.count)
                    result.definition = child.definition;
                // All paths in this representative receive the same prefix.
                // This preserves their relative depth, location and path ordering.
                const auto suffix = instanceSuffix(child.preferredPath, base);
                if (!suffix) {
                    supported = false;
                    return;
                }
                considerPreferred(result, path + std::string(*suffix), child.preferredLocation);
                result.count += child.count;
            }
        });
    };
    walk(walk, m_compilation.getRoot(), m_modules);
    return supported && !m_subtrees.empty();
}

std::optional<std::vector<ProjectedInstanceHierarchy::Occurrence>>
ProjectedInstanceHierarchy::collect(std::string_view module, const lsp::RequestContext& ctx) const {
    std::vector<Occurrence> result;
    const auto indexed = m_modules.find(module);
    if (indexed == m_modules.end())
        return result;
    result.reserve(indexed->second.count);
    bool supported = true;
    std::unordered_set<const InstanceBodySymbol*> expanding;
    auto walk = [&](auto&& self, const Scope& scope, std::string_view from,
                    std::string_view to) -> void {
        m_traversal.visitChildren(scope, [&](const InstanceSymbol& occurrence) {
            ctx.checkpoint("during projected module path collection");
            if (!supported || occurrence.body.flags.has(InstanceFlags::Uninstantiated))
                return;
            const auto* representative = m_compilation.getCanonicalInstanceBody(occurrence);
            const auto subtree = representative != &occurrence.body
                ? m_subtrees.find(representative)
                : m_subtrees.end();
            const bool matchesModule = occurrence.getDefinition().name == module;
            const bool descendRepresentative = subtree != m_subtrees.end() &&
                                               subtree->second.contains(module);
            std::string path;
            if (matchesModule || descendRepresentative) {
                path = occurrence.getHierarchicalPath();
                if (!from.empty()) {
                    const auto suffix = instanceSuffix(path, from);
                    if (!suffix) {
                        supported = false;
                        return;
                    }
                    path = std::string(to) + std::string(*suffix);
                }
                if (matchesModule)
                    result.push_back({&occurrence, path});
            }
            if (descendRepresentative) {
                if (!expanding.insert(representative).second) {
                    supported = false;
                    return;
                }
                self(self, *representative, representative->parentInstance->getHierarchicalPath(),
                     path);
                expanding.erase(representative);
            }
            else if (subtree == m_subtrees.end())
                self(self, occurrence.body, from, to);
        });
    };
    walk(walk, m_compilation.getRoot(), {}, {});
    if (!supported || result.size() != indexed->second.count)
        return std::nullopt;
    return result;
}

} // namespace server
