// SPDX-License-Identifier: MIT
#include "diagnostics/DiagnosticProcess.h"
#include "ast/ServerCompilationAnalysis.h"
#include "diagnostics/DiagnosticSnapshotCodec.h"
#include "diagnostics/DiagnosticWorker.h"
#include "utils/ServerHarness.h"
#include <algorithm>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <fstream>
#include <rfl/json.hpp>
#include <thread>

#include "slang/driver/Driver.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/util/ScopeGuard.h"
#ifndef _WIN32
#    include <signal.h>
#    include <unistd.h>
#endif

namespace {
std::vector<std::string> diagnosticObjects(const std::vector<lsp::Diagnostic>& diagnostics) {
    std::vector<std::string> result;
    for (const auto& diagnostic : diagnostics)
        result.push_back(rfl::json::write<rfl::UnderlyingEnums>(diagnostic));
    std::sort(result.begin(), result.end());
    return result;
}
void changeWithoutDiagnostics(ServerHarness& server, const URI& uri, int version,
                              const std::string& text) {
    server.SlangServer::onDocDidChange(
        {.textDocument = {.version = version, .uri = uri},
         .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text}}});
}
} // namespace

TEST_CASE("Maintenance retry follows discarded work cost and stays bounded",
          "[cooperative-retirement][maintenance-retry]") {
    using namespace std::chrono;
    server::MaintenanceRetry retry;
    const auto now = server::MaintenanceRetry::Clock::time_point(seconds(10));
    CHECK(retry.remaining(now) == milliseconds(0));
    retry.defer(milliseconds(20), now);
    CHECK(retry.remaining(now) == milliseconds(40));
    CHECK(retry.remaining(now + microseconds(39500)) == milliseconds(1));
    CHECK(retry.remaining(now + milliseconds(40)) == milliseconds(0));
    retry.noteActivity(now + milliseconds(35));
    CHECK(retry.remaining(now + milliseconds(40)) == milliseconds(35));
    retry.noteActivity(now + milliseconds(50));
    CHECK(retry.remaining(now + milliseconds(50)) == milliseconds(40));
    retry.defer(milliseconds(20), now);
    CHECK(retry.remaining(now) == milliseconds(80));
    for (int i = 0; i < 32; ++i) {
        retry.defer(milliseconds(20), now);
        CHECK(retry.remaining(now) <= milliseconds(1000));
    }
    CHECK(retry.remaining(now) == milliseconds(1000));
    retry.reset();
    retry.noteActivity(now);
    CHECK(retry.remaining(now) == milliseconds(0));
    retry.defer(nanoseconds(1), now);
    CHECK(retry.remaining(now) == milliseconds(2));
    retry.reset();
    retry.defer(hours(1), now);
    CHECK(retry.remaining(now) == milliseconds(1000));
    retry.reset();
    CHECK(retry.remaining(now) == milliseconds(0));
}

TEST_CASE("UVM diagnostic-only parses do not capture edit checkpoints", "[uvm-followup]") {
    namespace fs = std::filesystem;
    auto root = fs::temp_directory_path() /
                ("slang-uvm-diagnostic-purpose-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / ".slang");
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    std::ofstream(root / ".slang/server.json")
        << R"({"compilationFilelist":"files.f","flags":"--single-unit --threads 1 -DWORKER_CLI=3 -DWORKER_OTHER=7","experimentalUvmPrefixCache":true})";
    std::ofstream(root / "files.f") << "uvm_pkg.sv\nowner.sv\n";
    std::ofstream(root / "uvm_pkg.sv") << "`define UVM_FIXED 1\npackage uvm_pkg; localparam int "
                                          "VALUE=`WORKER_CLI; class base; endclass endpackage\n";
    std::ofstream(root / "owner.sv") << "package app;\n`include \"item.svh\"\nendpackage\n";
    const std::string original = "class item extends uvm_pkg::base; int value; endclass\n";
    std::ofstream(root / "item.svh") << original;
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "uvm"}}}});
    auto uri = URI::fromFile(root / "item.svh");
    server.m_driver->openDocument(uri, original, 1, true);
    size_t admissionScans = 0;
    lsp::RequestContext capture("background/diagnostics", std::nullopt);
    capture.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before indexing inherited diagnostic trees")
            ++admissionScans;
    });
    auto snapshot = server.m_driver->captureDiagnosticSnapshot(capture);
    REQUIRE(snapshot);
    CHECK(admissionScans == 1);
    REQUIRE(std::any_of(snapshot->input->treeOptions.begin(), snapshot->input->treeOptions.end(),
                        [](const auto& o) {
                            return o.preprocessor && o.preprocessor->captureUvmPrefix;
                        }));
    server::DiagnosticJobStatistics statistics;
    auto output = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input), {}, &statistics);
    CHECK(statistics.parsedTrees == snapshot->metadata.trees.size());
    CHECK(statistics.prefixCaptureParses == 0);
    auto nativeInput = *snapshot->input;
    for (auto& options : nativeInput.treeOptions)
        if (options.preprocessor)
            options.preprocessor->captureUvmPrefix = false;
    auto native = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(snapshot->metadata, nativeInput));
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(output) ==
          rfl::json::write<rfl::UnderlyingEnums>(native));

    server::DiagnosticJobSession session;
    server::DiagnosticJobStatistics first, second;
    auto encoded = server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input);
    auto seeded = session.execute(encoded, {}, &first);
    CHECK(first.prefixCaptureParses == 1);
    auto resumed = session.execute(encoded, {}, &second);
    CHECK(second.reusedPrefixes == 1);
    CHECK(second.parsedTrees == 0);
    CHECK(second.generatedPreludeProofs == 1);
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(seeded) ==
          rfl::json::write<rfl::UnderlyingEnums>(native));
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(resumed) ==
          rfl::json::write<rfl::UnderlyingEnums>(native));

#if defined(__linux__) || defined(__APPLE__)
    {
        std::optional<std::string> previous;
        if (auto* value = std::getenv("SLANG_UVM_WORKER_PREFIX_DISABLE"))
            previous = value;
        setenv("SLANG_UVM_WORKER_PREFIX_DISABLE", "1", 1);
        auto restore = slang::ScopeGuard([&] {
            if (previous)
                setenv("SLANG_UVM_WORKER_PREFIX_DISABLE", previous->c_str(), 1);
            else
                unsetenv("SLANG_UVM_WORKER_PREFIX_DISABLE");
        });
        server::DiagnosticJobSession transportOnly;
        server::DiagnosticJobStatistics stats;
        auto a = transportOnly.execute(encoded, {}, &stats);
        auto b = transportOnly.execute(encoded, {}, &stats);
        CHECK(stats.parsedTrees == 2);
        CHECK(stats.prefixCaptureParses == 0);
        CHECK(stats.reusedPrefixes == 0);
        CHECK(rfl::json::write<rfl::UnderlyingEnums>(a) ==
              rfl::json::write<rfl::UnderlyingEnums>(native));
        CHECK(rfl::json::write<rfl::UnderlyingEnums>(b) ==
              rfl::json::write<rfl::UnderlyingEnums>(native));
    }
#endif

    auto alterHeader = [&](auto& input, std::string text) {
        text.push_back('\0');
        for (auto& file : input.sources.files)
            if (fs::path(file.fullPath).filename() == "item.svh")
                file.bytes = text;
    };
    auto editedInput = *snapshot->input;
    alterHeader(editedInput,
                "class item extends uvm_pkg::base; missing_session_type value; endclass\n");
    auto editedJob = server::encodeDiagnosticJob(snapshot->metadata, editedInput);
    server::DiagnosticJobStatistics editedStats;
    auto edited = session.execute(editedJob, {}, &editedStats);
    CHECK(editedStats.reusedPrefixes == 1);
    CHECK(editedStats.generatedPreludeProofs == 0);
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(edited) ==
          rfl::json::write<rfl::UnderlyingEnums>(server::executeDiagnosticJob(editedJob)));
    CHECK(std::any_of(edited.documents.begin(), edited.documents.end(),
                      [](const auto& document) { return !document.diagnostics.empty(); }));

    {
        auto wrongOrder = snapshot->metadata;
        auto& predefines = wrongOrder.trees.at(0).predefines;
        REQUIRE(predefines.size() == 2);
        std::swap(predefines[0], predefines[1]);
        server::DiagnosticJobSession guardedOrder;
        guardedOrder.execute(encoded);
        guardedOrder.execute(encoded);
        const auto reversedJob = server::encodeDiagnosticJob(wrongOrder, *snapshot->input);
        CHECK_THROWS_WITH(guardedOrder.execute(reversedJob),
                          "source snapshot incomplete: generated source bytes differ from captured parse");
    }

    auto libraryInput = *snapshot->input;
    for (auto& file : libraryInput.sources.files)
        if (fs::path(file.fullPath).filename() == "uvm_pkg.sv") {
            file.bytes = "`define UVM_FIXED 1\npackage uvm_pkg; endpackage\n";
            file.bytes.push_back('\0');
        }
    auto changedLibrary = server::encodeDiagnosticJob(snapshot->metadata, libraryInput);
    server::DiagnosticJobStatistics libraryStats;
    auto invalidated = session.execute(changedLibrary, {}, &libraryStats);
    CHECK(libraryStats.reusedPrefixes == 0);
    CHECK(libraryStats.parsedTrees == 1);
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(invalidated) ==
          rfl::json::write<rfl::UnderlyingEnums>(server::executeDiagnosticJob(changedLibrary)));

    // An untrusted cache hint must not bypass the worker's own macro-state proof.
    server::DiagnosticJobSession guarded;
    guarded.execute(encoded);
    auto overriddenInput = *snapshot->input;
    alterHeader(overriddenInput, "`undef UVM_FIXED\n`define UVM_FIXED 2\n" + original);
    auto overriddenJob = server::encodeDiagnosticJob(snapshot->metadata, overriddenInput);
    server::DiagnosticJobStatistics overrideStats;
    auto overridden = guarded.execute(overriddenJob, {}, &overrideStats);
    CHECK(overrideStats.reusedPrefixes == 0);
    CHECK(overrideStats.prefixCaptureParses == 0);
    CHECK(overrideStats.parsedTrees == 0);
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(overridden) ==
          rfl::json::write<rfl::UnderlyingEnums>(server::executeDiagnosticJob(overriddenJob)));
    server::DiagnosticJobStatistics declinedStats;
    guarded.execute(encoded, {}, &declinedStats);
    CHECK(declinedStats.prefixCaptureParses == 0);
    CHECK(declinedStats.reusedPrefixes == 0);

    // A source macro override makes this owner permanently native until context replacement.
    changeWithoutDiagnostics(server, uri, 2, "`undef UVM_FIXED\n`define UVM_FIXED 2\n" + original);
    auto declined = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(declined);
    CHECK(std::none_of(declined->input->treeOptions.begin(), declined->input->treeOptions.end(),
                       [](const auto& o) {
                           return o.preprocessor && o.preprocessor->captureUvmPrefix;
                       }));
}

#if defined(__linux__) || defined(__APPLE__)
TEST_CASE("UVM retirement seeds the incoming unsaved version without a second parse",
          "[uvm-followup]") {
    namespace fs = std::filesystem;
    auto root = fs::temp_directory_path() /
                ("slang-uvm-retire-latest-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / ".slang");
    std::optional<std::string> previous;
    if (auto* value = std::getenv("SLANG_UVM_GENERATION_EDIT_LIMIT"))
        previous = value;
    setenv("SLANG_UVM_GENERATION_EDIT_LIMIT", "1", 1);
    auto cleanup = slang::ScopeGuard([&] {
        if (previous)
            setenv("SLANG_UVM_GENERATION_EDIT_LIMIT", previous->c_str(), 1);
        else
            unsetenv("SLANG_UVM_GENERATION_EDIT_LIMIT");
        fs::remove_all(root);
    });
    std::ofstream(root / ".slang/server.json")
        << R"({"compilationFilelist":"files.f","flags":"--single-unit --threads 1","experimentalUvmPrefixCache":true})";
    std::ofstream(root / "files.f") << "uvm_pkg.sv\nowner.sv\n";
    std::ofstream(root / "uvm_pkg.sv") << "package uvm_pkg; class base; endclass endpackage\n";
    std::ofstream(root / "owner.sv") << "package app;\n`include \"item.svh\"\nendpackage\n";
    const std::string original = "class item extends uvm_pkg::base; int first; endclass\n";
    const std::string latest = "class item extends uvm_pkg::base; int newest; endclass\n";
    std::ofstream(root / "item.svh") << original;
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "uvm"}}}});
    auto uri = URI::fromFile(root / "item.svh");
    server.m_driver->openDocument(uri, original, 1, true);
    auto epoch = server.m_driver->completions.getCompletionEpoch();
    changeWithoutDiagnostics(server, uri, 2, original + "\n");
    changeWithoutDiagnostics(server, uri, 3, latest);
    CHECK(server.m_driver->completions.getCompletionEpoch() != epoch);
    auto doc = server.m_driver->getDocument(uri);
    REQUIRE(doc);
    CHECK(doc->getVersion() == 3);
    CHECK(doc->textMatches(latest));
    bool cachedLatest = false;
    for (const auto& [_, owner] : server.m_driver->docs)
        if (auto tree = owner->getCachedSyntaxTree())
            for (auto id : tree->getSourceBufferIds())
                if (server.m_driver->sm.isLatestData(id) &&
                    server.m_driver->sm.getFullPath(id).filename() == "item.svh")
                    cachedLatest |= server.m_driver->sm.getSourceText(id) == latest + '\0';
    CHECK(cachedLatest);
    auto snapshot = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(snapshot);
    auto output = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input));
    server.m_driver->commitDiagnosticSnapshot(*snapshot, std::move(output), {});
    CHECK(server.client.getDiagnostics(uri).empty());
    CHECK(server.client.diagnosticVersions.at(uri) == 3);
}
#endif

