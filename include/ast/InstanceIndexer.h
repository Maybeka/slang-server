//------------------------------------------------------------------------------
// InstanceIndexer.h
// AST visitor for indexing instance symbols by definition name
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#pragma once

#include <functional>
#include <map>

#include "slang/ast/Compilation.h"
#include "slang/ast/Symbol.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/CheckerSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/util/ScopeGuard.h"

namespace instance_hierarchy {

struct Traversal {
    bool deferLeafElaboration;
    bool skipInactiveGenerate;

    // Visit instance occurrences in semantic member order. The caller chooses
    // which body to visit next, while this traversal owns the scope-kind rules.
    template<typename Visitor>
    void visitChildren(const slang::ast::Scope& scope, Visitor&& visit) const {
        using namespace slang::ast;
        if (deferLeafElaboration && scope.isUnelaboratedHierarchyLeaf())
            return;

        // Subroutines, properties and procedural blocks do not introduce
        // design hierarchy and their members can require lazy binding.
        for (const auto& member : scope.members()) {
            switch (member.kind) {
                case SymbolKind::Instance: visit(member.as<InstanceSymbol>()); break;
                case SymbolKind::InstanceArray:
                    visitChildren(member.as<InstanceArraySymbol>(), visit);
                    break;
                case SymbolKind::CompilationUnit:
                    visitChildren(member.as<CompilationUnitSymbol>(), visit);
                    break;
                case SymbolKind::GenerateBlock: {
                    const auto& block = member.as<GenerateBlockSymbol>();
                    if (!skipInactiveGenerate || !block.isUninstantiated)
                        visitChildren(block, visit);
                    break;
                }
                case SymbolKind::GenerateBlockArray:
                    visitChildren(member.as<GenerateBlockArraySymbol>(), visit);
                    break;
                case SymbolKind::CheckerInstance:
                    visitChildren(member.as<CheckerInstanceSymbol>().body, visit);
                    break;
                case SymbolKind::AnonymousProgram:
                    visitChildren(member.as<AnonymousProgramSymbol>(), visit);
                    break;
                default: break;
            }
        }
    }
};

} // namespace instance_hierarchy

struct InstanceIndexer {
public:
    std::map<std::string, std::vector<const slang::ast::InstanceSymbol*>, std::less<>>
        moduleToInstances;

    void reset(const slang::ast::RootSymbol* root, std::function<void()> checkpoint = {},
               bool deferLeafElaboration = false) {
        const instance_hierarchy::Traversal hierarchy{
            .deferLeafElaboration = deferLeafElaboration,
            .skipInactiveGenerate = deferLeafElaboration &&
                !root->getCompilation().hasFlag(slang::ast::CompilationFlags::CheckUninstantiated),
        };
        moduleToInstances.clear();
        indexScope(*root, hierarchy, checkpoint);
    }

    void clear() { moduleToInstances.clear(); }

    bool empty() const { return moduleToInstances.empty(); }

private:
    void indexScope(const slang::ast::Scope& scope, const instance_hierarchy::Traversal& hierarchy,
                    const std::function<void()>& checkpoint) {
        hierarchy.visitChildren(scope, [&](const slang::ast::InstanceSymbol& symbol) {
            if (checkpoint)
                checkpoint();
            if (symbol.body.flags.has(slang::ast::InstanceFlags::Uninstantiated))
                return;

            const auto name = symbol.getDefinition().name;
            auto entry = moduleToInstances.lower_bound(name);
            if (entry == moduleToInstances.end() || entry->first != name)
                entry = moduleToInstances.try_emplace(entry, std::string{name});
            entry->second.push_back(&symbol);
            indexScope(symbol.body, hierarchy, checkpoint);
        });
    }
};
