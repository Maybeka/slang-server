// SPDX-License-Identifier: MIT
#pragma once

namespace lsp {

// The server's state-owning thread and diagnostic worker each scope the encoding
// to the current connection or snapshot. Source locations always use bytes.
class PositionEncodingScope {
public:
    explicit PositionEncodingScope(bool utf8) : previous(utf8Positions) { utf8Positions = utf8; }
    ~PositionEncodingScope() { utf8Positions = previous; }
    PositionEncodingScope(const PositionEncodingScope&) = delete;
    PositionEncodingScope& operator=(const PositionEncodingScope&) = delete;

    static bool usesUtf8() { return utf8Positions; }

private:
    inline static thread_local bool utf8Positions = true;
    bool previous;
};

} // namespace lsp