// Exercise real signed-image spawning and framed multi-job lifetime, independently
// of the direct worker-cache tests above.
#if defined(__linux__) || defined(__APPLE__)
TEST_CASE("Diagnostic sessions reuse only their owner epoch and retire idle helpers",
          "[uvm-followup][diagnostic-session]") {
    namespace fs = std::filesystem;
    auto gate = fs::temp_directory_path() / ("slang-session-lifetime-" + std::to_string(getpid()));
    auto ready = gate.string() + ".ready", release = gate.string() + ".release";
    fs::remove(ready);
    std::ofstream(release) << "released";
    std::optional<std::string> oldGate;
    if (auto* value = std::getenv("SLANG_DIAGNOSTIC_TEST_GATE"))
        oldGate = value;
    setenv("SLANG_DIAGNOSTIC_TEST_GATE", gate.c_str(), 1);
    auto cleanup = slang::ScopeGuard([&] {
        if (oldGate)
            setenv("SLANG_DIAGNOSTIC_TEST_GATE", oldGate->c_str(), 1);
        else
            unsetenv("SLANG_DIAGNOSTIC_TEST_GATE");
        fs::remove(ready);
        fs::remove(release);
    });
    ServerHarness server;
    auto doc = server.openFile("session_lifetime.sv", "package p; int first; endpackage\n");
    changeWithoutDiagnostics(server, doc.m_uri, 2,
                             "// " + std::string(96 * 1024, 'x') +
                                 "\npackage p; int latest; endpackage\n");
    auto snapshot = server.m_driver->captureDiagnosticSnapshot({}, nullptr, true);
    REQUIRE(snapshot);
    const auto input = server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input);
    auto frame = server::prepareDiagnosticJob(snapshot->metadata, snapshot->input);
    REQUIRE(frame.sources.size() == snapshot->input->pinnedSourceBytes.size());
    CHECK(frame.size() == input.size());
    CHECK(frame.prefix.size() < 96 * 1024);
    for (size_t i = 0; i < frame.sources.size(); ++i)
        CHECK(frame.sources[i].bytes.data() == snapshot->input->pinnedSourceBytes[i].data.get());
    frame = {};
    isolated_diagnostics::Limits limits;
    limits.timeout = std::chrono::seconds(5);
    isolated_diagnostics::DiagnosticProcess helper(
        isolated_diagnostics::currentDiagnosticExecutable(), limits, [] {});
    uint64_t sequence = 0;
    auto submit = [&](uint64_t key, std::optional<std::string> bytes = {},
                      bool expectSuccess = true) {
        isolated_diagnostics::Job job;
        job.jobId = ++sequence;
        job.sessionKey = key;
        if (bytes)
            job.input = std::move(*bytes);
        else
            job.encode = [&] {
                return server::prepareDiagnosticJob(snapshot->metadata, snapshot->input);
            };
        fs::remove(ready);
        REQUIRE(helper.submit(std::move(job)));
        std::optional<isolated_diagnostics::Result> result;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (!(result = helper.takeResult()) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        REQUIRE(result);
        CHECK(result->jobId == sequence);
        if (!expectSuccess) {
            CHECK_FALSE(result->error.empty());
            CHECK(result->output.empty());
            CHECK_FALSE(fs::exists(ready));
            return -1;
        }
        REQUIRE(result->error.empty());
        CHECK(rfl::json::read<server::DiagnosticJobOutput, rfl::UnderlyingEnums>(result->output));
        int pid = 0;
        std::ifstream(ready) >> pid;
        REQUIRE(pid > 0);
        return pid;
    };
    int first = submit(11);
    CHECK(submit(11, input) == first);
    helper.cancel();
    int second = submit(11); // Immediate submit must not hide the preceding cancel.
    CHECK(second != first);
    CHECK(kill(first, 0) == -1);
    int third = submit(12);
    CHECK(third != second);
    CHECK(kill(second, 0) == -1);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (kill(third, 0) == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(kill(third, 0) == -1); // Idle cache does not retain a worker indefinitely.
    int fourth = submit(12);
    CHECK(submit(12, input.substr(0, input.size() - 1), false) == -1);
    CHECK(kill(fourth, 0) == -1);
    CHECK(submit(12, input + 'x', false) == -1);
    int recovered = submit(12);
    helper.requestStop();
    helper.join();
    CHECK(kill(recovered, 0) == -1);
}
#endif

TEST_CASE("SDK driver option identities survive server snapshot capture") {
    slang::driver::Driver driver;
    driver.addStandardArgs();
    REQUIRE(driver.parseCommandLine("slang --single-unit --threads 1"));
    REQUIRE(driver.processOptions(false));
    driver.options.captureUvmPrefix = true;
    driver.options.uvmPrefixRoot = "/explicit/library/custom-entry.sv";
    auto options = driver.createOptionBag();
    options.set(driver.getAnalysisOptions());
    REQUIRE(options.size() == 6);
    auto captured = server::diagnostic_snapshot::captureOptions(options);
    REQUIRE(captured.source);
    CHECK(captured.source->singleUnit);
    CHECK(captured.source->numThreads == 1);
    CHECK(captured.lexer);
    CHECK(captured.parser);
    REQUIRE(captured.preprocessor);
    CHECK(captured.preprocessor->captureUvmPrefix);
    CHECK(captured.preprocessor->uvmPrefixRoot == driver.options.uvmPrefixRoot);
    CHECK(captured.compilation);
    CHECK(captured.analysis);
    server::diagnostic_snapshot::ReconstructedOptions restored(captured);
    CHECK(rfl::json::write(server::diagnostic_snapshot::captureOptions(restored.bag())) ==
          rfl::json::write(captured));
    for (bool enabled : {false, true}) {
        options.set(server::ParallelDiagnosticOptions{enabled, 8});
        auto scheduled = server::diagnostic_snapshot::captureOptions(options);
        CHECK(rfl::json::write(scheduled) == rfl::json::write(captured));
        server::diagnostic_snapshot::ReconstructedOptions child(scheduled);
        CHECK_FALSE(child.bag().get<server::ParallelDiagnosticOptions>());
    }
    struct UnsupportedOption {
        int value;
    };
    options.set(UnsupportedOption{1});
    CHECK_THROWS_AS(server::diagnostic_snapshot::captureOptions(options),
                    server::diagnostic_snapshot::CodecError);
}

TEST_CASE("Private diagnostic snapshots preserve complete errors and empty repairs") {
    ServerHarness server;
    auto header = server.openFile("private_item.svh", "class item; int value; endclass\n");
    auto owner = server.openFile("private_owner.sv",
                                 "package p;\n`include \"private_item.svh\"\nendpackage\n");
    std::string text = "class item; missing_private_t value; endclass\n";
    SECTION("semantic error") {
    }
    SECTION("included parse error occurs once") {
        text = "class item; int value endclass\n";
    }
    changeWithoutDiagnostics(server, header.m_uri, 1, text);
    changeWithoutDiagnostics(server, owner.m_uri, 1,
                             "package p;\n`include \"private_item.svh\"\nendpackage\n// unsaved\n");
    server::ServerDriver::SequentialDiagnosticInputs sequential;
    auto snapshot = server.m_driver->captureDiagnosticSnapshot({}, &sequential);
    REQUIRE(snapshot);
    REQUIRE(sequential.graph);
    CHECK(sequential.document == owner.doc.get());
    REQUIRE(snapshot->metadata.targets.size() == 2);
    CHECK(snapshot->metadata.targets[0].uri == header.m_uri);
    CHECK(snapshot->metadata.targets[1].uri == owner.m_uri);
    REQUIRE(snapshot->metadata.targets[0].tree == snapshot->metadata.targets[1].tree);
    for (const auto& target : snapshot->metadata.targets) {
        const auto& tree = snapshot->metadata.trees.at(target.tree);
        const auto source = tree.sources.at(target.bufferOrdinal);
        REQUIRE(source > 0);
        CHECK(snapshot->input->sources.files.at(source - 1).fullPath == target.uri.getPath());
    }
    auto output = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input));
    auto wrongGraph = snapshot->metadata;
    auto& occurrences = wrongGraph.trees.at(wrongGraph.targets.front().tree).sources;
    REQUIRE(occurrences.size() >= 2);
    auto other = std::ranges::find_if(occurrences, [&](auto file) {
        return file != occurrences.front();
    });
    REQUIRE(other != occurrences.end());
    std::iter_swap(occurrences.begin(), other);
    CHECK_THROWS_WITH(server::executeDiagnosticJob(
                          server::encodeDiagnosticJob(wrongGraph, *snapshot->input)),
                      "diagnostic snapshot source identity changed");
    server.m_driver->runPendingDiagnostics();
    for (const auto& target : snapshot->metadata.targets) {
        auto found = std::find_if(output.documents.begin(), output.documents.end(),
                                  [&](const auto& item) { return item.uri == target.uri; });
        REQUIRE(found != output.documents.end());
        CHECK(found->version == target.version);
        CHECK(diagnosticObjects(found->diagnostics) ==
              diagnosticObjects(server.client.getDiagnostics(target.uri)));
    }
    changeWithoutDiagnostics(server, header.m_uri, 2, "class item; int repaired; endclass\n");
    auto repair = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(repair);
    auto clean = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(repair->metadata, *repair->input));
    REQUIRE(clean.documents.size() >= repair->metadata.targets.size());
    server.m_driver->commitDiagnosticSnapshot(*repair, std::move(clean), {});
    CHECK(server.client.getDiagnostics(header.m_uri).empty());
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
}

TEST_CASE("Private diagnostic snapshot owns bytes and rejects stale publication") {
    ServerHarness server;
    auto header = server.openFile("private_bytes.svh", "class item; int value; endclass\n");
    auto owner = server.openFile("private_bytes_owner.sv",
                                 "package p;\n`include \"private_bytes.svh\"\nendpackage\n");
    changeWithoutDiagnostics(server, header.m_uri, 1,
                             "class item; old_missing_type value; endclass\n");
    auto snapshot = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(snapshot);
    const auto encoded = server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input);
    auto pinned = server.m_driver->captureDiagnosticSnapshot({}, nullptr, true);
    REQUIRE(pinned);
    REQUIRE_FALSE(pinned->input->pinnedSourceBytes.empty());
    CHECK(pinned->input->pinnedSourceBytes.size() == pinned->input->sources.files.size());
    CHECK(std::ranges::all_of(pinned->input->sources.files,
                             [](const auto& file) { return file.bytes.empty(); }));
    changeWithoutDiagnostics(server, header.m_uri, 2, "class item; int newest_value; endclass\n");
    const auto encodedPinned = server::encodeDiagnosticJob(pinned->metadata, *pinned->input);
    CHECK(encodedPinned == encoded);
    CHECK_FALSE(server.m_driver->isDiagnosticSnapshotCurrent(*pinned));
    auto old = server::executeDiagnosticJob(encodedPinned);
    bool sawOldError = false;
    for (const auto& document : old.documents)
        for (const auto& diagnostic : document.diagnostics)
            sawOldError |= diagnostic.message.find("old_missing_type") != std::string::npos;
    CHECK(sawOldError);
    CHECK_FALSE(server.m_driver->isDiagnosticSnapshotCurrent(*snapshot));
    CHECK_THROWS(server.m_driver->commitDiagnosticSnapshot(*snapshot, std::move(old), {}));
    CHECK(server.m_driver->hasPendingDiagnostics());
    auto latest = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(latest);
    auto current = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(latest->metadata, *latest->input));
    server.m_driver->commitDiagnosticSnapshot(*latest, std::move(current), {});
    CHECK(server.client.getDiagnostics(header.m_uri).empty());
}

