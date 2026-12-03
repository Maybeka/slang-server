// SPDX-License-Identifier: MIT
#pragma once

#include "document/DocumentEdits.h"
#include "slang/text/SourceLocation.h"
#include <stdexcept>
#include <utility>

namespace server {

/// Request-local, exactly-once boundary for an incremental document notification.
/// A preview belongs to this notification only. Cancellation cannot reset an entered boundary.
class DocumentEditTransaction {
public:
    enum class State { Pending, Synchronizing, TextApplied, OverlayCommitted };

    DocumentEditTransaction() = default;
    DocumentEditTransaction(const DocumentEditTransaction&) = delete;
    DocumentEditTransaction& operator=(const DocumentEditTransaction&) = delete;

    State state() const noexcept { return current; }
    bool canSynchronize() const noexcept { return current == State::Pending; }
    std::string_view preview(slang::BufferID source, std::string_view text,
                             std::span<const lsp::TextDocumentContentChangeEvent> changes,
                             bool utf8Columns) {
        if (!canSynchronize())
            throw std::logic_error("cannot preview an already synchronized edit");
        if (previewText.empty() || source != previewSource) {
            previewText = applyDocumentChanges(text, changes, utf8Columns);
            previewSource = source;
        }
        return {previewText.data(), previewText.size() - 1};
    }
    slang::SmallVector<char>* preparedBuffer(slang::BufferID source) {
        return current == State::Synchronizing && source == previewSource && !previewText.empty()
                   ? &previewText
                   : nullptr;
    }

    template<typename Apply>
    void synchronize(Apply&& apply) {
        if (!canSynchronize())
            throw std::logic_error("document edit synchronization already started");
        // Record entry before calling native code: it may throw after mutating text.
        current = State::Synchronizing;
        std::forward<Apply>(apply)();
        current = State::TextApplied;
    }

    void commitOverlay() {
        if (current != State::TextApplied)
            throw std::logic_error("document overlay commit requires synchronized text");
        current = State::OverlayCommitted;
    }

private:
    State current = State::Pending;
    slang::BufferID previewSource;
    slang::SmallVector<char> previewText;
};

} // namespace server
