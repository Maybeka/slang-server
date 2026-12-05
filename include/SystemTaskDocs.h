// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#pragma once

#include <span>
#include <string_view>
#include <string>
#include <vector>

#include "slang/parsing/KnownSystemName.h"

namespace slang::ast {
enum class SymbolKind;
class SubroutineSymbol;
}

namespace server {

/// @brief Hover documentation for a slang-known system task or method.
///
/// Empty fields are valid for entries that have not yet been documented;
/// `getSystemTaskDoc` returns nullptr for those.
struct SystemTaskDoc {
    /// SystemVerilog signature, e.g. `function int $bits(<type_or_expression>)`.
    std::string_view signature;
    /// Plain-text description; the hover renders it as a paragraph.
    std::string_view description;
    /// IEEE 1800-2017 reference, e.g. `21.2.1`. May be empty.
    std::string_view ieeeSection;
};

/// @returns the documentation for the given slang `KnownSystemName`, or
/// nullptr if `name` is `Unknown` or the entry is not yet documented.
const SystemTaskDoc* getSystemTaskDoc(slang::parsing::KnownSystemName name);

/// Documents the task form of system calls whose behavior depends on statement context.
const SystemTaskDoc* getSystemTaskStatementDoc(slang::parsing::KnownSystemName name);

/// Receiver-specific documentation for methods sharing the same name.
const SystemTaskDoc* getSystemMethodDoc(slang::parsing::KnownSystemName name,
                                      slang::ast::SymbolKind receiverKind);

/// Select scope or object randomization documentation from a bound built-in.
const SystemTaskDoc* getRandomizeDoc(const slang::ast::SubroutineSymbol& method);

/// Render the iterator index signature with its effective method name.
std::string getIteratorIndexSignature(std::string_view name);

struct SystemParameter {
    std::string label;
    std::string name;
};

/// Parse the parameter descriptions of a single documented signature.
std::vector<SystemParameter> getSystemParameters(std::string_view name,
                                                 std::string_view signature);

/// @returns the complete documentation table, indexed by `KnownSystemName`.
std::span<const SystemTaskDoc> getSystemTaskDocs();

struct TimingCheckDoc {
    std::string_view name;
    SystemTaskDoc doc;
};

/// Timing checks are parsed separately from the compiler's system subroutines.
std::span<const TimingCheckDoc> getTimingCheckDocs();
const SystemTaskDoc* getTimingCheckDoc(std::string_view name);

} // namespace server