#if defined(__linux__) || defined(__APPLE__)
TEST_CASE("Asynchronous diagnostic failure reuses only the current target graph",
          "[background][lifecycle]") {
    struct Harness : ServerHarness {
        using SlangServer::m_activeDiagnosticSnapshot;
        using SlangServer::runBackgroundWork;
        bool resultReady() const { return m_diagnosticWake->ready.load(); }
    };
    const bool superseded = GENERATE(false, true);
    Harness server;
    server.client.capabilities.inactiveRegionsSupported = false;
    auto document = server.openFile("worker_refusal_item.sv", "class item; int value; endclass\n");
    // A child of a regular source file cannot name a worker executable.
    server.enableIsolatedDiagnostics(std::string(document.m_uri.getPath()) + "/diagnostic-worker");
    const std::string original = "class item; obsolete_worker_type value; endclass\n";
    const std::string latest = "class item; latest_worker_type value; endclass\n";
    changeWithoutDiagnostics(server, document.m_uri, 2, original);

    size_t resolutions = 0;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before owner resolution")
            ++resolutions;
    });
    const auto waitForResult = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (!server.resultReady() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        REQUIRE(server.resultReady());
    };
    server.runBackgroundWork(ctx);
    REQUIRE(server.m_activeDiagnosticSnapshot);
    CHECK_FALSE(server.m_activeDiagnosticSnapshot->input);
    REQUIRE(resolutions == 1);
    waitForResult();
    const auto publications = server.client.diagnosticPublications.size();
    if (superseded) {
        changeWithoutDiagnostics(server, document.m_uri, 3, latest);
        server.runBackgroundWork(ctx);
        REQUIRE(server.m_activeDiagnosticSnapshot);
        CHECK_FALSE(server.m_activeDiagnosticSnapshot->input);
        CHECK(server.client.diagnosticPublications.size() == publications);
        waitForResult();
    }
    server.runBackgroundWork(ctx);
    CHECK_FALSE(server.m_activeDiagnosticSnapshot);
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    CHECK(resolutions == (superseded ? 2 : 1));
    CHECK(server.client.diagnosticPublications.size() == publications + 1);
    CHECK(server.client.diagnosticVersions.at(document.m_uri) == (superseded ? 3 : 2));
    CHECK(document.doc->textMatches(superseded ? latest : original));
    const auto diagnostics = document.getDiagnostics();
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics.front().message.find(
              superseded ? "latest_worker_type" : "obsolete_worker_type") != std::string::npos);
}

TEST_CASE("Blocked private diagnostic child does not block newest foreground queries") {
    class IsolatedHarness : public ServerHarness {
    public:
        using SlangServer::hasBackgroundWork;
        using SlangServer::onForegroundComplete;
        using SlangServer::onProtocolStopped;
        using SlangServer::runBackgroundWork;
    };
    auto gate = std::filesystem::temp_directory_path() /
                ("slang-private-gate-" + std::to_string(getpid()));
    const auto ready = gate.string() + ".ready";
    const auto release = gate.string() + ".release";
    std::filesystem::remove(ready);
    std::filesystem::remove(release);
    setenv("SLANG_DIAGNOSTIC_TEST_GATE", gate.c_str(), 1);
    auto cleanup = slang::ScopeGuard([&] {
        unsetenv("SLANG_DIAGNOSTIC_TEST_GATE");
        std::filesystem::remove(ready);
        std::filesystem::remove(release);
    });
    IsolatedHarness server;
    server.enableIsolatedDiagnostics(isolated_diagnostics::currentDiagnosticExecutable());
    auto header = server.openFile("held_item.svh", "class item; int value; endclass\n");
    auto owner = server.openFile("held_owner.sv",
                                 "package p;\n`include \"held_item.svh\"\nendpackage\n");
    changeWithoutDiagnostics(server, header.m_uri, 1,
                             "class item; obsolete_type value; endclass\n");
    server.runBackgroundWork({});
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!std::filesystem::exists(ready) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(std::filesystem::exists(ready));
    int childPid = 0;
    std::ifstream(ready) >> childPid;
    REQUIRE(childPid > 0);
    REQUIRE_FALSE(std::filesystem::exists(release));
    CHECK_FALSE(header.doc->hasAnalysis());
    const std::string current = "class item; int newest_value; function int get(); return "
                                "newest_value; endfunction endclass\n";
    changeWithoutDiagnostics(server, header.m_uri, 2, current);
    // Queries execute while the original child is still held. No timing threshold
    // or diagnostic-drain helper is involved in this freshness assertion.
    const lsp::Position use{0, lsp::uint(current.rfind("newest_value"))};
    auto hover = server.getDocHover({.textDocument = {.uri = header.m_uri}, .position = use});
    REQUIRE(hover);
    CHECK(rfl::json::write(*hover).find("newest_value") != std::string::npos);
    auto completion = server.getDocCompletion(
        {.textDocument = {.uri = header.m_uri}, .position = use});
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(completion).find("newest_value") !=
          std::string::npos);
    auto definition = server.getDocDefinition(
        {.textDocument = {.uri = header.m_uri}, .position = use});
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(definition).find("character") !=
          std::string::npos);
    CHECK_FALSE(std::filesystem::exists(release));
    CHECK(kill(childPid, 0) == 0);
    server.onForegroundComplete(); // Cancels only the obsolete owned child.
    std::ofstream(release) << "release";
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (server.m_driver->hasPendingDiagnostics() &&
           std::chrono::steady_clock::now() < deadline) {
        if (server.hasBackgroundWork())
            server.runBackgroundWork({});
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE_FALSE(server.m_driver->hasPendingDiagnostics());
    CHECK(server.client.getDiagnostics(header.m_uri).empty());
    CHECK(server.client.diagnosticVersions.at(header.m_uri) == 2);
    server.onProtocolStopped();
    CHECK(kill(childPid, 0) == -1);
}
#endif

TEST_CASE("Snapshot discovery parses newly edited owner before earlier-sorted header") {
    const bool sequential = GENERATE(false, true);
    ServerHarness server;
    auto header = server.openFile("a_adopted.svh", "class item; owner_type value; endclass\n");
    auto owner = server.openFile("z_adopting.sv",
                                 "package adoption; typedef int owner_type; endpackage\n");
    changeWithoutDiagnostics(
        server, owner.m_uri, 1,
        "package adoption; typedef int owner_type;\n`include \"a_adopted.svh\"\nendpackage\n");
    if (sequential) {
        server.client.diagnosticPublications.clear();
        server.m_driver->runPendingDiagnostics();
        CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
        CHECK(server.client.diagnosticPublications == std::vector<URI>{owner.m_uri, header.m_uri});
        CHECK(server.client.getDiagnostics(header.m_uri).empty());
        return;
    }
    auto snapshot = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(snapshot);
    auto output = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input));
    for (const auto& document : output.documents) {
        if (document.uri == header.m_uri)
            CHECK(document.diagnostics.empty());
    }
    server.m_driver->commitDiagnosticSnapshot(*snapshot, std::move(output), {});
    CHECK(server.client.getDiagnostics(header.m_uri).empty());
}

TEST_CASE("Snapshot close reopen and incomplete output cannot overwrite diagnostics") {
    ServerHarness server;
    auto doc = server.openFile("private_close.sv", "package p; int value; endpackage\n");
    changeWithoutDiagnostics(server, doc.m_uri, 1, "package p; missing_type value; endpackage\n");
    auto snapshot = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(snapshot);
    CHECK_THROWS(server.m_driver->commitDiagnosticSnapshot(*snapshot, {}, {}));
    auto output = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input));
    REQUIRE(output.documents.size() == 1);
    output.documents.push_back({doc.m_uri, 0, {}});
    const auto publications = server.client.diagnosticPublications.size();
    CHECK_THROWS_WITH(server.m_driver->commitDiagnosticSnapshot(*snapshot, std::move(output), {}),
                      "duplicate rendered diagnostic document");
    CHECK(server.client.diagnosticPublications.size() == publications);
    CHECK(server.m_driver->hasPendingDiagnostics());
    server.m_driver->closeDocument(doc.m_uri);
    CHECK_FALSE(server.m_driver->isDiagnosticSnapshotCurrent(*snapshot));
    server.m_driver->openDocument(doc.m_uri, "package p; int newest; endpackage\n", 1);
    CHECK_FALSE(server.m_driver->isDiagnosticSnapshotCurrent(*snapshot));
}

TEST_CASE("Completed diagnostic replies share one freshness check before routing",
          "[background][lifecycle]") {
    using Outcome = server::ServerDriver::DiagnosticSnapshotOutcome;
    ServerHarness server;
    auto document = server.openFile("worker_result_item.sv", "class item; int value; endclass\n");
    changeWithoutDiagnostics(server, document.m_uri, 2,
                             "class item; missing_result_type value; endclass\n");
    auto& driver = *server.m_driver;
    size_t copiedOptions = 0;
    lsp::RequestContext capture("background/diagnostics", std::nullopt);
    capture.setCheckpointObserverForTesting([&](std::string_view phase) {
        copiedOptions += phase == "before copying isolated diagnostic options";
    });
    auto snapshot = driver.captureDiagnosticSnapshot(capture);
    REQUIRE(snapshot);
    CHECK(copiedOptions == 1);
    CHECK_FALSE(driver.shouldCancelDiagnosticSnapshot(*snapshot));
    const auto capturedEntries = snapshot->schedulingSourceEntries;
    REQUIRE(capturedEntries);
    driver.sm.assignText("worker_unrelated_probe.sv", "module unrelated; endmodule\n");
    CHECK_FALSE(driver.shouldCancelDiagnosticSnapshot(*snapshot));
    CHECK(snapshot->schedulingSourceEntries != capturedEntries);
    const auto publications = server.client.diagnosticPublications.size();

    isolated_diagnostics::Result malformed;
    malformed.output = "invalid JSON";
    CHECK(driver.finishDiagnosticSnapshot(*snapshot, malformed, {}) == Outcome::Failed);
    CHECK_FALSE(malformed.error.empty());
    CHECK(driver.hasPendingDiagnostics());
    CHECK(server.client.diagnosticPublications.size() == publications);

    auto output = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input));
    isolated_diagnostics::Result reply;
    reply.output = rfl::json::write<rfl::UnderlyingEnums>(output);
    SECTION("current reply publishes") {
        CHECK(driver.finishDiagnosticSnapshot(*snapshot, reply, {}) == Outcome::Published);
        CHECK_FALSE(driver.hasPendingDiagnostics());
        CHECK(server.client.diagnosticVersions.at(document.m_uri) == 2);
        CHECK(server.client.diagnosticPublications.size() == publications + 1);
    }
    SECTION("source replacement alone invalidates reply") {
        constexpr char replacement[] = "class item; int latest; endclass\n";
        slang::SmallVector<char> text(std::begin(replacement), std::end(replacement));
        driver.sm.replaceBuffer(document.doc->getBuffer(), std::move(text));
        CHECK(driver.shouldCancelDiagnosticSnapshot(*snapshot));
        CHECK(driver.finishDiagnosticSnapshot(*snapshot, reply, {}) == Outcome::Obsolete);
        CHECK(driver.finishDiagnosticSnapshot(*snapshot, malformed, {}) == Outcome::Obsolete);
        isolated_diagnostics::Result undecoded;
        undecoded.output = "invalid JSON";
        CHECK(driver.finishDiagnosticSnapshot(*snapshot, undecoded, {}) == Outcome::Obsolete);
        CHECK(undecoded.error.empty());
        CHECK(driver.hasPendingDiagnostics());
        CHECK(server.client.diagnosticPublications.size() == publications);
    }
    SECTION("publication requires a concrete buffer for every captured source") {
        snapshot->buffers.push_back({});
        CHECK(driver.finishDiagnosticSnapshot(*snapshot, reply, {}) == Outcome::Obsolete);
        CHECK(driver.hasPendingDiagnostics());
        CHECK(server.client.diagnosticPublications.size() == publications);
    }
}

