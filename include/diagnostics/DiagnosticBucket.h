// SPDX-License-Identifier: MIT
#pragma once

#include "lsp/LspTypes.h"
#include "slang/util/Util.h"

#include <memory>
#include <utility>
#include <variant>
#include <vector>

namespace server {

/// Owns a draft until diagnostic capture seals it for reuse. A sealed bucket
/// remains immutable while a local snapshot or a staged driver can reference it.
class DiagnosticBucket {
public:
    using Values = std::vector<lsp::Diagnostic>;
    using Lease = std::shared_ptr<const Values>;

    DiagnosticBucket() = default;
    DiagnosticBucket(Values values) : storage(std::move(values)) {}

    const Values& values() const {
        if (const auto* draft = std::get_if<Values>(&storage))
            return *draft;
        return *std::get<Lease>(storage);
    }

    size_t size() const { return values().size(); }
    bool empty() const { return values().empty(); }
    const lsp::Diagnostic* data() const { return values().data(); }
    const lsp::Diagnostic& operator[](size_t index) const { return values()[index]; }
    auto begin() const { return values().begin(); }
    auto end() const { return values().end(); }

    bool isSealed() const { return std::holds_alternative<Lease>(storage); }

    /// Consume the existing allocation without relocating any diagnostics.
    Lease seal() {
        if (auto* draft = std::get_if<Values>(&storage))
            storage = std::make_shared<const Values>(std::move(*draft));
        return std::get<Lease>(storage);
    }

    void append(lsp::Diagnostic value) {
        writable().push_back(std::move(value));
    }

    /// Transactions restore a lease, or truncate the mutable original prefix.
    void truncate(size_t size) {
        auto& draft = std::get<Values>(storage);
        SLANG_ASSERT(size <= draft.size());
        draft.resize(size);
    }

private:
    Values& writable() {
        if (const auto* frozen = std::get_if<Lease>(&storage)) {
            Values draft = **frozen;
            storage = std::move(draft);
        }
        return std::get<Values>(storage);
    }

    std::variant<Values, Lease> storage;
};

} // namespace server
