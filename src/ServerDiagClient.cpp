//------------------------------------------------------------------------------
// ServerDiagClient.cpp
// Server diagnostic client implementation
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "ServerDiagClient.h"

#include "fmt/format.h"
#include "lsp/LspTypes.h"
#include "lsp/URI.h"
#include "util/Converters.h"
#include "util/Logging.h"
#include <optional>
#include <string_view>
#include <sys/types.h>
#include <unordered_map>

#include "slang/diagnostics/AnalysisDiags.h"
#include "slang/diagnostics/CompilationDiags.h"
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/diagnostics/DriverDiags.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
namespace server {
namespace {
template<typename T, typename Equal>
bool sameOptional(const std::optional<T>& a, const std::optional<T>& b, Equal equal) {
    return a.has_value() == b.has_value() && (!a || equal(*a, *b));
}

// Compare the complete LSP payload before reflection and JSON encoding. Keep
// related notes and optional metadata: matching just message/range loses edits.
bool sameDiagnostic(const lsp::Diagnostic& a, const lsp::Diagnostic& b) {
    return a.range == b.range && a.severity == b.severity && a.source == b.source &&
           a.message == b.message && a.tags == b.tags &&
           sameOptional(a.code, b.code,
                        [](const auto& x, const auto& y) {
                            return x.visit([&](const auto& value) {
                                auto other = rfl::get_if<std::decay_t<decltype(value)>>(&y);
                                return other && value == *other;
                            });
                        }) &&
           sameOptional(a.codeDescription, b.codeDescription,
                        [](const auto& x, const auto& y) { return x.href == y.href; }) &&
           sameOptional(a.relatedInformation, b.relatedInformation,
                        [](const auto& x, const auto& y) {
                            return std::ranges::equal(x, y, [](const auto& l, const auto& r) {
                                return l.location.uri == r.location.uri &&
                                       l.location.range == r.location.range &&
                                       l.message == r.message;
                            });
                        }) &&
           sameOptional(a.data, b.data, [](const auto& x, const auto& y) {
               return rfl::json::write(x) == rfl::json::write(y);
           });
}

size_t diagnosticHash(const lsp::Diagnostic& diagnostic) {
    size_t result = 0;
    auto add = [&]<typename T>(const T& value) {
        result ^= std::hash<T>{}(value) + size_t(0x9e3779b9) + (result << 6) + (result >> 2);
    };
    auto range = [&](const lsp::Range& value) {
        add(value.start.line);
        add(value.start.character);
        add(value.end.line);
        add(value.end.character);
    };
    range(diagnostic.range);
    add(diagnostic.message);
    add(diagnostic.severity);
    add(diagnostic.source);
    add(bool(diagnostic.code));
    if (diagnostic.code) {
        add(diagnostic.code->index());
        diagnostic.code->visit([&](const auto& value) { add(value); });
    }
    add(bool(diagnostic.codeDescription));
    if (diagnostic.codeDescription)
        add(diagnostic.codeDescription->href);
    add(bool(diagnostic.tags));
    if (diagnostic.tags)
        for (auto tag : *diagnostic.tags)
            add(tag);
    add(bool(diagnostic.relatedInformation));
    if (diagnostic.relatedInformation)
        for (const auto& note : *diagnostic.relatedInformation) {
            add(note.location.uri);
            range(note.location.range);
            add(note.message);
        }
    // A hash only selects candidates; every match is checked with the complete
    // payload comparator, including arbitrary data. Collisions cannot hide edits.
    return result;
}
} // namespace

ServerDiagClient::Update::Update(ServerDiagClient& client) : client(client) {
    SLANG_ASSERT(!client.m_update);
    client.m_update = this;
}

void ServerDiagClient::Update::remember(const URI& uri, bool beforeReplacement) {
    auto saved = previous.find(uri);
    if (saved == previous.end()) {
        auto found = client.m_diagnostics.find(uri);
        Previous state{std::nullopt, std::nullopt, client.getVersion(uri),
                       client.m_dirtyUris.contains(uri)};
        if (found != client.m_diagnostics.end()) {
            if (found->second.isSealed())
                state.diagnostics.emplace(found->second);
            else
                state.originalSize = found->second.size();
        }
        saved = previous.try_emplace(uri, std::move(state)).first;
    }
    // Appending leaves the old prefix in place. Before replacing the bucket,
    // discard any speculative suffix and move the original into the record.
    auto& state = saved->second;
    if (beforeReplacement && state.originalSize) {
        auto& current = client.m_diagnostics.at(uri);
        current.truncate(*state.originalSize);
        state.diagnostics.emplace(std::move(current));
        state.originalSize.reset();
    }
}

DiagnosticBucket::Lease ServerDiagClient::sealRendered(const URI& routed) {
    auto& bucket = m_diagnostics.at(routed);
    if (!m_update)
        return bucket.seal();
    const auto found = m_update->previous.find(routed);
    if (found == m_update->previous.end() || !found->second.originalSize)
        return bucket.seal();

    auto& state = found->second;
    const auto originalSize = *state.originalSize;
    SLANG_ASSERT(originalSize <= bucket.size());
    if (originalSize == bucket.size()) {
        auto lease = bucket.seal();
        state.diagnostics.emplace(bucket);
        state.originalSize.reset();
        return lease;
    }
    // Preserve the original prefix before exposing an appended draft as
    // immutable. The rollback destructor can restore it without allocating.
    const auto& values = bucket.values();
    state.diagnostics.emplace(DiagnosticBucket::Values(
        values.begin(), values.begin() + originalSize));
    state.originalSize.reset();
    return bucket.seal();
}

void ServerDiagClient::Update::commit() {
    committed = true;
    client.m_update = nullptr;
}

ServerDiagClient::Update::~Update() {
    if (committed)
        return;
    for (auto& [uri, state] : previous) {
        client.setVersion(uri, state.version);
        if (state.diagnostics)
            client.m_diagnostics.insert_or_assign(uri, std::move(*state.diagnostics));
        else if (state.originalSize)
            client.m_diagnostics.at(uri).truncate(*state.originalSize);
        else
            client.m_diagnostics.erase(uri);
        if (state.dirty)
            client.m_dirtyUris.emplace(uri);
        else
            client.m_dirtyUris.erase(uri);
    }
    client.m_update = nullptr;
}

URI ServerDiagClient::physicalSourceUri(BufferID buffer, const SourceManager& sources) const {
    const auto& path = sources.getFullPath(buffer);
    // The compiler labels temporary option inputs with a line directive.
    // Their physical anonymous names vary with analysis history.
    if (path.native().starts_with("<unnamed_buffer") &&
        sources.getFileName(SourceLocation(buffer, 0)) == "<command-line>")
        return URI::fromFile("<command-line>");
    // Relative names depend on the current directory. Only cache encodings
    // whose meaning is independent of that context, and resolve aliases later.
    if (!m_update || !path.is_absolute())
        return URI::fromFile(path);
    auto& uris = m_update->physicalUris;
    if (auto found = uris.find(path); found != uris.end())
        return found->second;
    return uris.try_emplace(path, URI::fromFile(path)).first->second;
}

lsp::DiagnosticSeverity convertSeverity(slang::DiagnosticSeverity severity) {
    switch (severity) {
        case slang::DiagnosticSeverity::Ignored:
            return lsp::DiagnosticSeverity::Hint;
        case slang::DiagnosticSeverity::Note:
            return lsp::DiagnosticSeverity::Information;
        case slang::DiagnosticSeverity::Warning:
            return lsp::DiagnosticSeverity::Warning;
        case slang::DiagnosticSeverity::Error:
            return lsp::DiagnosticSeverity::Error;
        case slang::DiagnosticSeverity::Fatal:
            return lsp::DiagnosticSeverity::Error;
    }
    return lsp::DiagnosticSeverity::Error;
}

bool isUnusedCode(DiagCode code) {
    if (code.getSubsystem() != slang::DiagSubsystem::Analysis)
        return false;

    // From AnalysisDiags.h - need to keep up to date
    switch (code.getCode()) {
        case slang::diag::UnusedArgument.getCode():
        case slang::diag::UnusedAssertionDecl.getCode():
        // Not quite unused, i.e. not safe for removal
        // case slang::diag::UnusedButSetNet.getCode():
        // case slang::diag::UnusedButSetPort.getCode():
        // case slang::diag::UnusedButSetVariable.getCode():
        case slang::diag::UnusedDefinition.getCode():
        case slang::diag::UnusedGenvar.getCode():
        case slang::diag::UnusedImplicitNet.getCode():
        case slang::diag::UnusedImport.getCode():
        case slang::diag::UnusedNet.getCode():
        case slang::diag::UnusedParameter.getCode():
        case slang::diag::UnusedPort.getCode():
        case slang::diag::UnusedTypeParameter.getCode():
        case slang::diag::UnusedTypedef.getCode():
        case slang::diag::UnusedVariable.getCode():
        case slang::diag::UnusedWildcardImport.getCode():
            return true;
    }
    return false;
}

void ServerDiagClient::addDiagnosticCode(lsp::Diagnostic& value, DiagCode code) const {
    auto details = [&]() -> Update::CodeDetails {
        // Option names are backed by slang's generated diagnostic table.
        const auto name = engine->getOptionName(code);
        if (name.empty())
            return {};
        return {name, URI::fromWeb("sv-lang.com/warning-ref.html#" + std::string(name)),
                isUnusedCode(code)};
    };
    auto apply = [&](const Update::CodeDetails& info) {
        if (info.optionName.empty())
            return;
        value.code = {std::string(info.optionName)};
        value.codeDescription = lsp::CodeDescription{.href = info.help};
        if (info.unused)
            value.tags = {lsp::DiagnosticTag::Unnecessary};
    };
    if (!m_update) {
        apply(details());
        return;
    }
    auto& codes = m_update->codeDetails;
    auto found = codes.find(code);
    if (found == codes.end())
        found = codes.try_emplace(code, details()).first;
    apply(found->second);
}

void ServerDiagClient::report(const slang::ReportedDiagnostic& diag) {
    reportDiagnostic(diag, *engine, m_sourceManager);
}

void ServerDiagClient::reportWithEngine(const slang::ReportedDiagnostic& diag,
                                        const DiagnosticEngine& reportingEngine) {
    reportDiagnostic(diag, reportingEngine, reportingEngine.getSourceManager());
}

void ServerDiagClient::reportDiagnostic(const slang::ReportedDiagnostic& diag,
                                        const DiagnosticEngine& reportingEngine,
                                        const SourceManager& reportingSources) {

    // Ignore this- happens all the time in explore mode, for example when looking at include files
    if (diag.originalDiagnostic.code == slang::diag::NoTopModules) {
        return;
    }

    // Notes are processed as relatedInformation from the parent diagnostic
    if (diag.severity == slang::DiagnosticSeverity::Note) {
        return;
    }

    if (diag.originalDiagnostic.code == slang::diag::CommandLineWarning) {
        m_client.showWarning(std::string(diag.formattedMessage));
        return;
    }

    if (diag.originalDiagnostic.code == slang::diag::CommandLineError) {
        m_client.showError(std::string(diag.formattedMessage));
        return;
    }

    // TODO: show include stack?
    // if (diag.shouldShowIncludeStack) {
    //     SmallVector<SourceLocation> includeStack;
    //     getIncludeStack(diag.location.buffer(), includeStack);

    //     // Show the stack in reverse.
    //     for (int i = int(includeStack.size()) - 1; i >= 0; i--) {
    //         SourceLocation loc = includeStack[size_t(i)];
    //         buffer->format("in file included from {}:{}:\n", getFileName(loc),
    //                        sourceManager->getLineNumber(loc));
    //     }
    // }

    // TODO: show hierarchy? Maybe also set the hierarchy when clicking on it?
    // Print out the hierarchy where the diagnostic occurred, if we know it.
    // auto& od = diag.originalDiagnostic;
    // auto& symbolPathCB = reportingEngine.getSymbolPathCB();
    // if (od.symbol && symbolPathCB && (od.coalesceCount)) {
    //     if (!od.coalesceCount || od.coalesceCount == 1u)
    //         buffer->append("  in instance: "sv);
    //     else
    //         buffer->format("  in {} instances, e.g. ", *od.coalesceCount);

    //     buffer->append(fmt::emphasis::bold, symbolPathCB(*od.symbol));
    //     buffer->append("\n"sv);
    // }

    // Slang diags have a location and range:
    //       /location
    // ~~~~~^~~~~~
    // range range (in ranges)
    // But LSP diags just have a range, so we need to combine them.

    auto sourceUri = [&](BufferID buffer) { return physicalSourceUri(buffer, reportingSources); };
    auto getLocation = [&](SourceLocation loc, std::span<const SourceRange> ranges,
                           const auto& describe) -> std::optional<lsp::Location> {
        bool hasLocation = loc.buffer() != SourceLocation::NoLocation.buffer();
        if (ranges.empty()) {
            if (hasLocation) {
                return toLocation(loc, reportingSources, sourceUri);
            }
            else {
                ERROR("Diagnostic has no ranges and no location: {}", describe());
            }
        }
        else {
            // collapse ranges into one, if they're all in the same buffer
            SourceRange totalRange = ranges[0];
            for (auto& range : ranges.subspan(1)) {
                if (range.start().buffer() != totalRange.start().buffer()) {
                    ERROR("Diagnostic has ranges in multiple buffers: {}", describe());
                }
                else {
                    totalRange.start() = std::min(totalRange.start(), range.start());
                    totalRange.end() = std::max(totalRange.end(), range.end());
                }
            }
            if (hasLocation) {
                if (loc.buffer() != totalRange.start().buffer()) {
                    ERROR("Diagnostic location and ranges are in different buffers: {}", describe());
                }
                else {
                    totalRange.start() = std::min(totalRange.start(), loc);
                    totalRange.end() = std::max(totalRange.end(), loc);
                }
            }
            return toLocation(totalRange, reportingSources, sourceUri);
        }
        return std::nullopt;
    };

    // Code similar to TextDiagnosticClient::report
    SmallVector<SourceRange> mappedRanges;
    if (!diag.ranges.empty())
        reportingEngine.mapSourceRanges(diag.location, diag.ranges, mappedRanges);

    auto mainLoc = getLocation(diag.location, mappedRanges, [&] { return diag.formattedMessage; });
    if (!mainLoc) {
        return;
    }

    std::vector<lsp::DiagnosticRelatedInformation> related;
    for (auto it = diag.expansionLocs.rbegin(); it != diag.expansionLocs.rend(); it++) {
        SourceLocation loc = *it;
        auto original = reportingSources.getFullyOriginalLoc(loc);
        // Command-line definitions live in generated source buffers. Their
        // internal names are not editor documents and can disappear on replay.
        // Borrow the source's immutable name; ordinary macro notes need no extra
        // filesystem path or string allocation just to check addressability.
        auto filename = reportingSources.getRawFileName(original.buffer());
#ifdef _WIN32
        auto separator = filename.find_last_of("/\\");
#else
        auto separator = filename.find_last_of('/');
#endif
        if (separator != std::string_view::npos)
            filename.remove_prefix(separator + 1);
        constexpr std::string_view generatedPrefix = "<unnamed_buffer";
        const bool generated =
            filename.starts_with(generatedPrefix) && filename.ends_with('>') &&
            filename.size() > generatedPrefix.size() + 1 &&
            std::ranges::all_of(filename.substr(generatedPrefix.size(),
                                                filename.size() - generatedPrefix.size() - 1),
                                [](char c) { return c >= '0' && c <= '9'; });
        if (filename.empty() || generated)
            continue;

        SmallVector<SourceRange> macroRanges;
        if (!diag.ranges.empty())
            reportingEngine.mapSourceRanges(loc, diag.ranges, macroRanges);
        auto relatedLoc = getLocation(original, macroRanges, [&]() -> std::string {
            const auto name = reportingSources.getMacroName(loc);
            return name.empty() ? "expanded from here"
                                : fmt::format("expanded from macro '{}'", name);
        });
        if (relatedLoc && relatedLoc->uri != URI{}) {
            related.emplace_back(lsp::DiagnosticRelatedInformation{
                .location = std::move(*relatedLoc), .message = std::string{diag.formattedMessage}});
        }
    }
    // end of text diag related code

    const auto physicalUri = mainLoc->uri;
    mainLoc->uri = resolveUri(mainLoc->uri);
    auto uri = mainLoc->uri;
    if (m_update)
        m_update->remember(uri);
    // An owner can append parse diagnostics to an included URI whose previous
    // semantic diagnostics are still retained. Such an incidental batch has no
    // single editor version; only a complete document update stamps a version.
    m_versions.erase(uri);
    m_dirtyUris.emplace(uri);

    // Add notes from the original diagnostic as relatedInformation
    for (const auto& note : diag.originalDiagnostic.notes) {
        if (note.location == SourceLocation::NoLocation) {
            if (note.code.showNoteWithNoLocation()) {
                related.emplace_back(lsp::DiagnosticRelatedInformation{
                    .location = {physicalUri, mainLoc->range},
                    .message = reportingEngine.formatMessage(note),
                });
            }
            else {
                WARN("Diagnostic note has no location: {}", reportingEngine.formatMessage(note));
            }
        }
        else {
            related.emplace_back(lsp::DiagnosticRelatedInformation{
                .location = toLocation(note.location, reportingSources, sourceUri),
                .message = reportingEngine.formatMessage(note),
            });
        }
    }

    lsp::Diagnostic value{
        .range = mainLoc->range,
        .severity = convertSeverity(diag.severity),
        .message = std::string{diag.formattedMessage},
        .relatedInformation = related.empty() ? std::nullopt : std::optional{std::move(related)},
    };

    addDiagnosticCode(value, diag.originalDiagnostic.code);
    // Capture the physical form before routing notes to current editor aliases.
    std::optional<lsp::Diagnostic> physical;
    if (m_physicalReportObserver)
        physical.emplace(value);
    std::optional<lsp::Diagnostic> detached;
    if (value.relatedInformation) {
        for (auto& information : *value.relatedInformation) {
            auto routed = resolveUri(information.location.uri);
            if (m_nativeRouteObserver && !detached && routed != information.location.uri)
                detached.emplace(value);
            information.location.uri = std::move(routed);
        }
    }
    auto& bucket = m_diagnostics[uri];
    const auto slot = m_nativeRouteObserver ? bucket.size() : 0;
    bucket.append(std::move(value));
    if (m_nativeRouteObserver)
        m_nativeRouteObserver(physicalUri, uri, slot, std::move(detached));
    if (physical)
        m_physicalReportObserver(physicalUri, std::move(*physical));
}

void ServerDiagClient::appendPhysicalRendered(const URI& physical, lsp::Diagnostic value) {
    const auto uri = resolveUri(physical);
    if (value.relatedInformation)
        for (auto& information : *value.relatedInformation)
            information.location.uri = resolveUri(information.location.uri);
    if (m_update)
        m_update->remember(uri);
    m_versions.erase(uri);
    m_dirtyUris.emplace(uri);
    m_diagnostics[uri].append(std::move(value));
}

bool ServerDiagClient::replaceRenderedIfChanged(URI uri, std::vector<lsp::Diagnostic> diagnostics) {
    uri = resolveUri(uri);
    auto current = m_diagnostics.find(uri);
    if (current != m_diagnostics.end() &&
        std::ranges::equal(current->second.values(), diagnostics, sameDiagnostic))
        return false;
    if (m_update)
        m_update->remember(uri, true);
    m_diagnostics.insert_or_assign(uri, std::move(diagnostics));
    m_dirtyUris.emplace(uri);
    return true;
}

bool ServerDiagClient::replaceRenderedViewsIfChanged(
    URI uri, std::span<const lsp::Diagnostic* const> diagnostics) {
    uri = resolveUri(uri);
    auto current = m_diagnostics.find(uri);
    if (current != m_diagnostics.end() &&
        std::ranges::equal(current->second.values(), diagnostics,
                           [](const auto& a, const auto* b) { return sameDiagnostic(a, *b); }))
        return false;
    std::vector<lsp::Diagnostic> owned;
    owned.reserve(diagnostics.size());
    for (const auto* diagnostic : diagnostics)
        owned.push_back(*diagnostic);
    if (m_update)
        m_update->remember(uri, true);
    m_diagnostics.insert_or_assign(uri, std::move(owned));
    m_dirtyUris.emplace(uri);
    return true;
}

void ServerDiagClient::clear(URI uri, bool publishNewEmpty) {
    uri = resolveUri(uri);
    auto it = m_diagnostics.find(uri);
    if (!publishNewEmpty && it == m_diagnostics.end() && !m_publications->nonempty.contains(uri))
        return;
    if (m_update)
        m_update->remember(uri, true);
    if (it != m_diagnostics.end())
        m_diagnostics.erase(it);
    m_dirtyUris.emplace(uri);
}

void ServerDiagClient::adoptDocumentUri(const URI& physical, const URI& opened) {
    if (physical == opened)
        return;
    if (m_update)
        m_update->remember(physical, true);
    m_diagnostics.erase(physical);
    m_versions.erase(physical);
    m_dirtyUris.erase(physical);
    // Keep this retirement key literal: resolving it would clear only the new
    // alias and leave the client's previously published physical error behind.
    if (m_publications->nonempty.contains(physical))
        m_dirtyUris.emplace(physical);
}

void ServerDiagClient::publish(const URI& uri, const std::vector<lsp::Diagnostic>& diagnostics) {
    if (m_suppressedPublications.contains(uri))
        return;
    auto version = getVersion(uri);
    if (m_deltaPublishing) {
        auto previous = m_publications->published.find(uri);
        if (previous != m_publications->published.end() && previous->second.version == version &&
            previous->second.diagnostics.size() == diagnostics.size()) {
            const auto& published = previous->second;
            std::vector<bool> matched(diagnostics.size(), false);
            const bool same = std::ranges::all_of(diagnostics, [&](const auto& diagnostic) {
                auto [begin, end] = published.index.equal_range(diagnosticHash(diagnostic));
                for (auto it = begin; it != end; ++it) {
                    if (!matched[it->second] &&
                        sameDiagnostic(published.diagnostics[it->second], diagnostic)) {
                        matched[it->second] = true;
                        return true;
                    }
                }
                return false;
            });
            if (same)
                return;
        }
    }
    lsp::PublishDiagnosticsParams params{
        .uri = uri, .version = version, .diagnostics = diagnostics};
    m_client.onDocPublishDiagnostics(params);
    if (m_deltaPublishing) {
        // The virtual callback consumed this owning snapshot synchronously.
        // Retain that exact sent payload instead of copying the current bucket
        // a second time for the delta ledger.
        Published published{version, std::move(params.diagnostics), {}};
        published.index.reserve(published.diagnostics.size());
        for (size_t i = 0; i < published.diagnostics.size(); ++i)
            published.index.emplace(diagnosticHash(published.diagnostics[i]), i);
        m_publications->published.insert_or_assign(uri, std::move(published));
    }
    if (diagnostics.empty())
        m_publications->nonempty.erase(uri);
    else
        m_publications->nonempty.emplace(uri);
}

void ServerDiagClient::clearAndPush() {
    if (m_deltaPublishing) {
        // A replacement may not have recomputed every closed source yet. Final
        // retirement must still clear all nonempty results known by the editor.
        const std::vector<URI> published(m_publications->nonempty.begin(),
                                         m_publications->nonempty.end());
        for (const auto& uri : published)
            publish(uri, {});
    }
    for (const auto& [uri, diags] : m_diagnostics) {
        publish(uri, {});
    }
    for (auto& uri : m_dirtyUris) {
        publish(uri, {});
    }
    if (m_update)
        for (const auto& [uri, _] : m_diagnostics)
            m_update->remember(uri, true);
    m_diagnostics.clear();
    m_dirtyUris.clear();
}

void ServerDiagClient::clear() {
    // Add all URIs to dirty set to notify client on next publish
    for (const auto& [uri, _] : m_diagnostics) {
        if (m_update)
            m_update->remember(uri, true);
        m_dirtyUris.emplace(uri);
    }
    m_diagnostics.clear();
}

void ServerDiagClient::pushClearedDiags() {
    // Clients can map a retired physical URI and its opened alias to one buffer.
    // Retire old keys before publishing current diagnostics for that buffer.
    std::vector<URI> cleared;
    for (const auto& uri : m_dirtyUris) {
        if (!m_diagnostics.contains(uri))
            cleared.push_back(uri);
    }
    for (const auto& uri : cleared) {
        publish(uri, {});
        m_dirtyUris.erase(uri);
    }
}

void ServerDiagClient::pushDiags(const URI& priorityUri) {
    pushClearedDiags();
    auto it = m_diagnostics.find(priorityUri);
    if (it != m_diagnostics.end()) {
        publish(priorityUri, it->second.values());
    }
    else if (m_dirtyUris.contains(priorityUri)) {
        publish(priorityUri, {});
    }
    m_dirtyUris.erase(priorityUri);
    pushDiags();
}

void ServerDiagClient::pushDiags() {
    pushClearedDiags();
    for (auto& uri : m_dirtyUris) {
        auto it = m_diagnostics.find(uri);
        if (it != m_diagnostics.end()) {
            publish(uri, it->second.values());
        }
        else {
            publish(uri, {});
        }
    }
    m_dirtyUris.clear();
}

} // namespace server