TEST_CASE("Private snapshots preserve unsaved preincludes and discard-close ownership") {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto root = std::filesystem::temp_directory_path() /
                ("slang-private-preinclude-" + std::to_string(stamp));
    REQUIRE(std::filesystem::create_directory(root));
    auto cleanup = slang::ScopeGuard([&] { std::filesystem::remove_all(root); });
    std::filesystem::create_directory(root / ".slang");
    std::ofstream(root / ".slang/server.json") << R"({"explorePreincludeFiles":["common.svh"]})";
    std::ofstream(root / "common.svh") << "`define FIELD_TYPE int\n";
    std::ofstream(root / "owner.sv") << "package p;\n`include \"item.svh\"\nendpackage\n";
    const std::string text = "class item; `FIELD_TYPE value; endclass\n";
    std::ofstream(root / "item.svh") << text;
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {
            {lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "snapshot"}}}});
    auto header = server.openFile((root / "item.svh").string(), text);
    auto macro = server.openFile((root / "common.svh").string(), "`define FIELD_TYPE int\n");
    changeWithoutDiagnostics(server, macro.m_uri, 1, "`define FIELD_TYPE snapshot_missing_type\n");
    changeWithoutDiagnostics(server, header.m_uri, 2, text + "// unsaved consumer\n");
    auto bad = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(bad);
    auto broken = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(bad->metadata, *bad->input));
    bool foundError = false;
    for (const auto& document : broken.documents)
        for (const auto& diagnostic : document.diagnostics)
            foundError |= document.uri == header.m_uri &&
                          diagnostic.message.find("snapshot_missing_type") != std::string::npos;
    CHECK(foundError);
    server.m_driver->commitDiagnosticSnapshot(*bad, std::move(broken), {});
    server.onDocDidClose({.textDocument = {.uri = macro.m_uri}});
    CHECK_FALSE(server.m_driver->isDiagnosticSnapshotCurrent(*bad));
    CHECK(server.getDoc(header.m_uri)->getText().find("unsaved consumer") != std::string::npos);
    changeWithoutDiagnostics(server, header.m_uri, 3, text + "// unsaved consumer\n");
    auto repair = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(repair);
    auto clean = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(repair->metadata, *repair->input));
    server.m_driver->commitDiagnosticSnapshot(*repair, std::move(clean), {});
    CHECK(server.client.getDiagnostics(header.m_uri).empty());
    CHECK(server.client.diagnosticVersions.at(header.m_uri) == 3);
}

#ifndef _WIN32
TEST_CASE("Diagnostic publications retain opened URI aliases through close and reopen",
          "[diagnostic-uri-alias]") {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto root = fs::temp_directory_path() / ("slang-diagnostic-alias-" + std::to_string(stamp));
    fs::create_directories(root / "physical");
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    fs::create_directory_symlink(fs::canonical(root / "physical"), root / "opened");
    const auto opened = root / "opened";
    const auto headerUri = URI::fromFile(opened / "item.svh");
    const auto physicalUri = URI::fromFile(fs::canonical(root / "physical") / "item.svh");
    const std::string clean = "class item; int value; endclass\n";
    const std::string broken = "class item; alias_missing_t value; endclass\n";
    std::ofstream(opened / "item.svh") << clean;
    std::ofstream(opened / "owner.sv") << "package p;\n`include \"item.svh\"\nendpackage\n";
    bool isolated = false;
    bool fullDesign = false;
    SECTION("sequential rendering") {
    }
    SECTION("private snapshot rendering") {
        isolated = true;
    }
    SECTION("full-design rendering") {
        fullDesign = true;
        std::ofstream(opened / "top.sv") << "module top; p::item test_object; endmodule\n";
        std::ofstream(opened / "design.f") << "owner.sv\ntop.sv\n";
    }
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {
            {lsp::WorkspaceFolder{.uri = URI::fromFile(opened), .name = "alias"}}}});
    server.openFile((opened / "owner.sv").string());
    server.openFile((opened / "item.svh").string(), clean);
    if (fullDesign)
        server.setBuildFile("design.f");
    auto publish = [&](int version, const std::string& text) {
        server.client.diagnosticPublications.clear();
        changeWithoutDiagnostics(server, headerUri, version, text);
        if (fullDesign) {
            REQUIRE(server.m_driver->comp);
            server.onDocDidSave({.textDocument = {.uri = headerUri}});
        }
        else if (isolated) {
            auto snapshot = server.m_driver->captureDiagnosticSnapshot({});
            REQUIRE(snapshot);
            auto output = server::executeDiagnosticJob(
                server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input));
            for (const auto& document : output.documents)
                CHECK(document.uri != physicalUri);
            server.m_driver->commitDiagnosticSnapshot(*snapshot, std::move(output), {});
        }
        else {
            server.m_driver->runPendingDiagnostics();
        }
        CHECK(server.client.diagnosticVersions.at(headerUri) == version);
        CHECK(std::ranges::count(server.client.diagnosticPublications, headerUri) == 1);
        CHECK(std::ranges::count(server.client.diagnosticPublications, physicalUri) == 0);
    };
    auto hasError = [&] {
        return std::ranges::any_of(server.client.getDiagnostics(headerUri), [](const auto& diag) {
            return diag.message.find("alias_missing_t") != std::string::npos;
        });
    };
    publish(7, broken);
    CHECK(hasError());
    publish(8, clean);
    if (fullDesign)
        CHECK_FALSE(hasError());
    else
        CHECK(server.client.getDiagnostics(headerUri).empty());
    publish(9, "class item; int value; int value; endclass\n");
    bool foundRelated = false;
    for (const auto& diagnostic : server.client.getDiagnostics(headerUri)) {
        if (diagnostic.relatedInformation)
            for (const auto& related : *diagnostic.relatedInformation) {
                foundRelated = true;
                CHECK(related.location.uri == headerUri);
            }
    }
    CHECK(foundRelated);
    server.client.diagnosticPublications.clear();
    server.onDocDidClose({.textDocument = {.uri = headerUri}});
    CHECK(std::ranges::count(server.client.diagnosticPublications, physicalUri) == 0);
    server.openFile((opened / "item.svh").string(), clean);
    publish(20, broken);
    CHECK(hasError());
    publish(21, clean);
    if (fullDesign)
        CHECK_FALSE(hasError());
    else
        CHECK(server.client.getDiagnostics(headerUri).empty());
}
#endif

#ifndef _WIN32
TEST_CASE("Opening an alias retires previously published physical include diagnostics",
          "[diagnostic-uri-alias]") {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto root = fs::temp_directory_path() / ("slang-diagnostic-adoption-" + std::to_string(stamp));
    fs::create_directories(root / "physical");
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    fs::create_directory_symlink(fs::canonical(root / "physical"), root / "opened");
    auto opened = root / "opened";
    auto alias = URI::fromFile(opened / "item.svh");
    auto physical = URI::fromFile(fs::canonical(root / "physical") / "item.svh");
    const std::string broken = "class item; int value endclass\n";
    const std::string clean = "class item; int value; endclass\n";
    std::ofstream(opened / "item.svh") << broken;
    std::ofstream(opened / "owner.sv") << "package p;\n`include \"item.svh\"\nendpackage\n";
    bool isolated = false;
    SECTION("sequential repair") {
    }
    SECTION("isolated repair") {
        isolated = true;
    }
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {
            {lsp::WorkspaceFolder{.uri = URI::fromFile(opened), .name = "alias"}}}});
    server.openFile((opened / "owner.sv").string());
    REQUIRE_FALSE(server.client.getDiagnostics(physical).empty());
    CHECK_FALSE(server.client.diagnosticVersions.at(physical));
    server.client.diagnosticPublications.clear();
    server.openFile((opened / "item.svh").string(), broken);
    REQUIRE_FALSE(server.client.getDiagnostics(alias).empty());
    CHECK(server.client.diagnosticVersions.at(alias) == 1);
    CHECK(server.client.getDiagnostics(physical).empty());
    CHECK(std::ranges::count(server.client.diagnosticPublications, physical) == 1);
    CHECK(std::ranges::find(server.client.diagnosticPublications, physical) <
          std::ranges::find(server.client.diagnosticPublications, alias));
    CHECK_FALSE(server.client.diagnosticVersions.at(physical));
    server.client.diagnosticPublications.clear();
    changeWithoutDiagnostics(server, alias, 2, clean);
    if (isolated) {
        auto snapshot = server.m_driver->captureDiagnosticSnapshot({});
        REQUIRE(snapshot);
        auto output = server::executeDiagnosticJob(
            server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input));
        server.m_driver->commitDiagnosticSnapshot(*snapshot, std::move(output), {});
    }
    else {
        server.m_driver->runPendingDiagnostics();
    }
    CHECK(server.client.getDiagnostics(alias).empty());
    CHECK(server.client.getDiagnostics(physical).empty());
    CHECK(server.client.diagnosticVersions.at(alias) == 2);
    CHECK(std::ranges::count(server.client.diagnosticPublications, physical) == 0);
}

TEST_CASE("Private preinclude clears use the open alias publication identity",
          "[diagnostic-uri-alias]") {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto root = fs::temp_directory_path() / ("slang-preinclude-alias-" + std::to_string(stamp));
    fs::create_directories(root / "physical/.slang");
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    fs::create_directory_symlink(fs::canonical(root / "physical"), root / "opened");
    auto opened = root / "opened";
    auto alias = URI::fromFile(opened / "common.svh");
    auto physical = URI::fromFile(fs::canonical(root / "physical") / "common.svh");
    std::ofstream(opened / ".slang/server.json") << R"({"explorePreincludeFiles":["common.svh"]})";
    std::ofstream(opened / "common.svh") << "`define FIELD_TYPE int\n";
    std::ofstream(opened / "owner.sv") << "package p;\n`include \"item.svh\"\nendpackage\n";
    const std::string item = "class item; `FIELD_TYPE value; endclass\n";
    std::ofstream(opened / "item.svh") << item;
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {
            {lsp::WorkspaceFolder{.uri = URI::fromFile(opened), .name = "alias"}}}});
    server.openFile((opened / "common.svh").string(), "`define FIELD_TYPE int\n");
    server.openFile((opened / "item.svh").string(), item);
    for (int version : {3, 4}) {
        changeWithoutDiagnostics(server, alias, version,
                                 version == 3 ? "`unknown_alias_directive\n`define FIELD_TYPE int\n"
                                              : "`define FIELD_TYPE int\n// repaired\n");
        auto snapshot = server.m_driver->captureDiagnosticSnapshot({});
        REQUIRE(snapshot);
        REQUIRE(std::ranges::count(snapshot->metadata.clearUris, physical) > 0);
        auto output = server::executeDiagnosticJob(
            server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input));
        for (const auto& document : output.documents)
            CHECK(document.uri != physical);
        server.client.diagnosticPublications.clear();
        server.m_driver->commitDiagnosticSnapshot(*snapshot, std::move(output), {});
        CHECK(std::ranges::count(server.client.diagnosticPublications, physical) == 0);
        CHECK(server.client.diagnosticVersions.at(alias) == version);
        if (version == 3)
            CHECK_FALSE(server.client.getDiagnostics(alias).empty());
        else
            CHECK(server.client.getDiagnostics(alias).empty());
    }
}
#endif

TEST_CASE("Configured initial open defers complete diagnostics and rejects superseded state",
          "[configured-open-deferral]") {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = fs::temp_directory_path() /
                      ("slang-configured-open-" + std::to_string(stamp));
    REQUIRE(fs::create_directory(root));
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    fs::create_directory(root / ".slang");
    std::ofstream(root / ".slang/server.json")
        << R"({"compilationFilelist":"files.f","flags":"--single-unit"})";
    std::ofstream(root / "files.f") << "owner.sv\n";
    std::ofstream(root / "owner.sv") << "package p;\n`include \"item.svh\"\nendpackage\n";
    const std::string clean = "class item; int value; endclass\n";
    std::string broken = "class item; missing_initial_t value; endclass\n";
    SECTION("complete semantic errors") {
    }
    SECTION("syntax errors") {
        broken = "class item; int value endclass\n";
    }
    SECTION("preprocessor errors") {
        broken = "`unknown_initial_directive\n" + clean;
    }
    std::ofstream(root / "item.svh") << broken;
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {
            {lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "deferred"}}}});
    const auto uri = URI::fromFile(root / "item.svh");
    server.client.diagnosticPublications.clear();
    server.m_driver->openDocument(uri, broken, 7, true);
    CHECK(server.client.diagnosticPublications.empty());
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    auto initial = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(initial);
    auto output = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(initial->metadata, *initial->input));
    auto document = std::find_if(output.documents.begin(), output.documents.end(),
                                 [&](const auto& d) { return d.uri == uri; });
    REQUIRE(document != output.documents.end());
    CHECK_FALSE(document->diagnostics.empty());
    server.m_driver->commitDiagnosticSnapshot(*initial, std::move(output), {});
    CHECK_FALSE(server.client.getDiagnostics(uri).empty());
    CHECK(server.client.diagnosticVersions.at(uri) == 7);
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    server.m_driver->openDocument(uri, broken, 8, true);
    auto obsolete = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(obsolete);
    auto stale = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(obsolete->metadata, *obsolete->input));
    changeWithoutDiagnostics(server, uri, 9, clean);
    CHECK_FALSE(server.m_driver->isDiagnosticSnapshotCurrent(*obsolete));
    CHECK_THROWS(server.m_driver->commitDiagnosticSnapshot(*obsolete, std::move(stale), {}));
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    auto latest = server.m_driver->captureDiagnosticSnapshot({});
    REQUIRE(latest);
    auto repair = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(latest->metadata, *latest->input));
    server.m_driver->commitDiagnosticSnapshot(*latest, std::move(repair), {});
    CHECK(server.client.getDiagnostics(uri).empty());
    CHECK(server.client.diagnosticVersions.at(uri) == 9);
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
}

