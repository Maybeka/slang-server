//------------------------------------------------------------------------------
// SlangExtensions.cpp
// Functions that only deal with slang objects and could potentially go upstream
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "util/SlangExtensions.h"

#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "slang/ast/Compilation.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxNode.h"

namespace server {

using namespace slang;

bool hasValidBuffers(const SourceManager& sm, const std::shared_ptr<syntax::SyntaxTree>& tree) {
    return tree && sm.areLatestSourceBuffers(tree->getSourceBufferIds());
}

void validateUvmMacroEnvironment(const syntax::SyntaxTree& prefix, const syntax::SyntaxTree& tree,
                                 bool includesPrefix,
                                 std::optional<syntax::SyntaxTree::MacroList> originalMacros) {
    // Contract: user source must not replace or undefine the external/UVM macro environment.
    std::unordered_map<std::string_view, const syntax::DefineDirectiveSyntax*> macros;
    const auto finalMacros = tree.getDefinedMacros();
    const auto prefixMacros = originalMacros.value_or(prefix.getDefinedMacros());
    if (prefixMacros.empty())
        return;
    macros.reserve(finalMacros.size());
    for (auto* d : finalMacros)
        macros[d->name.valueText()] = d;
    for (auto* d : prefixMacros) {
        auto name = d->name.valueText();
        if (!d->name.location().valid() || d->name.location() == SourceLocation::NoLocation)
            continue;
        auto it = macros.find(name);
        if (it == macros.end() || it->second != d)
            throw std::runtime_error("UVM / external macro overridden by user source");
    }
    std::unordered_set<const syntax::DefineDirectiveSyntax*> prefixDefinitions;
    auto refs = tree.getMacroRefs();
    if (includesPrefix) {
        const auto count = prefix.getMacroRefs().size();
        if (refs.size() < count)
            throw std::runtime_error("composed UVM macro references are incomplete");
        refs = refs.subspan(count);
    }
    for (const auto& ref : refs) {
        if (!ref.syntax || ref.syntax->kind != syntax::SyntaxKind::UndefDirective || !ref.definition)
            continue;
        // The final table alone cannot prove that a definition survived the
        // entire parse. Check the exact origin recorded on each active undef.
        if (prefixDefinitions.empty())
            prefixDefinitions.insert(prefixMacros.begin(), prefixMacros.end());
        if (prefixDefinitions.contains(ref.definition))
            throw std::runtime_error("UVM macro undefined by user source");
    }
}

const ast::Type& unwrapErrorType(const ast::Type& type) {
    auto& canonicalType = type.getCanonicalType();
    if (canonicalType.kind == ast::SymbolKind::ErrorType) {
        if (auto* child = canonicalType.as<ast::ErrorType>().child)
            return child->getCanonicalType();
    }
    return canonicalType;
}

const ast::Type* getTypeParameterTargetType(const ast::Type& type) {
    const ast::Type* result = nullptr;
    for (auto current = &type; auto alias = current->as_if<ast::TypeAliasType>();) {
        auto syntax = alias->getSyntax();
        const bool parameter = syntax && syntax->parent &&
                               syntax->parent->kind == syntax::SyntaxKind::TypeParameterDeclaration;
        auto scope = alias->getParentScope();
        auto view = scope ? scope->getCompilation().getInstanceBodyTypePresentation(*alias)
                          : nullptr;
        const bool transparent = view && view->transparent;
        if (!parameter && !transparent)
            break;
        const auto& target = alias->targetType.getType();
        if (target.isError())
            return nullptr;
        current = &target;
        if (parameter || result)
            result = current;
    }
    return result;
}

const syntax::ExplicitNonAnsiPortSyntax* getExplicitNonAnsiPort(const ast::Symbol& symbol) {
    if (symbol.kind != ast::SymbolKind::Port && symbol.kind != ast::SymbolKind::MultiPort)
        return nullptr;
    auto* syntax = symbol.getSyntax();
    if (!syntax)
        return nullptr;
    if (auto* port = syntax->as_if<syntax::ExplicitNonAnsiPortSyntax>())
        return port;
    auto* parent = syntax->parent.get();
    return parent ? parent->as_if<syntax::ExplicitNonAnsiPortSyntax>() : nullptr;
}

SourceLocation getReferenceDeclarationLocation(const ast::Symbol& symbol) {
    if (auto* port = getExplicitNonAnsiPort(symbol))
        return port->name.location();
    return symbol.location;
}

const ast::ForwardingTypedefSymbol* getFirstForwardTypedef(const ast::Symbol& symbol) {
    if (const auto* alias = symbol.as_if<ast::TypeAliasType>())
        return alias->getFirstForwardDecl();
    if (const auto* type = symbol.as_if<ast::ClassType>()) {
        if (const auto* forward = type->getFirstForwardDecl())
            return forward;
        return type->genericClass ? type->genericClass->getFirstForwardDecl() : nullptr;
    }
    if (const auto* generic = symbol.as_if<ast::GenericClassDefSymbol>())
        return generic->getFirstForwardDecl();
    return nullptr;
}

} // namespace server
