//------------------------------------------------------------------------------
// SlangExtensions.h
// Functions that only deal with slang objects and could potentially go upstream
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#pragma once

#include <memory>
#include <optional>

#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

namespace slang::ast {
class ForwardingTypedefSymbol;
class Symbol;
class Type;
}

namespace server {

/// @brief Check if a syntax tree has valid (latest) buffers in the source manager
/// @param sm The source manager to check against
/// @param tree The syntax tree to validate
/// @return true if all buffers in the tree are up-to-date
bool hasValidBuffers(const slang::SourceManager& sm,
                     const std::shared_ptr<slang::syntax::SyntaxTree>& tree);

/// Reject replacement or undefinition of the captured external/UVM macro environment.
void validateUvmMacroEnvironment(const slang::syntax::SyntaxTree& prefix,
                                 const slang::syntax::SyntaxTree& tree,
                                 bool includesPrefix = false,
                                 std::optional<slang::syntax::SyntaxTree::MacroList> originalMacros = {});

/// Return the canonical type, unwrapping a recoverable error type when available.
const slang::ast::Type& unwrapErrorType(const slang::ast::Type& type);

/// Return the resolved target of an alias introduced by a type parameter.
const slang::ast::Type* getTypeParameterTargetType(const slang::ast::Type& type);

/// Returns the public declaration of an explicit non-ANSI data port, if any.
const slang::syntax::ExplicitNonAnsiPortSyntax* getExplicitNonAnsiPort(
    const slang::ast::Symbol& symbol);

/// Finds the declaration of the source-level name represented by the symbol.
slang::SourceLocation getReferenceDeclarationLocation(const slang::ast::Symbol& symbol);

/// Returns the first forward declaration attached to a completed type.
const slang::ast::ForwardingTypedefSymbol* getFirstForwardTypedef(const slang::ast::Symbol& symbol);

} // namespace server