// Fast cwd foundations are tested independently of timing measurements.
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/util/CwdCoordinator.h"
#include "slang/util/ThreadPool.h"
namespace {
struct FastCwdFixture {
    std::filesystem::path saved = std::filesystem::current_path();
    std::filesystem::path root, moved;
    FastCwdFixture() {
        static std::atomic<unsigned> serial{0};
        // CTest starts these cases in different processes. A process-local
        // counter and clock alone do not establish directory ownership.
        for (;;) {
            root = std::filesystem::temp_directory_path() /
                   ("slang-fast-cwd-" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                    "-" + std::to_string(serial++));
            std::error_code error;
            if (std::filesystem::create_directory(root, error))
                break;
            REQUIRE_FALSE(error);
        }
        std::filesystem::create_directories(root / "work");
        root = std::filesystem::canonical(root);
        moved = root.string() + "-moved";
    }
    ~FastCwdFixture() {
        std::error_code ec;
        std::filesystem::current_path(saved, ec);
        std::filesystem::remove_all(root, ec);
        std::filesystem::remove_all(moved, ec);
    }
    void write(std::string_view name, std::string_view text) {
        auto path = root / name;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path);
        out << text;
        REQUIRE(out.good());
    }
};
} // namespace

TEST_CASE("Fast cwd boundary mismatch discards and poisons context", "[fast-cwd]") {
    FastCwdFixture f;
    std::filesystem::current_path(f.root / "work");
    slang::SourceManager sm;
    sm.setFastCwdSnapshotChecks(true);
    sm.enableSnapshotRecording();
    SECTION("begin detects ancestor rename") {
        std::filesystem::rename(f.root, f.moved);
        CHECK_THROWS_WITH(sm.beginFastCwdPhase(),
                          "fast cwd snapshot context changed or is unavailable; result discarded; "
                          "reload configuration");
    }
    SECTION("end detects ancestor rename") {
        auto phase = sm.beginFastCwdPhase();
        std::filesystem::rename(f.root, f.moved);
        CHECK_THROWS(phase.finish());
        std::filesystem::rename(f.moved, f.root);
        CHECK_THROWS(sm.beginFastCwdPhase()); // sticky even after pathname restored
    }
    SECTION("end detects changed current directory") {
        auto phase = sm.beginFastCwdPhase();
        std::filesystem::current_path(f.root); // simulate an uncoordinated writer
        CHECK_THROWS(phase.finish());
    }
    SECTION("end detects removed cwd") {
        auto phase = sm.beginFastCwdPhase();
        std::filesystem::remove(f.root / "work");
        CHECK_THROWS(phase.finish());
    }
    CHECK_THROWS(sm.captureSnapshot({}));
    // A failed / unwound lease must not strand the process coordinator.
    std::error_code ec;
    CHECK_NOTHROW(slang::CwdCoordinator::setCurrentPath(f.saved, ec));
    CHECK_FALSE(ec);
}

TEST_CASE("Fast cwd restored transient namespace changes are outside contract", "[fast-cwd]") {
    FastCwdFixture f;
    std::filesystem::current_path(f.root / "work");
    slang::SourceManager sm;
    sm.setFastCwdSnapshotChecks(true);
    sm.enableSnapshotRecording();
    auto phase = sm.beginFastCwdPhase();
    std::filesystem::rename(f.root, f.moved);
    std::filesystem::rename(f.moved, f.root);
    CHECK_NOTHROW(phase.finish()); // documented limitation, not detection coverage
}

TEST_CASE("Fast cwd pool workers borrow owner lease and reject writers without deadlock",
          "[fast-cwd]") {
    FastCwdFixture f;
    for (unsigned i = 0; i != 16; ++i)
        f.write("work/root" + std::to_string(i) + ".sv", "package p; int item; endpackage\n");
    std::filesystem::current_path(f.root / "work");
    slang::SourceManager sm;
    sm.setFastCwdSnapshotChecks(true);
    sm.enableSnapshotRecording();
    auto outer = sm.beginFastCwdPhase();
    auto nested = sm.beginFastCwdPhase();
    slang::ThreadPool pool(4);
    std::atomic<unsigned> loaded{0}, rejected{0}, phaseRejected{0};
    pool.detach_loop(size_t(0), size_t(16), [&](size_t i) {
        auto root = sm.readSource("root" + std::to_string(i) + ".sv");
        if (root) {
            auto tree = slang::syntax::SyntaxTree::fromBuffer(*root, sm);
            if (tree->diagnostics().empty())
                ++loaded;
        }
        try {
            std::error_code ec;
            slang::CwdCoordinator::setCurrentPath(f.root, ec);
        }
        catch (const std::runtime_error&) {
            ++rejected;
        }
        try {
            auto forbidden = sm.beginFastCwdPhase();
            forbidden.finish();
        }
        catch (const std::runtime_error&) {
            ++phaseRejected;
        }
    });
    pool.wait();
    CHECK(loaded == 16);
    CHECK(rejected == 16);
    CHECK(phaseRejected == 16);
    CHECK(std::filesystem::current_path() == f.root / "work");
    nested.finish();
    outer.finish();
    CHECK_NOTHROW(sm.captureSnapshot(sm.getAllBuffers()));
    std::error_code ec;
    CHECK_NOTHROW(slang::CwdCoordinator::setCurrentPath(f.saved, ec));
    CHECK_FALSE(ec);
}

TEST_CASE("Fast cwd cancellation unwinds lease and strict reads stay enabled outside phase",
          "[fast-cwd]") {
    FastCwdFixture f;
    f.write("work/root.sv", "module m; endmodule\n");
    std::filesystem::current_path(f.root / "work");
    slang::SourceManager sm;
    sm.setFastCwdSnapshotChecks(true);
    sm.enableSnapshotRecording();
    lsp::RequestContext ctx("fast-cwd-test", std::nullopt);
    ctx.cancel();
    CHECK_THROWS([&] {
        auto phase = sm.beginFastCwdPhase();
        ctx.throwIfCancelled("fast cwd cancellation test");
        phase.finish();
    }());
    CHECK_NOTHROW([&] {
        auto phase = sm.beginFastCwdPhase();
        phase.finish();
    }());
    std::error_code ec;
    slang::CwdCoordinator::setCurrentPath(f.root, ec);
    REQUIRE_FALSE(ec);
    REQUIRE(sm.readSource(f.root / "work/root.sv")); // outside lease observes different cwd
    slang::CwdCoordinator::setCurrentPath(f.root / "work", ec);
    REQUIRE_FALSE(ec);
    CHECK_THROWS(sm.captureSnapshot(sm.getAllBuffers()));
}

TEST_CASE("Fast and strict snapshot reads preserve aliases misses directives and replay",
          "[fast-cwd]") {
    FastCwdFixture f;
    f.write("work/root.sv",
            "`include \"header.svh\"\nmodule m; initial $display(`__FILE__); endmodule\n");
    f.write("work/header.svh", "`line 31 \"virtual.sv\" 0\nBAD SYNTAX\n");
    std::filesystem::create_directory_symlink(f.root / "work", f.root / "alias");
    std::filesystem::current_path(f.root / "work");
    std::vector<std::string> diagnostics;
    std::vector<size_t> lookupCounts;
    for (bool fast : {false, true}) {
        slang::SourceManager sm;
        sm.setFastCwdSnapshotChecks(fast);
        sm.enableSnapshotRecording();
        auto phase = sm.beginFastCwdPhase();
        REQUIRE_FALSE(sm.addUserDirectories((f.root / "work").string()));
        auto root = sm.readSource("root.sv");
        REQUIRE(root);
        auto tree = slang::syntax::SyntaxTree::fromBuffer(*root, sm);
        REQUIRE(sm.readSource(f.root / "alias/header.svh"));
        REQUIRE_FALSE(sm.readSource("missing.svh"));
        auto before = slang::DiagnosticEngine::reportAll(sm, tree->diagnostics());
        auto snapshot = sm.captureSnapshot(sm.getAllBuffers());
        phase.finish();
        diagnostics.push_back(before);
        lookupCounts.push_back(snapshot.lookups.size());
        slang::SourceManager replay;
        replay.loadSnapshot(snapshot);
        auto restored = replay.createRootBuffer(snapshot.graphFileIds.front());
        auto restoredTree = slang::syntax::SyntaxTree::fromBuffer(restored, replay);
        CHECK(slang::DiagnosticEngine::reportAll(replay, restoredTree->diagnostics()) == before);
        CHECK_FALSE(replay.readSource("missing.svh"));
        CHECK_THROWS_AS(replay.readSource("not-recorded.svh"),
                        slang::SourceManager::SnapshotIncompleteError);
    }
    CHECK(diagnostics[0] == diagnostics[1]);
    CHECK(lookupCounts[0] == lookupCounts[1]);
}

#include "slang/parsing/Preprocessor.h"
TEST_CASE("Fast cwd failed analysis never publishes diagnostics", "[fast-cwd]") {
    FastCwdFixture f;
    std::filesystem::current_path(f.root / "work");
    Config config;
    config.fastCwdSnapshotChecks = true;
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         (f.root / "work").string(), nullptr);
    bool renamed = false;
    auto callback = [&](slang::BufferID, bool, bool) {
        if (!renamed) {
            std::filesystem::rename(f.root, f.moved);
            renamed = true;
        }
    };
    driver->options.insertOrGet<slang::parsing::PreprocessorOptions>().bufferChangeCB = callback;
    const auto publications = client.diagnosticPublications.size();
    CHECK_THROWS(driver->openDocument(URI::fromFile(f.root / "work/root.sv"),
                                      "package p; missing_t value; endpackage\n", 1));
    CHECK(renamed);
    CHECK(client.diagnosticPublications.size() == publications);
    std::filesystem::rename(f.moved, f.root);
    CHECK_THROWS(driver->sm.beginFastCwdPhase());
}

TEST_CASE("Fast and strict preserve symlink target conflict rejection", "[fast-cwd]") {
    FastCwdFixture f;
    f.write("work/first.svh", "int first;\n");
    f.write("work/second.svh", "int second;\n");
    std::filesystem::current_path(f.root / "work");
    for (bool fast : {false, true}) {
        std::error_code ec;
        std::filesystem::remove(f.root / "work/alias.svh", ec);
        std::filesystem::create_symlink("first.svh", f.root / "work/alias.svh");
        slang::SourceManager sm;
        sm.setFastCwdSnapshotChecks(fast);
        sm.enableSnapshotRecording();
        auto phase = sm.beginFastCwdPhase();
        REQUIRE(sm.readSource("alias.svh"));
        std::filesystem::remove(f.root / "work/alias.svh");
        std::filesystem::create_symlink("second.svh", f.root / "work/alias.svh");
        REQUIRE(sm.readSource("alias.svh"));
        phase.finish();
        CHECK_THROWS(sm.captureSnapshot(sm.getAllBuffers()));
    }
}

TEST_CASE("Internal cwd writer serializes nested command files and preserves setter errors",
          "[fast-cwd]") {
    FastCwdFixture f;
    f.write("one/inner.f", "root.sv\n");
    f.write("one/outer.f", "-F inner.f\n");
    f.write("one/root.sv", "package one; endpackage\n");
    f.write("two/inner.f", "root.sv\n");
    f.write("two/outer.f", "-F inner.f\n");
    f.write("two/root.sv", "package two; endpackage\n");
    slang::driver::Driver a, b;
    auto& first = a.sourceManager;
    auto& second = b.sourceManager;
    a.addStandardArgs();
    b.addStandardArgs();
    std::atomic<unsigned> completed{0};
    std::thread t1([&] {
        if (a.processCommandFiles((f.root / "one/outer.f").string(), true, false))
            ++completed;
    });
    std::thread t2([&] {
        if (b.processCommandFiles((f.root / "two/outer.f").string(), true, false))
            ++completed;
    });
    t1.join();
    t2.join();
    CHECK(completed == 2);
    CHECK(std::filesystem::current_path() == f.saved);
    REQUIRE(a.processOptions(false));
    REQUIRE(b.processOptions(false));
    a.options.numThreads = 1;
    b.options.numThreads = 1;
    REQUIRE(a.parseAllSources());
    REQUIRE(b.parseAllSources());
    REQUIRE(a.syntaxTrees.size() == 1);
    REQUIRE(b.syntaxTrees.size() == 1);
    CHECK(first.getFullPath(a.syntaxTrees.front()->getSourceBufferIds().front()) ==
          f.root / "one/root.sv");
    CHECK(second.getFullPath(b.syntaxTrees.front()->getSourceBufferIds().front()) ==
          f.root / "two/root.sv");
    std::error_code nativeError, coordinatedError;
    std::filesystem::current_path(f.root / "nonexistent", nativeError);
    slang::CwdCoordinator::setCurrentPath(f.root / "nonexistent", coordinatedError);
    CHECK(nativeError == coordinatedError);
    CHECK(std::filesystem::current_path() == f.saved);
}

