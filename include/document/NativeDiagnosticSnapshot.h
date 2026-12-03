// SPDX-License-Identifier: MIT
#pragma once

#include "diagnostics/DiagnosticBucket.h"
#include "lsp/LspTypes.h"
#include "lsp/URI.h"
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "slang/diagnostics/Diagnostics.h"

namespace slang::ast {
class Compilation;
}
namespace server {
// One committed native publication. Weak semantic ownership never keeps a retired
// compilation alive. Consumers must lock and verify the owner before reading raw values.
struct NativeDiagnosticSnapshot {
    using OrderKey = std::tuple<std::string, unsigned, unsigned, slang::DiagCode>;
    struct PhysicalDiagnostic {
        URI uri;
        lsp::Diagnostic value;
    };
    struct Route {
        URI uri;
        size_t index;
        std::optional<size_t> bucket;
    };
    struct Rendered {
        std::optional<OrderKey> key;
        std::vector<Route> values;
    };
    std::vector<DiagnosticBucket::Lease> buckets;
    std::vector<lsp::Diagnostic> detached;

    const lsp::Diagnostic& value(const Route& route) const {
        if (route.bucket)
            return (*buckets[*route.bucket])[route.index];
        return detached[route.index];
    }
    std::weak_ptr<slang::ast::Compilation> owner;
    std::weak_ptr<const void> context;
    uint64_t generation = 0;
    std::string config;
    slang::Diagnostics parseDiagnostics;
    slang::Diagnostics driverDiagnostics;
    // Each rendering supplies its physical route after filtering and macro
    // mapping, before editor alias resolution.
    std::array<std::vector<Rendered>, 3> rendered;

    // The caller retains the matching owner for the lifetime of these views.
    std::array<std::span<const slang::Diagnostic>, 3> rawDiagnostics(
        std::span<const slang::Diagnostic> ownerSemantic) const {
        return {parseDiagnostics, ownerSemantic, driverDiagnostics};
    }
};
} // namespace server
