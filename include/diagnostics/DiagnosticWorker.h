// Private, value-only diagnostic job protocol. No compiler object crosses it.
#pragma once
#include "lsp/LspTypes.h"
#include "lsp/URI.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace isolated_diagnostics {
struct RequestFrame;
}

namespace server {
struct DiagnosticRootInput {
    uint32_t file;
    uint64_t sortKey;
};
struct DiagnosticFrozenPrefix {
    uint32_t roots = 0;
    std::vector<std::string> packages;
    std::optional<uint64_t> maxBytes; // Absent when no retention limit is configured.
    // A current parent parse already declined this prefix. This only disables
    // reuse; false still requires the worker's independent positive proof.
    bool nativeOnly = false;
    std::vector<std::string> modules;
    // Active suffix override in this snapshot. It does not certify future inputs.
    bool suffixMacroDecline = false;
};
struct DiagnosticTreeInput {
    std::vector<DiagnosticRootInput> roots;
    // File identities in SyntaxTree::getSourceBufferIds order. Reparse must
    // reproduce this graph, including repeated occurrences of one header.
    std::vector<uint32_t> sources;
    std::vector<uint32_t> predefines;
    // Eligibility hint only. The worker independently proves declarations,
    // preprocessing safety, options, source identity and its own retention budget.
    std::optional<DiagnosticFrozenPrefix> frozenPrefix;
};
struct DiagnosticTargetInput {
    URI uri;
    std::optional<int> version;
    uint32_t tree;
    uint32_t bufferOrdinal;
    std::vector<uint32_t> trees;
    bool packageOnly = false;
};
struct DiagnosticJobMetadata {
    uint32_t schema = 2;
    int parentPid = 0;
    bool utf8Positions = false;
    std::vector<DiagnosticTreeInput> trees;
    std::vector<DiagnosticTargetInput> targets;
    std::optional<uint32_t> preincludeTree;
    std::vector<URI> preincludeUris;
    std::vector<URI> clearUris;
};
struct RenderedDiagnosticDocument {
    URI uri;
    std::optional<int> version;
    std::vector<lsp::Diagnostic> diagnostics;
};
struct RenderedInactiveRegions {
    URI uri;
    std::vector<lsp::Range> regions;
};
struct DiagnosticJobOutput {
    uint32_t schema = 1;
    std::vector<RenderedDiagnosticDocument> documents;
    std::vector<RenderedInactiveRegions> inactiveRegions;
};
namespace diagnostic_snapshot {
struct Input;
}
// A process-local edit to an immutable input snapshot. The worker receives
// the ordinary wire format, with this file's bytes in its original position.
struct DiagnosticSourceReplacement {
    size_t fileIndex;
    std::string bytes;
};
std::string encodeDiagnosticJob(const DiagnosticJobMetadata&, const diagnostic_snapshot::Input&,
                                const DiagnosticSourceReplacement* replacement = nullptr);
isolated_diagnostics::RequestFrame prepareDiagnosticJob(
    const DiagnosticJobMetadata&, std::shared_ptr<const diagnostic_snapshot::Input>,
    std::optional<DiagnosticSourceReplacement> replacement = {});
struct DiagnosticJobStatistics {
    size_t decodedJobs = 0;
    size_t reconstructedOptionSets = 0;
    size_t parsedTrees = 0;
    size_t prefixCaptureParses = 0;
    size_t reusedPrefixes = 0;
    size_t genericPrefixCaptureParses = 0, genericSuffixParses = 0;
    size_t reusedGenericPrefixes = 0, genericDeclines = 0, genericContextResets = 0;
    size_t retainedGenericBytes = 0;
    size_t generatedPreludeProofs = 0;
    size_t retainedContextMeasurements = 0;
    size_t genericPrefixSelectionChecks = 0;
    size_t parseDiagnosticsVisited = 0;
    size_t shallowCompilationBuilds = 0, shallowCompilationReuses = 0;
    size_t fileIndexesSkipped = 0;
    size_t semanticBufferValidations = 0;
    size_t semanticDiagnosticReuses = 0;
    size_t sharedNativeSourceBytes = 0;
    size_t alreadyCertifiedNativeSourceBytes = 0;
};
DiagnosticJobOutput executeDiagnosticJob(std::string_view input,
                                         const std::function<void()>& beforeSemantic = {},
                                         DiagnosticJobStatistics* statistics = nullptr,
                                         std::optional<int> expectedParent = {});

// Serial worker-local ownership only. No SyntaxTree, SourceManager or physical ID
// crosses the value-only job protocol. Destroy the session on parent epoch change.
class DiagnosticJobSession {
public:
    DiagnosticJobSession();
    ~DiagnosticJobSession();
    DiagnosticJobSession(const DiagnosticJobSession&) = delete;
    DiagnosticJobSession& operator=(const DiagnosticJobSession&) = delete;
    DiagnosticJobOutput execute(std::string_view input,
                                const std::function<void()>& beforeSemantic = {},
                                DiagnosticJobStatistics* statistics = nullptr,
                                std::optional<int> expectedParent = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

// Worker mode is entered before constructing the LSP server or its threads.
// Writes only framed protocol output, then exits without static teardown.
[[noreturn]] void runDiagnosticWorker(const std::function<void()>& beforeSemantic = {},
                                      bool persistent = false);
} // namespace server