TEST_CASE("Fast cwd cancelled analysis cannot publish and retry releases phase", "[fast-cwd]") {
    FastCwdFixture f;
    std::filesystem::current_path(f.root / "work");
    Config config;
    config.fastCwdSnapshotChecks = true;
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         (f.root / "work").string(), nullptr);
    auto doc = server::SlangDoc::fromText(*driver, URI::fromFile(f.root / "work/root.sv"),
                                          "package p; class c; int field; endclass endpackage\n");
    std::string checkpoint;
    SECTION("after parse") {
        checkpoint = "before analysis construction";
    }
    SECTION("before publication") {
        checkpoint = "before analysis publication";
    }
    lsp::RequestContext ctx("fast-cancel", 1);
    ctx.setCheckpointObserverForTesting([&](std::string_view name) {
        if (name == checkpoint)
            ctx.cancel();
    });
    CHECK_THROWS_AS(doc->getAnalysis(ctx), lsp::RequestCancelled);
    std::error_code ec;
    CHECK_NOTHROW(slang::CwdCoordinator::setCurrentPath(f.root / "work", ec));
    CHECK_FALSE(ec);
    CHECK_NOTHROW(doc->getAnalysis());
    CHECK(client.diagnosticPublications.empty());
}

TEST_CASE("Fast cwd background failure reports error and retains pending diagnostics",
          "[fast-cwd]") {
    class FastHarness : public ServerHarness {
    public:
        using SlangServer::runBackgroundWork;
        void useFastMode() {
            Config c;
            c.fastCwdSnapshotChecks = true;
            loadConfig(c, false);
        }
    };
    FastCwdFixture f;
    std::filesystem::current_path(f.root / "work");
    FastHarness server;
    server.useFastMode();
    const auto header = URI::fromFile(f.root / "work/background.svh");
    server.onDocDidOpen({.textDocument = {.uri = header,
                                          .languageId = "systemverilog",
                                          .version = 1,
                                          .text = "class c; int field; endclass\n"}});
    server.onDocDidOpen(
        {.textDocument = {.uri = URI::fromFile(f.root / "work/background-owner.sv"),
                          .languageId = "systemverilog",
                          .version = 1,
                          .text = "package p;\n`include \"background.svh\"\nendpackage\n"}});
    changeWithoutDiagnostics(server, header, 2, "class c; missing_t field; endclass\n");
    const auto count = server.client.diagnosticPublications.size();
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    std::filesystem::rename(f.root, f.moved);
    CHECK_THROWS_AS(server.runBackgroundWork({}), slang::SourceManager::FastCwdContextError);
    server.client.expectError("fast cwd snapshot context changed or is unavailable; result "
                              "discarded; reload configuration");
    CHECK(server.client.diagnosticPublications.size() == count);
    CHECK(server.m_driver->hasPendingDiagnostics());
    std::filesystem::rename(f.moved, f.root);
}

TEST_CASE("Fast SourceLoader joins parallel sources and separate units before release",
          "[fast-cwd]") {
    FastCwdFixture f;
    for (unsigned i = 0; i < 16; i++)
        f.write("work/root" + std::to_string(i) + ".sv",
                "package p" + std::to_string(i) + "; int field; endpackage\n");
    bool grouped = false;
    SECTION("parallel independent roots") {
    }
    SECTION("parallel native -C groups") {
        grouped = true;
    }
    for (unsigned group = 0; group < 4; group++) {
        std::string body;
        for (unsigned offset = 0; offset < 4; offset++)
            body += "root" + std::to_string(group * 4 + offset) + ".sv\n";
        f.write("work/group" + std::to_string(group) + ".f", body);
    }
    std::filesystem::current_path(f.root / "work");
    for (bool fast : {false, true}) {
        slang::driver::Driver driver;
        driver.addStandardArgs();
        std::string args = "--threads 4 ";
        if (grouped) {
            for (unsigned i = 0; i < 4; i++)
                args += "-C group" + std::to_string(i) + ".f ";
        }
        else {
            for (unsigned i = 0; i < 16; i++)
                args += "root" + std::to_string(i) + ".sv ";
        }
        slang::CommandLine::ParseOptions parseOpts;
        parseOpts.ignoreProgramName = true;
        REQUIRE(driver.parseCommandLine(args, parseOpts));
        REQUIRE(driver.processOptions(false));
        driver.sourceManager.setFastCwdSnapshotChecks(fast);
        driver.sourceManager.enableSnapshotRecording(true);
        REQUIRE(driver.parseAllSources());
        REQUIRE(driver.syntaxTrees.size() == (grouped ? 4 : 16));
        for (auto& tree : driver.syntaxTrees)
            CHECK(tree->diagnostics().empty());
        CHECK_NOTHROW(driver.sourceManager.captureSnapshot(driver.sourceManager.getAllBuffers()));
        std::error_code ec;
        CHECK_NOTHROW(slang::CwdCoordinator::setCurrentPath(f.root / "work", ec));
        CHECK_FALSE(ec);
    }
}

TEST_CASE("Fast cwd synchronous notification failure reaches client without pending background",
          "[fast-cwd][fast-cwd-notification]") {
    class NotificationHarness : public ServerHarness {
    public:
        using SlangServer::processMessage;
        void useFastMode() {
            Config c;
            c.fastCwdSnapshotChecks = true;
            loadConfig(c, false);
        }
    };
    FastCwdFixture f;
    std::filesystem::current_path(f.root / "work");
    NotificationHarness server;
    server.useFastMode();
    auto uri = URI::fromFile(f.root / "work/notification.sv");
    bool save = false;
    SECTION("didOpen") {
    }
    SECTION("didSave") {
        save = true;
    }
    lsp::DidOpenTextDocumentParams open{
        .textDocument = {.uri = uri,
                         .languageId = "systemverilog",
                         .version = 1,
                         .text = "package p; int field; endpackage\n"}};
    if (save)
        server.processMessage({.method = "textDocument/didOpen",
                               .params = rfl::to_generic<rfl::UnderlyingEnums>(open)});
    auto count = server.client.diagnosticPublications.size();
    std::filesystem::rename(f.root, f.moved);
    if (save)
        server.processMessage({.method = "textDocument/didSave",
                               .params = rfl::to_generic<rfl::UnderlyingEnums>(
                                   lsp::DidSaveTextDocumentParams{.textDocument = {.uri = uri}})});
    else
        server.processMessage({.method = "textDocument/didOpen",
                               .params = rfl::to_generic<rfl::UnderlyingEnums>(open)});
    CHECK(server.client.diagnosticPublications.size() == count);
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    server.client.expectError("fast cwd snapshot context changed or is unavailable; result "
                              "discarded; reload configuration");
    std::filesystem::rename(f.moved, f.root);
}

TEST_CASE("Fast cwd synchronous failures report again after configuration reload",
          "[fast-cwd][fast-cwd-notification]") {
    class ReloadNotificationHarness : public ServerHarness {
    public:
        using SlangServer::m_diagnosticFallbackReason;
        using SlangServer::processMessage;
        void useFastMode() {
            Config config;
            config.fastCwdSnapshotChecks = true;
            loadConfig(config, false);
        }
    };
    FastCwdFixture fixture;
    std::filesystem::current_path(fixture.root / "work");
    ReloadNotificationHarness server;
    server.useFastMode();
    const auto uri = URI::fromFile(fixture.root / "work/reloaded.sv");
    lsp::DidOpenTextDocumentParams open{
        .textDocument = {.uri = uri,
                         .languageId = "systemverilog",
                         .version = 1,
                         .text = "package p; int field; endpackage\n"}};

    for (int cycle = 0; cycle < 2; ++cycle) {
        const auto count = server.client.diagnosticPublications.size();
        std::filesystem::rename(fixture.root, fixture.moved);
        if (cycle == 0) {
            server.processMessage({.method = "textDocument/didOpen",
                                   .params = rfl::to_generic<rfl::UnderlyingEnums>(open)});
        }
        else {
            server.processMessage(
                {.method = "textDocument/didSave",
                 .params = rfl::to_generic<rfl::UnderlyingEnums>(
                     lsp::DidSaveTextDocumentParams{.textDocument = {.uri = uri}})});
        }
        CHECK(server.client.diagnosticPublications.size() == count);
        CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
        server.client.expectError("fast cwd snapshot context changed or is unavailable; result "
                                  "discarded; reload configuration");
        std::filesystem::rename(fixture.moved, fixture.root);
        if (cycle == 0)
            server.useFastMode();
    }
    server.m_diagnosticFallbackReason = "unrelated diagnostic worker failure";
    server.useFastMode();
    CHECK(server.m_diagnosticFallbackReason == "unrelated diagnostic worker failure");
}

TEST_CASE("Library macro warning filters survive diagnostic snapshot reuse", "[macro-warnings]") {
    namespace fs = std::filesystem;
    const bool suppress = GENERATE(false, true);
    auto root = fs::temp_directory_path() /
                ("slang-macro-warnings-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / ".slang");
    fs::create_directories(root / "uvm");
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    std::ofstream(root / ".slang/server.json")
        << "{\"compilationFilelist\":\"files.f\",\"experimentalUvmPrefixCache\":true,"
           "\"flags\":\"--single-unit --threads 1 -Wcase-default -Wwidth-trunc -Wint-bool-conv"
        << (suppress ? " --suppress-macro-warnings " + (root / "uvm/**").generic_string() : "")
        << "\"}";
    std::ofstream(root / "files.f") << "uvm/uvm_pkg.sv\nowner.sv\n";
    std::ofstream(root / "uvm/macros.svh")
        << "`define LIB_CASE begin int fixed_value; case(fixed_value) 1: ; endcase end\n"
           "`define LIB_NARROW(value) begin byte narrow; narrow = value; end\n"
           "`define LIB_ERROR(value) value.missing_member = 1;\n";
    std::ofstream(root / "uvm/uvm_pkg.sv")
        << "`include \"macros.svh\"\npackage uvm_pkg; class base; endclass endpackage\n";
    std::ofstream(root / "owner.sv") << "package app;\n`include \"item.svh\"\nendpackage\n";
    const std::string text = R"(
class item extends uvm_pkg::base;
    task run();
        int user_value;
        `LIB_CASE
        `LIB_NARROW(user_value)
        if (user_value) begin end
        // ERROR_MARK
    endtask
endclass
)";
    std::ofstream(root / "item.svh") << text;
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "test"}}}});
    auto uri = URI::fromFile(root / "item.svh");
    server.m_driver->openDocument(uri, text, 1, true);
    server::DiagnosticJobSession session;
    server::DiagnosticJobStatistics statistics;
    for (int version = 1; version <= 3; ++version) {
        std::string current = text;
        if (version == 2)
            current.replace(current.find("// ERROR_MARK"), std::string("// ERROR_MARK").size(),
                            "`LIB_ERROR(this)");
        if (version > 1)
            changeWithoutDiagnostics(server, uri, version, current);
        auto snapshot = server.m_driver->captureDiagnosticSnapshot({});
        REQUIRE(snapshot);
        auto input = server::encodeDiagnosticJob(snapshot->metadata, *snapshot->input);
        auto native = server::executeDiagnosticJob(input);
        auto reused = session.execute(input, {}, &statistics);
        REQUIRE(native.documents.size() == 1);
        REQUIRE(reused.documents.size() == 1);
        CHECK(diagnosticObjects(native.documents[0].diagnostics) ==
              diagnosticObjects(reused.documents[0].diagnostics));
        CHECK(reused.documents[0].version == version);
        auto& diagnostics = reused.documents[0].diagnostics;
        auto count = [&](std::string_view message) {
            return std::ranges::count_if(diagnostics, [&](const auto& d) {
                return d.message.find(message) != std::string::npos;
            });
        };
        CHECK(count("missing 'default'") == (suppress ? 0 : 1));
        CHECK(count("truncates from 32 to 8") == 1);
        CHECK(count("to boolean value") == 1);
        CHECK(std::ranges::count_if(diagnostics, [](const auto& d) {
                  return d.severity == lsp::DiagnosticSeverity::Error;
              }) == (version == 2 ? 1 : 0));
    }
    CHECK(statistics.reusedPrefixes >= 1);
}

#if defined(__linux__) || defined(__APPLE__)
TEST_CASE("Full-design body-query retirement defers diagnostics and keeps latest text",
          "[method-body][frozen-retirement]") {
    const bool topMode = GENERATE(false, true);
    namespace fs = std::filesystem;
    auto root = fs::canonical(fs::temp_directory_path()) /
                ("slang-body-retire-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / ".slang");
    std::optional<std::string> previous;
    if (auto* value = std::getenv("SLANG_UVM_GENERATION_EDIT_LIMIT"))
        previous = value;
    setenv("SLANG_UVM_GENERATION_EDIT_LIMIT", "1", 1);
    auto cleanup = slang::ScopeGuard([&] {
        if (previous)
            setenv("SLANG_UVM_GENERATION_EDIT_LIMIT", previous->c_str(), 1);
        else
            unsetenv("SLANG_UVM_GENERATION_EDIT_LIMIT");
        fs::remove_all(root);
    });
    Config config;
    config.flags = "--single-unit --threads 1";
    config.experimentalUvmPrefixCache = true;
    config.experimentalMethodBodyQueries = true;
    config.experimentalDiagnosticDeltaPublishing = true;
    if (topMode)
        config.compilationFilelist = "files.f";
    else
        config.build = "files.f";
    std::ofstream(root / ".slang/server.json") << rfl::json::write(config);
    std::ofstream(root / "files.f") << "uvm_pkg.sv\ntop.sv\n";
    std::ofstream(root / "uvm_pkg.sv") << "package uvm_pkg; class base; endclass endpackage\n";
    const std::string original = "module top; initial $display(1); endmodule\n";
    std::ofstream(root / "top.sv") << original;
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "body"}}}});
    const auto uri = URI::fromFile(root / "top.sv");
    if (topMode)
        server.setTopLevel(std::string(uri.getPath()));
    REQUIRE(server.m_driver->comp);
    server.m_driver->openDocument(uri, original, 1, true);
    const auto epoch = server.m_driver->completions.getCompletionEpoch();
    const auto publications = server.client.diagnosticPublications.size();
    changeWithoutDiagnostics(server, uri, 2, original + "\n");
    // Deliberately incomplete latest input must survive retirement without
    // foreground diagnosis of either the previous text or this intermediate edit.
    const std::string latest = "module top; initial missing_user_task( ; endmodule\n";
    changeWithoutDiagnostics(server, uri, 3, latest);
    CHECK(server.m_driver->completions.getCompletionEpoch() != epoch);
    CHECK(server.m_driver->getDocument(uri)->textMatches(latest));
    CHECK(server.client.diagnosticPublications.size() == publications);
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    server.m_driver->runPendingDiagnostics({});
    CHECK(server.client.diagnosticVersions.at(uri) == 3);
    CHECK_FALSE(server.client.getDiagnostics(uri).empty());
    changeWithoutDiagnostics(server, uri, 4, original);
    server.m_driver->runPendingDiagnostics({});
    CHECK(server.client.diagnosticVersions.at(uri) == 4);
    CHECK(server.client.getDiagnostics(uri).empty());
}
#endif

TEST_CASE("Cancelled full-design dataflow leaves a queryable owner and retries native diagnostics",
          "[diagnostic-cancellation][method-body]") {
    const auto boundary = GENERATE("after diagnostic procedure", "after diagnostic scope");
    namespace fs = std::filesystem;
    auto root = fs::canonical(fs::temp_directory_path()) /
                ("slang-dataflow-cancel-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / ".slang");
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    std::ofstream(root / ".slang/server.json")
        << R"({"build":"files.f","flags":"--single-unit --threads 1"})";
    std::ofstream(root / "files.f") << "top.sv\n";
    const std::string original = "module top; int value; initial value=1; endmodule\n";
    const std::string latest = "module top; int value; initial value=missing_user_value; "
                               "always_comb value=2; endmodule\n";
    std::ofstream(root / "top.sv") << original;
    lsp::InitializeParams params{
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "cancel"}}}};
    ServerHarness server(params);
    const auto uri = URI::fromFile(root / "top.sv");
    server.m_driver->openDocument(uri, original, 1, true);
    changeWithoutDiagnostics(server, uri, 2, latest);
    const auto publications = server.client.diagnosticPublications.size();
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    bool interrupted = false;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == boundary) {
            interrupted = true;
            ctx.cancel();
        }
    });
    CHECK_THROWS_AS(server.m_driver->runPendingDiagnostics(ctx), lsp::RequestCancelled);
    REQUIRE(interrupted);
    CHECK(server.client.diagnosticPublications.size() == publications);
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    auto current = server.m_driver->comp->createActiveDesignContext({});
    CHECK_FALSE(current.getAnalysis().compilation.isFrozen());
    auto completion = server.getDocCompletion(
        {.textDocument = {.uri = uri}, .position = {.line = 0, .character = 40}});
    REQUIRE(rfl::holds_alternative<std::vector<lsp::CompletionItem>>(completion));
    server.m_driver->runPendingDiagnostics({});
    CHECK(server.client.diagnosticVersions.at(uri) == 2);
    REQUIRE_FALSE(server.client.getDiagnostics(uri).empty());
    std::ofstream(root / "top.sv") << latest;
    ServerHarness native(params);
    native.m_driver->openDocument(uri, latest, 2, true);
    CHECK(diagnosticObjects(server.client.getDiagnostics(uri)) ==
          diagnosticObjects(native.client.getDiagnostics(uri)));
}

#if defined(__linux__) || defined(__APPLE__)
TEST_CASE(
    "Cooperative retirement cancels transactionally and keeps current queries and diagnostics",
    "[cooperative-retirement]") {
    const bool delta = GENERATE(false, true);
    const bool semantic = GENERATE(false, true);
    const auto cancelAt = GENERATE("after retirement inputs", "after retirement model",
                                   "before retirement commit");
    CAPTURE(delta, semantic, cancelAt);
    namespace fs = std::filesystem;
    auto root = fs::canonical(fs::temp_directory_path()) /
                ("slang-cooperative-retire-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / ".slang");
    std::optional<std::string> previous;
    if (auto* value = std::getenv("SLANG_UVM_GENERATION_EDIT_LIMIT"))
        previous = value;
    setenv("SLANG_UVM_GENERATION_EDIT_LIMIT", "1", 1);
    auto cleanup = slang::ScopeGuard([&] {
        if (previous)
            setenv("SLANG_UVM_GENERATION_EDIT_LIMIT", previous->c_str(), 1);
        else
            unsetenv("SLANG_UVM_GENERATION_EDIT_LIMIT");
        fs::remove_all(root);
    });
    Config config;
    config.build = "files.f";
    config.flags = "--single-unit --threads 1";
    config.experimentalUvmPrefixCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.experimentalDiagnosticDeltaPublishing = delta;
    if (semantic) {
        // Exercise the same configured and explicit command file with actual
        // macro options, including after a cancelled replacement and a repair.
        config.compilationFilelist = "files.f";
        config.experimentalUvmSemanticCache = true;
        config.uvm = Config::UvmConfig{.sourceDirectory = root.string(), .entryFile = "uvm_pkg.sv"};
    }
    std::ofstream(root / ".slang/server.json") << rfl::json::write(config);
    const std::string filelist = "-DRETIRE_VALUE=1\nuvm_pkg.sv\ntop.sv\n";
    std::ofstream(root / "files.f") << filelist;
    std::ofstream(root / "uvm_pkg.sv")
        << "package uvm_pkg; localparam int VALUE=`RETIRE_VALUE; class base; endclass endpackage\n";
    const std::string original = "module top; int value; initial value=1; endmodule\n";
    std::ofstream(root / "top.sv") << original;
    struct Harness : ServerHarness {
        using ServerHarness::ServerHarness;
        using SlangServer::admitRetirementInputs;
        using SlangServer::backgroundGracePeriod;
        using SlangServer::hasBackgroundWork;
        using SlangServer::m_contextBudget;
        using SlangServer::m_contextHardBudget;
        using SlangServer::m_contextRetirement;
        using SlangServer::m_contextRetry;
        using SlangServer::runBackgroundWork;
    };
    Harness server(lsp::InitializeParams{.workspaceFolders = {{lsp::WorkspaceFolder{
                                             .uri = URI::fromFile(root), .name = "retire"}}}});
    const auto uri = URI::fromFile(root / "top.sv");
    server.m_driver->openDocument(uri, original, 1, true);
    server.m_driver->runPendingDiagnostics({});
    const auto baselineDiagnostics = diagnosticObjects(server.client.getDiagnostics(uri));
    auto* owner = server.m_driver.get();
    const auto epoch = owner->completions.getCompletionEpoch();
    changeWithoutDiagnostics(server, uri, 2, original + "\n");
    const std::string invalid = "module top; int value; initial value=missing_value; endmodule\n";
    changeWithoutDiagnostics(server, uri, 3, invalid);
    CHECK(server.m_contextRetirement.isPending());
    CHECK(server.m_driver.get() == owner);
    server.runBackgroundWork({}); // Current diagnostics precede opportunistic retirement.
    CHECK(server.client.diagnosticVersions.at(uri) == 3);
    REQUIRE_FALSE(server.client.getDiagnostics(uri).empty());
    const auto diagnostics = diagnosticObjects(server.client.getDiagnostics(uri));
    const auto publications = server.client.diagnosticPublications.size();
    lsp::RequestContext cancellation("retirement", std::nullopt);
    bool reached = false;
    size_t candidateModels = 0;
    cancellation.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == "before full-model publication")
            ++candidateModels;
        if (where == cancelAt) {
            reached = true;
            cancellation.cancel();
        }
    });
    CHECK_THROWS_AS(server.runBackgroundWork(cancellation), lsp::RequestCancelled);
    REQUIRE(reached);
    CHECK(candidateModels == 0); // Old query owners still live until the driver commits.
    CHECK(server.m_driver.get() == owner);
    CHECK(server.m_driver->completions.getCompletionEpoch() == epoch);
    CHECK(server.m_contextRetirement.isPending());
    CHECK(server.client.diagnosticPublications.size() == publications);
    CHECK(diagnosticObjects(server.client.getDiagnostics(uri)) == diagnostics);
    CHECK(server.m_driver->getDocument(uri)->textMatches(invalid));
    // Use a synthetic future clock to make this direct-call test independent
    // of machine scheduling. The wire tests exercise the actual timed queue.
    server.m_contextRetry.defer(std::chrono::milliseconds(500),
                                server::MaintenanceRetry::Clock::now() + std::chrono::hours(1));
    CHECK(server.backgroundGracePeriod() > std::chrono::seconds(1));
    lsp::RequestContext waiting("maintenance wait", std::nullopt);
    bool workStarted = false;
    waiting.setCheckpointObserverForTesting([&](std::string_view) { workStarted = true; });
    server.runBackgroundWork(waiting);
    CHECK_FALSE(workStarted);
    CHECK(server.m_driver.get() == owner);
    CHECK(server.client.diagnosticPublications.size() == publications);
    auto hover = server.getDocHover({.textDocument = {.uri = uri}, .position = {0, 16}});
    REQUIRE(hover);
    std::ofstream(root / "files.f") << "missing.sv\n";
    server.m_contextRetry.reset(); // Explicitly dispatch the next maintenance attempt.
    server.runBackgroundWork({});
    CHECK(server.m_driver.get() == owner);
    CHECK_FALSE(server.m_contextRetirement.isPending());
    CHECK(server.client.diagnosticPublications.size() == publications);
    CHECK(diagnosticObjects(server.client.getDiagnostics(uri)) == diagnostics);
    std::ofstream(root / "files.f") << filelist;
    // A later edit must survive the retry. Neither draft may clear editor diagnostics.
    server.m_contextRetry.defer(std::chrono::milliseconds(500),
                                server::MaintenanceRetry::Clock::now() + std::chrono::hours(1));
    changeWithoutDiagnostics(server, uri, 4, original);
    CHECK(server.backgroundGracePeriod() <= std::chrono::milliseconds(2));
    server.runBackgroundWork({});
    CHECK(server.client.diagnosticVersions.at(uri) == 4);
    CHECK(diagnosticObjects(server.client.getDiagnostics(uri)) == baselineDiagnostics);
    server.runBackgroundWork({});
    CHECK(server.m_contextRetirement.isPending());
    CHECK(server.m_driver.get() == owner);
    server.m_contextRetry.reset();
    server.runBackgroundWork({});
    CHECK_FALSE(server.m_contextRetirement.isPending());
    CHECK(server.m_driver->completions.getCompletionEpoch() != epoch);
    CHECK(server.m_driver->getDocument(uri)->textMatches(original));
    auto* committed = server.m_driver.get();
    const auto beforeFirstModel = server.client.diagnosticPublications.size();
    lsp::RequestContext firstModel("first retired model", std::nullopt);
    bool bindingCancelled = false;
    firstModel.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == "before full-model publication") {
            bindingCancelled = true;
            firstModel.cancel();
        }
    });
    CHECK_THROWS_AS(server.runBackgroundWork(firstModel), lsp::RequestCancelled);
    REQUIRE(bindingCancelled);
    CHECK(server.m_driver.get() == committed);
    CHECK(server.m_driver->hasPendingDiagnostics());
    CHECK(server.client.diagnosticPublications.size() == beforeFirstModel);
    CHECK(server.m_driver->getDocument(uri)->textMatches(original));
    server.runBackgroundWork({});
    CHECK(server.client.diagnosticVersions.at(uri) == 4);
    CHECK(diagnosticObjects(server.client.getDiagnostics(uri)) == baselineDiagnostics);
    // A cancelled parse callback copied into an option bag must not poison future parses.
    changeWithoutDiagnostics(server, uri, 5, invalid);
    server.runBackgroundWork({});
    CHECK_FALSE(server.client.getDiagnostics(uri).empty());
    CHECK(server.client.diagnosticVersions.at(uri) == 5);
    // Even an endless stream of cancelled candidates cannot bypass the hard limit.
    const auto beforeHardLimit = server.m_driver->completions.getCompletionEpoch();
    server.m_contextRetry.defer(std::chrono::milliseconds(500),
                                server::MaintenanceRetry::Clock::now() + std::chrono::hours(1));
    server.m_contextBudget = 1;
    server.m_contextHardBudget = 1;
    changeWithoutDiagnostics(server, uri, 6, original);
    CHECK(server.m_contextRetirement.isPending());
    CHECK(server.m_driver->completions.getCompletionEpoch() == beforeHardLimit);
    // Hard pressure fences further namespace growth; semantic admission, rather
    // than text synchronization, completes the cancellable replacement.
    server.admitRetirementInputs({});
    CHECK_FALSE(server.m_contextRetirement.isPending());
    CHECK(server.m_driver->completions.getCompletionEpoch() != beforeHardLimit);
    CHECK(server.m_driver->getDocument(uri)->textMatches(original));
}
#endif

TEST_CASE("Cancelled configured syntax candidates retain edits and retry complete diagnostics",
          "[cooperative-parsing][diagnostic-cancellation]") {
    const bool inherited = GENERATE(false, true);
    namespace fs = std::filesystem;
    auto root = fs::canonical(fs::temp_directory_path()) /
                ("slang-syntax-cancel-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / ".slang");
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    Config config;
    config.build = "files.f";
    config.flags = "--single-unit --threads 1";
    if (inherited)
        config.flags = "--single-unit --threads 1 --libraries-inherit-macros";
    config.experimentalCooperativeAnalysis = true;
    config.experimentalDiagnosticDeltaPublishing = true;
    std::ofstream(root / ".slang/server.json") << rfl::json::write(config);
    std::ofstream(root / "files.f") << (inherited ? "top.sv\n-v library.sv\n" : "top.sv\n");
    std::ofstream(root / "library.sv") << "module library_cell; endmodule\n";
    std::string original = "module top; int value; initial begin value=1;\n";
    for (int i = 0; i < 600; ++i)
        original += "value=value+1;\n";
    original += "end endmodule\n";
    std::ofstream(root / "top.sv") << original;
    auto params = lsp::InitializeParams{
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "parse"}}}};
    ServerHarness server(params);
    const auto uri = URI::fromFile(root / "top.sv");
    server.m_driver->openDocument(uri, original, 1, true);
    server.m_driver->runPendingDiagnostics({});
    CHECK(server.m_driver->getDocument(uri)->requiresNativeReplay() == inherited);
    auto latest = original;
    latest.replace(latest.find("value=1"), 7, "value=missing_user_value");
    changeWithoutDiagnostics(server, uri, 2, latest);
    const auto publications = server.client.diagnosticPublications.size();
    lsp::RequestContext cancellation("background parsing", std::nullopt);
    unsigned tokenChecks = 0;
    cancellation.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == "during disposable syntax parsing" && ++tokenChecks == 2)
            cancellation.cancel();
    });
    CHECK_THROWS_AS(server.m_driver->runPendingDiagnostics(cancellation), lsp::RequestCancelled);
    CHECK(tokenChecks >= 2);
    CHECK(server.client.diagnosticPublications.size() == publications);
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    CHECK(server.m_driver->getDocument(uri)->textMatches(latest));
    server.m_driver->runPendingDiagnostics({});
    CHECK(server.client.diagnosticVersions.at(uri) == 2);
    const auto diagnostics = diagnosticObjects(server.client.getDiagnostics(uri));
    REQUIRE_FALSE(diagnostics.empty());
    std::ofstream(root / "top.sv") << latest;
    config.experimentalCooperativeAnalysis = false;
    std::ofstream(root / ".slang/server.json") << rfl::json::write(config);
    ServerHarness native(params);
    native.m_driver->openDocument(uri, latest, 2, true);
    native.m_driver->runPendingDiagnostics({});
    CHECK(diagnostics == diagnosticObjects(native.client.getDiagnostics(uri)));
    changeWithoutDiagnostics(server, uri, 3, original);
    server.m_driver->runPendingDiagnostics({});
    CHECK(server.client.diagnosticVersions.at(uri) == 3);
    for (const auto& diagnostic : server.client.getDiagnostics(uri))
        CHECK(diagnostic.message.find("missing_user_value") == std::string::npos);
}

TEST_CASE("Hard source pressure defers ranged text without growing the retiring namespace",
          "[cooperative-retirement][deferred-editor-admission]") {
    const auto cancelAt = GENERATE("after retirement inputs", "after retirement model",
                                   "before retirement commit");
    const auto finishVia = GENERATE("query", "save", "close", "reopen", "reload", "close-invalid");
    CAPTURE(cancelAt, finishVia);
    namespace fs = std::filesystem;
    auto root = fs::canonical(fs::temp_directory_path()) /
                ("slang-deferred-editor-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / ".slang");
    auto cleanup = slang::ScopeGuard([&] { fs::remove_all(root); });
    Config config;
    config.build = "files.f";
    config.flags = "--single-unit --threads 1";
    config.experimentalCooperativeAnalysis = true;
    config.experimentalUvmPrefixCache = true;
    std::ofstream(root / ".slang/server.json") << rfl::json::write(config);
    std::ofstream(root / "files.f") << "top.sv\n";
    const std::string original = "module top; int value; initial value=1; endmodule\n";
    std::ofstream(root / "top.sv") << original;
    struct Harness : ServerHarness {
        using ServerHarness::ServerHarness;
        using SlangServer::admitRetirementInputs;
        using SlangServer::m_contextBudget;
        using SlangServer::m_contextHardBudget;
        using SlangServer::m_contextRetirement;
        using SlangServer::maybeRetireParsedContext;
        using SlangServer::onBeforeMessage;
        using SlangServer::runBackgroundWork;
    };
    Harness server(lsp::InitializeParams{.workspaceFolders = {{lsp::WorkspaceFolder{
                                             .uri = URI::fromFile(root), .name = "pending"}}}});
    const auto uri = URI::fromFile(root / "top.sv");
    server.m_driver->openDocument(uri, original, 1, true);
    server.m_driver->runPendingDiagnostics({});
    const auto expectedDiagnostics = diagnosticObjects(server.client.getDiagnostics(uri));
    auto* owner = server.m_driver.get();
    server.m_contextBudget = server.m_contextHardBudget = 0;
    server.maybeRetireParsedContext();
    REQUIRE(server.m_contextRetirement.awaitsInputs());
    REQUIRE(server.m_driver.get() == owner);
    const auto bytes = owner->sm.getMemoryUsage() + owner->sm.getSourceLocationTableBytes();
    const auto entries = owner->sm.getSourceLocationEntryCount();
    const auto publications = server.client.diagnosticPublications.size();
    const auto digit = static_cast<unsigned>(original.find("=1") + 1);
    std::string latest = original;
    for (int version = 2; version <= 65; ++version) {
        const std::string value = version % 2 ? "2" : "3";
        server.SlangServer::onDocDidChange(
            {.textDocument = {.version = version, .uri = uri},
             .contentChanges = {lsp::TextDocumentContentChangePartial{
                 .range = {.start = {0, digit}, .end = {0, digit + 1}}, .text = value}}});
        latest[digit] = value[0];
    }
    CHECK(owner->editorText(uri) == latest + '\0');
    CHECK(owner->editorVersion(uri) == 65);
    CHECK(owner->getDocument(uri)->textMatches(original));
    CHECK(owner->sm.getMemoryUsage() + owner->sm.getSourceLocationTableBytes() == bytes);
    CHECK(owner->sm.getSourceLocationEntryCount() == entries);
    CHECK(owner->deferredEditorBytes() >= latest.size() + 1);
    CHECK(owner->deferredEditorBytes() < (latest.size() + 1) * 4);
    lsp::RequestContext cancellation("textDocument/hover", lsp::ID_t{999});
    bool reached = false;
    cancellation.setCheckpointObserverForTesting([&](std::string_view at) {
        if (at == cancelAt) {
            reached = true;
            cancellation.cancel();
        }
    });
    CHECK_THROWS_AS(server.admitRetirementInputs(cancellation), lsp::RequestCancelled);
    REQUIRE(reached);
    CHECK(server.m_driver.get() == owner);
    CHECK(server.m_contextRetirement.awaitsInputs());
    CHECK(owner->editorVersion(uri) == 65);
    CHECK(owner->editorText(uri) == latest + '\0');
    CHECK(server.client.diagnosticPublications.size() == publications);
    CHECK(owner->sm.getMemoryUsage() + owner->sm.getSourceLocationTableBytes() == bytes);
    CHECK_THROWS(owner->deferDocumentChanges(
        {.textDocument = {.version = 65, .uri = uri},
         .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = "bad"}}}));
    CHECK(owner->editorText(uri) == latest + '\0');
    int finalVersion = 65;
    if (std::string_view(finishVia) == "query") {
        server.onBeforeMessage(lsp::RequestContext("textDocument/hover", lsp::ID_t{1000}));
    }
    else if (std::string_view(finishVia) == "save") {
        server.SlangServer::onDocDidSave({.textDocument = {.uri = uri}});
        lsp::RequestContext indexing("textDocument/codeLens", lsp::ID_t{1002});
        bool indexingReached = false;
        indexing.setCheckpointObserverForTesting([&](std::string_view at) {
            if (at == "before deferred saved document indexing") {
                indexingReached = true;
                indexing.cancel();
            }
        });
        CHECK_THROWS_AS(server.onBeforeMessage(indexing), lsp::RequestCancelled);
        REQUIRE(indexingReached);
        CHECK_FALSE(server.m_contextRetirement.awaitsInputs());
        CHECK(server.m_driver->hasDeferredSaveIndexes());
        CHECK(server.m_driver->editorVersion(uri) == 65);
        CHECK(server.m_driver->getDocument(uri)->textMatches(latest));
    }
    else if (std::string_view(finishVia) == "close" ||
             std::string_view(finishVia) == "close-invalid") {
        if (std::string_view(finishVia) == "close-invalid")
            std::ofstream(root / "files.f") << "missing-input.sv\n";
        server.SlangServer::onDocDidClose({.textDocument = {.uri = uri}});
        CHECK_FALSE(server.m_driver->isDocumentOpen(uri));
        CHECK(server.m_driver->deferredEditorBytes() == 0);
        if (std::string_view(finishVia) == "close-invalid")
            std::ofstream(root / "files.f") << "top.sv\n";
        finalVersion = 66;
        server.SlangServer::onDocDidOpen({.textDocument = {
            .uri = uri, .languageId = "systemverilog", .version = finalVersion, .text = latest}});
    }
    else if (std::string_view(finishVia) == "reopen") {
        finalVersion = 66;
        server.SlangServer::onDocDidOpen({.textDocument = {
            .uri = uri, .languageId = "systemverilog", .version = finalVersion, .text = latest}});
    }
    else {
        server.setBuildFile((root / "files.f").string());
    }
    server.onBeforeMessage(lsp::RequestContext("textDocument/codeLens", lsp::ID_t{1001}));
    CHECK_FALSE(server.m_contextRetirement.awaitsInputs());
    CHECK(server.m_driver->editorVersion(uri) == finalVersion);
    CHECK(server.m_driver->getDocument(uri)->textMatches(latest));
    CHECK(server.m_driver->deferredEditorBytes() == 0);
    CHECK_FALSE(server.m_driver->hasDeferredSaveIndexes());
    server.runBackgroundWork({});
    CHECK(server.client.diagnosticVersions.at(uri) == finalVersion);
    CHECK(diagnosticObjects(server.client.getDiagnostics(uri)) == expectedDiagnostics);
}
