// SPDX-License-Identifier: MIT
#include "diagnostics/DiagnosticSnapshotCodec.h"
#include "diagnostics/DiagnosticWorker.h"
#include "utils/ServerHarness.h"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <rfl/json.hpp>

namespace {
namespace fs = std::filesystem;
struct FrozenWorkerFixture {
    fs::path root = fs::weakly_canonical(fs::temp_directory_path()) /
                    ("slang-frozen-worker-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::unique_ptr<ServerHarness> server;
    const std::string user;
    explicit FrozenWorkerFixture(std::string_view prefix = {}) :
        user(std::string(prefix) +
             "class item; lib_first::word_t value; shared_pkg::shared_t extra; "
             "int dimension[5-lib_second::WIDTH]; "
             "localparam int VALUE=`LIB_WIDTH; endclass\n") {
        fs::create_directories(root / ".slang");
        write("files.f", "first.sv\nsecond.sv\nowner.sv\n");
        write("shared.svh", "`ifndef COMMON_GUARD\n`define COMMON_GUARD\n"
                            "package shared_pkg; typedef int shared_t; endpackage\n`endif\n");
        write("first.sv", "`include \"shared.svh\"\n`define LIB_WIDTH 4\n"
                          "package lib_first; typedef logic [`LIB_WIDTH-1:0] word_t; "
                          "localparam int WIDTH=`CLI_CONST; endpackage\n");
        write("second.sv", "package lib_second; "
                           "localparam int WIDTH=lib_first::WIDTH; endpackage\n");
        write("owner.sv", "`include \"shared.svh\"\npackage app;\n"
                          "`include \"item.svh\"\nendpackage\n");
        write("item.svh", user);
        initialize();
    }
    ~FrozenWorkerFixture() {
        server.reset();
        fs::remove_all(root);
    }
    void write(const fs::path& file, std::string_view text) {
        std::ofstream out(root / file, std::ios::binary);
        REQUIRE(out.good());
        out << text;
    }
    void initialize(int cli = 3, std::optional<int> budget = {}, bool enabled = true,
                    bool modules = false, std::string_view extraFlags = {}) {
        server.reset();
        write(".slang/server.json",
              "{\"compilationFilelist\":\"files.f\",\"flags\":\"--single-unit --threads 1 "
              "-DCLI_CONST=" +
                  std::to_string(cli) + std::string(extraFlags) +
                  "\",\"experimentalUvmPrefixCache\":false,\"experimentalFrozenSources\":" +
                  (enabled ? "true" : "false") +
                  ",\"frozenSources\":{\"packages\":[\"lib_first\",\"lib_second\"]" +
                  (budget ? ",\"maxMiB\":" + std::to_string(*budget) : "") +
                  (modules ? ",\"modules\":[\"library_leaf\"]}}" : "}}"));
        server = std::make_unique<ServerHarness>(lsp::InitializeParams{
            .workspaceFolders = {
                {lsp::WorkspaceFolder{.uri = URI::fromFile(root), .name = "test"}}}});
        server->m_driver->openDocument(URI::fromFile(root / "item.svh"), user, 1, true);
    }
    server::ServerDriver::DiagnosticSnapshot snapshot() {
        auto value = server->m_driver->captureDiagnosticSnapshot({});
        REQUIRE(value);
        return std::move(*value);
    }
};
std::string rendered(const server::DiagnosticJobOutput& output) {
    return rfl::json::write<rfl::UnderlyingEnums>(output);
}
void replaceFile(server::diagnostic_snapshot::Input& input, std::string_view filename,
                 std::string text) {
    bool found = false;
    text.push_back('\0');
    for (auto& file : input.sources.files)
        if (fs::path(file.fullPath).filename() == filename) {
            file.bytes = text;
            found = true;
        }
    REQUIRE(found);
}
} // namespace

TEST_CASE("Generic diagnostic prefixes reuse multiple ordinary packages and current suffixes",
          "[frozen-worker][frozen-source-integration]") {
    FrozenWorkerFixture fixture;
    auto snapshot = fixture.snapshot();
    REQUIRE(snapshot.metadata.schema == 2);
    REQUIRE(snapshot.metadata.trees.size() == 1);
    const auto& hint = snapshot.metadata.trees[0].frozenPrefix;
    REQUIRE(hint);
    CHECK(hint->roots == 2);
    CHECK(hint->packages == std::vector<std::string>{"lib_first", "lib_second"});
    REQUIRE(snapshot.input->treeOptions[0].preprocessor);
    CHECK_FALSE(snapshot.input->treeOptions[0].preprocessor->captureUvmPrefix);
    auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
    auto native = server::executeDiagnosticJob(job);
    REQUIRE(native.documents.size() == 1);
    INFO(rendered(native));
    CHECK(native.documents[0].diagnostics.empty());
    server::DiagnosticJobSession worker;
    server::DiagnosticJobStatistics first, second;
    CHECK(rendered(worker.execute(job, {}, &first)) == rendered(native));
    CHECK(first.genericPrefixCaptureParses == 1);
    CHECK(first.genericPrefixSelectionChecks == 1);
    CHECK(first.retainedContextMeasurements == 1);
    CHECK(first.genericSuffixParses == 0);
    CHECK(first.prefixCaptureParses == 0);
    CHECK(first.reconstructedOptionSets == 1);
    CHECK(first.retainedGenericBytes > 0);
    CHECK_FALSE(hint->maxBytes);
    CHECK(rendered(worker.execute(job, {}, &second)) == rendered(native));
    CHECK(second.reusedGenericPrefixes == 1);
    CHECK(second.genericPrefixCaptureParses == 0);
    CHECK(second.genericSuffixParses == 1);
    CHECK(second.reconstructedOptionSets == 0);
    CHECK(second.generatedPreludeProofs == 0);
    CHECK(second.retainedContextMeasurements == 1);

    auto edited = *snapshot.input;
    replaceFile(edited, "item.svh", "class item; missing_type value; endclass\n");
    auto changed = server::encodeDiagnosticJob(snapshot.metadata, edited);
    server::DiagnosticJobStatistics suffixStats;
    auto result = worker.execute(changed, {}, &suffixStats);
    CHECK(rendered(result) == rendered(server::executeDiagnosticJob(changed)));
    CHECK(suffixStats.reusedGenericPrefixes == 1);
    CHECK(suffixStats.generatedPreludeProofs == 0);
    CHECK_FALSE(result.documents[0].diagnostics.empty());

    auto library = *snapshot.input;
    replaceFile(library, "first.sv",
                "`include \"shared.svh\"\n`define LIB_WIDTH 4\n"
                "package lib_first; localparam int WIDTH=`CLI_CONST; endpackage\n");
    changed = server::encodeDiagnosticJob(snapshot.metadata, library);
    server::DiagnosticJobStatistics libraryStats;
    result = worker.execute(changed, {}, &libraryStats);
    CHECK(rendered(result) == rendered(server::executeDiagnosticJob(changed)));
    CHECK(libraryStats.reusedGenericPrefixes == 0);
    CHECK(libraryStats.genericContextResets == 1);
    CHECK(libraryStats.genericPrefixCaptureParses == 1);
    CHECK_FALSE(result.documents[0].diagnostics.empty());

    fixture.initialize(7);
    auto options = fixture.snapshot();
    changed = server::encodeDiagnosticJob(options.metadata, *options.input);
    server::DiagnosticJobStatistics optionStats;
    const auto optionNative = server::executeDiagnosticJob(changed);
    REQUIRE(optionNative.documents.size() == 1);
    CHECK_FALSE(optionNative.documents[0].diagnostics.empty());
    CHECK(rendered(worker.execute(changed, {}, &optionStats)) == rendered(optionNative));
    CHECK(optionStats.genericContextResets == 1);
    CHECK(optionStats.reusedGenericPrefixes == 0);
    CHECK(optionStats.genericPrefixCaptureParses == 1);
    CHECK(optionStats.reconstructedOptionSets == 1);
    CHECK(optionStats.retainedContextMeasurements == 1);
    server::DiagnosticJobStatistics changedOptionsHit;
    CHECK(rendered(worker.execute(changed, {}, &changedOptionsHit)) == rendered(optionNative));
    CHECK(changedOptionsHit.reusedGenericPrefixes == 1);
    CHECK(changedOptionsHit.reconstructedOptionSets == 0);
    CHECK(changedOptionsHit.generatedPreludeProofs == 0);

    // A suffix root's sort key is part of the ordered context even when the
    // fixed roots and every file byte are unchanged.
    REQUIRE(options.metadata.trees[0].roots.size() > hint->roots);
    ++options.metadata.trees[0].roots.back().sortKey;
    auto changedSortKey = server::encodeDiagnosticJob(options.metadata, *options.input);
    server::DiagnosticJobStatistics sortMiss, sortHit;
    auto sortedNative = rendered(server::executeDiagnosticJob(changedSortKey));
    CHECK(rendered(worker.execute(changedSortKey, {}, &sortMiss)) == sortedNative);
    CHECK(sortMiss.genericContextResets == 1);
    CHECK(sortMiss.reusedGenericPrefixes == 0);
    CHECK(sortMiss.genericPrefixCaptureParses == 1);
    CHECK(rendered(worker.execute(changedSortKey, {}, &sortHit)) == sortedNative);
    CHECK(sortHit.reusedGenericPrefixes == 1);
}

TEST_CASE("Diagnostic workers preserve package semantics with editor tracking enabled",
          "[frozen-worker][diagnostic-only-tracking]") {
    FrozenWorkerFixture fixture;
    auto snapshot = fixture.snapshot();
    auto edited = *snapshot.input;
    REQUIRE(edited.options.compilation);
    constexpr auto tracking = static_cast<uint64_t>(
        slang::ast::CompilationFlags::TrackSubroutineBodyDependencies);
    edited.options.compilation->flags &= ~tracking;
    const std::string declarations =
        "function automatic int width(); return lib_first::WIDTH; endfunction\n"
        "class box #(int N = width());\n"
        "    logic [N-1:0] data;\n"
        "    function int value(); return int'(data); endfunction\n"
        "endclass\n";
    auto& target = snapshot.metadata.targets.at(0);
    server::DiagnosticJobSession worker;
    for (int version : {2, 3}) {
        target.version = version;
        replaceFile(edited, "item.svh", declarations + "class item; box#() item_box; " +
                                          (version == 2 ? "missing_type invalid;" : "int invalid;") +
                                          " endclass\n");
        auto native = server::executeDiagnosticJob(
            server::encodeDiagnosticJob(snapshot.metadata, edited));
        auto tracked = edited;
        tracked.options.compilation->flags |= tracking;
        server::DiagnosticJobStatistics stats;
        auto output = worker.execute(server::encodeDiagnosticJob(snapshot.metadata, tracked), {},
                                     &stats);
        REQUIRE(native.documents.size() == 1);
        CHECK(native.documents.front().version == version);
        CHECK((rendered(native).find("missing_type") != std::string::npos) == (version == 2));
        CHECK(rendered(output) == rendered(native));
        CHECK(stats.reusedGenericPrefixes == (version == 3 ? 1 : 0));
    }
}

TEST_CASE("Unlimited worker retention can report storage after unmeasured jobs",
          "[frozen-worker]") {
    FrozenWorkerFixture fixture;
    auto snapshot = fixture.snapshot();
    const auto initial = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
    const auto expected = rendered(server::executeDiagnosticJob(initial));
    server::DiagnosticJobSession worker;
    CHECK(rendered(worker.execute(initial)) == expected);
    CHECK(rendered(worker.execute(initial)) == expected);

    auto rejected = snapshot.metadata;
    auto& hint = rejected.trees[0].frozenPrefix;
    REQUIRE(hint);
    CHECK_FALSE(hint->maxBytes);
    hint->nativeOnly = true;
    hint->suffixMacroDecline = true;
    auto edited = *snapshot.input;
    replaceFile(edited, "item.svh", "`undef LIB_WIDTH\n`define LIB_WIDTH 9\n" + fixture.user);
    const auto native = server::encodeDiagnosticJob(rejected, edited);
    server::DiagnosticJobStatistics refusal, repair;
    CHECK(rendered(worker.execute(native, {}, &refusal)) ==
          rendered(server::executeDiagnosticJob(native)));
    CHECK(refusal.parsedTrees == 0);
    CHECK(refusal.genericSuffixParses == 1);
    CHECK(refusal.retainedContextMeasurements == 1);
    CHECK(refusal.retainedGenericBytes > 0);
    CHECK(rendered(worker.execute(initial, {}, &repair)) == expected);
    CHECK(repair.reusedGenericPrefixes == 1);
    CHECK(repair.retainedContextMeasurements == 1);
    CHECK(repair.retainedGenericBytes > 0);
}

TEST_CASE("Diagnostic workers recheck directive-bearing command-line defines",
          "[frozen-worker][frozen-source-integration]") {
    FrozenWorkerFixture fixture;
    fixture.initialize(3, {}, true, false, " -DCLI_REF=`CLI_CONST");
    auto snapshot = fixture.snapshot();
    auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
    auto native = server::executeDiagnosticJob(job);
    server::DiagnosticJobSession worker;
    worker.execute(job);
    for (int edit = 0; edit < 2; ++edit) {
        server::DiagnosticJobStatistics statistics;
        CHECK(rendered(worker.execute(job, {}, &statistics)) == rendered(native));
        CHECK(statistics.reusedGenericPrefixes == 1);
        CHECK(statistics.generatedPreludeProofs == 1);
    }
}

TEST_CASE("Generic diagnostic decline keeps a completed native suffix and can recover",
          "[frozen-worker][frozen-source-integration]") {
    FrozenWorkerFixture fixture;
    auto snapshot = fixture.snapshot();
    auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
    server::DiagnosticJobSession worker;
    worker.execute(job);
    size_t expectedSelectionChecks = 0;
    size_t expectedOptionRebuilds = 1;
    bool keepAfterRefusal = false;

    SECTION("source overrides a prefix macro") {
        auto input = *snapshot.input;
        replaceFile(input, "item.svh", "`undef LIB_WIDTH\n`define LIB_WIDTH 9\n" + fixture.user);
        job = server::encodeDiagnosticJob(snapshot.metadata, input);
        expectedOptionRebuilds = 0;
        keepAfterRefusal = true;
    }
    SECTION("source directly redefines a prefix macro") {
        auto input = *snapshot.input;
        replaceFile(input, "item.svh", "`define LIB_WIDTH 9\n" + fixture.user);
        job = server::encodeDiagnosticJob(snapshot.metadata, input);
        expectedOptionRebuilds = 0;
        keepAfterRefusal = true;
    }
    SECTION("selection hint names an absent declaration") {
        snapshot.metadata.trees[0].frozenPrefix->packages = {"not_a_package"};
        job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
        expectedSelectionChecks = 1;
    }
    SECTION("keyword stack effects cannot be replayed") {
        auto input = *snapshot.input;
        replaceFile(input, "first.sv",
                    "`begin_keywords \"1800-2017\"\n`include \"shared.svh\"\n`define LIB_WIDTH 4\n"
                    "package lib_first; typedef int word_t; localparam int WIDTH=3; endpackage\n");
        job = server::encodeDiagnosticJob(snapshot.metadata, input);
    }

    SECTION("prefix parser recovery uses fresh native state") {
        auto input = *snapshot.input;
        replaceFile(input, "first.sv",
                    "`include \"shared.svh\"\n`define LIB_WIDTH 4\n"
                    "package lib_first; typedef int word_t; localparam int WIDTH=; endpackage\n");
        job = server::encodeDiagnosticJob(snapshot.metadata, input);
    }

    server::DiagnosticJobStatistics declined;
    int semanticPasses = 0;
    CHECK(rendered(worker.execute(job, [&] { ++semanticPasses; }, &declined)) ==
          rendered(server::executeDiagnosticJob(job)));
    CHECK(declined.decodedJobs == 1);
    CHECK(declined.reconstructedOptionSets == expectedOptionRebuilds);
    CHECK(declined.genericPrefixSelectionChecks == expectedSelectionChecks);
    CHECK(semanticPasses == 1);
    CHECK(declined.genericDeclines >= 1);
    CHECK(declined.reusedGenericPrefixes == 0);
    CHECK(declined.genericSuffixParses == (keepAfterRefusal ? 1 : 0));
    CHECK(declined.parsedTrees == (keepAfterRefusal ? 0 : 1));
    CHECK((declined.retainedGenericBytes > 0) == keepAfterRefusal);
    CHECK(declined.sharedNativeSourceBytes == 0);
    auto good = fixture.snapshot();
    auto repaired = server::encodeDiagnosticJob(good.metadata, *good.input);
    server::DiagnosticJobStatistics restored, hit;
    CHECK(rendered(worker.execute(repaired, {}, &restored)) ==
          rendered(server::executeDiagnosticJob(repaired)));
    CHECK(restored.genericPrefixCaptureParses == (keepAfterRefusal ? 0 : 1));
    CHECK(restored.reusedGenericPrefixes == (keepAfterRefusal ? 1 : 0));
    CHECK(restored.genericSuffixParses == (keepAfterRefusal ? 1 : 0));
    worker.execute(repaired, {}, &hit);
    CHECK(hit.reusedGenericPrefixes == 1);
    if (keepAfterRefusal) {
        worker.execute(job);
        auto changed = *good.input;
        replaceFile(changed, "first.sv",
                    "`include \"shared.svh\"\n`define LIB_WIDTH 6\n"
                    "package lib_first; typedef logic [`LIB_WIDTH-1:0] word_t; "
                    "localparam int WIDTH=6; endpackage\n");
        auto updated = server::encodeDiagnosticJob(good.metadata, changed);
        server::DiagnosticJobStatistics rechecked;
        CHECK(rendered(worker.execute(updated, {}, &rechecked)) ==
              rendered(server::executeDiagnosticJob(updated)));
        CHECK(rechecked.reusedGenericPrefixes == 0);
        CHECK(rechecked.genericPrefixCaptureParses == 1);
    }
}

TEST_CASE("Native diagnostic retry routes shared parse errors by include occurrence",
          "[frozen-worker][diagnostic-parse-routing]") {
    FrozenWorkerFixture fixture;
    fixture.write("owner.sv", "`include \"shared.svh\"\npackage app;\n"
                              "`include \"item.svh\"\n`include \"other.svh\"\nendpackage\n");
    const std::string other = "class other; int value; endclass\n";
    fixture.write("other.svh", other);
    fixture.initialize();
    const auto itemUri = URI::fromFile(fixture.root / "item.svh");
    const auto otherUri = URI::fromFile(fixture.root / "other.svh");
    fixture.server->m_driver->openDocument(otherUri, other, 7, true);
    auto snapshot = fixture.snapshot();
    REQUIRE(snapshot.metadata.targets.size() == 2);
    REQUIRE(snapshot.metadata.trees.size() == 1);
    REQUIRE(snapshot.metadata.trees[0].frozenPrefix);
    for (const auto& target : snapshot.metadata.targets)
        REQUIRE(target.bufferOrdinal != 0);

    server::DiagnosticJobSession worker;
    worker.execute(server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input));
    auto input = *snapshot.input;
    replaceFile(input, "item.svh",
                "`undef LIB_WIDTH\n`define LIB_WIDTH 9\n`first_unknown_directive\n" + fixture.user);
    replaceFile(input, "other.svh", "`second_unknown_directive\n" + other);
    auto document = [](const auto& output, const URI& uri) {
        auto found = std::ranges::find(output.documents, uri,
                                       &server::RenderedDiagnosticDocument::uri);
        REQUIRE(found != output.documents.end());
        return *found;
    };
    server::DiagnosticJobStatistics declined, direct;
    const auto job = server::encodeDiagnosticJob(snapshot.metadata, input);
    const auto actual = worker.execute(job, {}, &declined);
    CHECK(declined.genericDeclines == 1);
    CHECK(declined.genericSuffixParses == 1);
    CHECK(declined.parsedTrees == 0);
    CHECK(rendered(actual) == rendered(server::executeDiagnosticJob(job, {}, &direct)));
    CHECK(declined.parseDiagnosticsVisited == 2);
    CHECK(direct.parseDiagnosticsVisited == 2);
    for (const auto& target : snapshot.metadata.targets) {
        auto single = snapshot.metadata;
        single.targets = {target};
        server::DiagnosticJobStatistics independent;
        const auto expected = server::executeDiagnosticJob(
            server::encodeDiagnosticJob(single, input), {}, &independent);
        const auto observed = document(actual, target.uri);
        CHECK(observed.version == (target.uri == itemUri ? 1 : 7));
        REQUIRE(observed.diagnostics.size() == 1);
        CHECK(observed.diagnostics.front().message.find(
                  target.uri == itemUri ? "first_unknown_directive" : "second_unknown_directive") !=
              std::string::npos);
        CHECK(independent.parseDiagnosticsVisited == 2);
        CHECK(independent.fileIndexesSkipped == 1);
        CHECK(independent.semanticBufferValidations == 0);
        CHECK(independent.semanticDiagnosticReuses == 0);
        CHECK(rfl::json::write<rfl::UnderlyingEnums>(observed) ==
              rfl::json::write<rfl::UnderlyingEnums>(document(expected, target.uri)));
    }

    const auto ownerUri = URI::fromFile(fixture.root / "owner.sv");
    auto mixed = snapshot.metadata;
    auto owner = mixed.targets.front();
    owner.uri = ownerUri;
    owner.version = 9;
    owner.bufferOrdinal = 0;
    mixed.targets.push_back(owner);
    replaceFile(input, "owner.sv", "`include \"shared.svh\"\npackage app;\n"
                                   "`include \"item.svh\"\n`include \"other.svh\"\n"
                                   "`owner_unknown_directive\nendpackage\n");
    server::DiagnosticJobStatistics mixedStats;
    const auto mixedJob = server::encodeDiagnosticJob(mixed, input);
    const auto combined = worker.execute(mixedJob, {}, &mixedStats);
    CHECK(rendered(combined) == rendered(server::executeDiagnosticJob(mixedJob)));
    CHECK(mixedStats.parseDiagnosticsVisited == 3);
    CHECK(mixedStats.shallowCompilationBuilds == 1);
    CHECK(mixedStats.shallowCompilationReuses == 2);
    CHECK(mixedStats.fileIndexesSkipped == 3);
    CHECK(mixedStats.semanticBufferValidations == 0);
    CHECK(mixedStats.semanticDiagnosticReuses == 2);
    const auto ownerDocument = document(combined, ownerUri);
    CHECK(ownerDocument.version == 9);
    REQUIRE(ownerDocument.diagnostics.size() == 1);
    CHECK(ownerDocument.diagnostics.front().message.find("owner_unknown_directive") !=
          std::string::npos);
    for (const auto& uri : {itemUri, otherUri}) {
        CHECK(rfl::json::write<rfl::UnderlyingEnums>(document(combined, uri)) ==
              rfl::json::write<rfl::UnderlyingEnums>(document(actual, uri)));
    }

    auto semanticInput = input;
    replaceFile(semanticInput, "other.svh", "class other; missing_semantic_type value; endclass\n"
                "`ifdef NEVER_DEFINED\nint inactive_member;\n`endif\n");
    auto onlyOther = mixed;
    auto target = std::ranges::find(mixed.targets, otherUri, &server::DiagnosticTargetInput::uri);
    REQUIRE(target != mixed.targets.end());
    onlyOther.targets = {*target};
    const auto semantic = server::executeDiagnosticJob(server::encodeDiagnosticJob(mixed, semanticInput));
    const auto independent = server::executeDiagnosticJob(
        server::encodeDiagnosticJob(onlyOther, semanticInput));
    const auto semanticDocument = document(semantic, otherUri);
    REQUIRE(semanticDocument.diagnostics.size() == 1);
    CHECK(semanticDocument.diagnostics.front().message.find("missing_semantic_type") !=
          std::string::npos);
    CHECK(rfl::json::write<rfl::UnderlyingEnums>(semanticDocument) ==
          rfl::json::write<rfl::UnderlyingEnums>(document(independent, otherUri)));
    auto inactive = [&](const auto& output) {
        auto found = std::ranges::find(output.inactiveRegions, otherUri,
                                       &server::RenderedInactiveRegions::uri);
        REQUIRE(found != output.inactiveRegions.end());
        REQUIRE_FALSE(found->regions.empty());
        return rfl::json::write<rfl::UnderlyingEnums>(*found);
    };
    CHECK(inactive(semantic) == inactive(independent));

    // Binding options are part of the owner identity even in this package-only source set.
    mixed.targets.back().packageOnly = !mixed.targets.front().packageOnly;
    server::DiagnosticJobStatistics differentMode;
    const auto separate = server::executeDiagnosticJob(server::encodeDiagnosticJob(mixed, input),
                                                       {}, &differentMode);
    CHECK(differentMode.shallowCompilationBuilds == 2);
    CHECK(differentMode.shallowCompilationReuses == 1);
    CHECK(differentMode.fileIndexesSkipped == 3);
    CHECK(differentMode.semanticBufferValidations == 0);
    CHECK(differentMode.semanticDiagnosticReuses == 1);
    CHECK(rendered(separate) == rendered(combined));

    // A package exploration target can still have an RTL declaration in its
    // input unit. Such definitions retain the per-file elaboration path.
    for (auto& target : mixed.targets)
        target.packageOnly = true;
    replaceFile(input, "owner.sv", "`include \"shared.svh\"\npackage app;\n"
                                   "`include \"item.svh\"\n`include \"other.svh\"\n"
                                   "endpackage\nmodule rtl; endmodule\n");
    server::DiagnosticJobStatistics withRtl;
    server::executeDiagnosticJob(server::encodeDiagnosticJob(mixed, input), {}, &withRtl);
    CHECK(withRtl.fileIndexesSkipped == 0);
    CHECK(withRtl.shallowCompilationBuilds == 3);
}

TEST_CASE("Generic diagnostic workers resume persistent prefix directives",
          "[frozen-worker][prefix-directives]") {
    FrozenWorkerFixture fixture;
    auto snapshot = fixture.snapshot();
    auto input = *snapshot.input;
    replaceFile(input, "second.sv",
        "package lib_second; localparam int WIDTH=lib_first::WIDTH; endpackage\n"
        "`timescale 1ns/1ps\n`default_nettype none\n`unconnected_drive pull1\n`celldefine\n");
    replaceFile(input, "owner.sv",
        "module inherited; assign implicit_net = 1'b0; endmodule\n"
        "`resetall\n`include \"shared.svh\"\npackage app;\n"
        "`include \"item.svh\"\nendpackage\n");
    auto job = server::encodeDiagnosticJob(snapshot.metadata, input);
    const auto expected = rendered(server::executeDiagnosticJob(job));
    server::DiagnosticJobSession worker;
    server::DiagnosticJobStatistics capture, hit;
    CHECK(rendered(worker.execute(job, {}, &capture)) == expected);
    CHECK(capture.genericPrefixCaptureParses == 1);
    CHECK(capture.genericDeclines == 0);
    CHECK(rendered(worker.execute(job, {}, &hit)) == expected);
    CHECK(hit.reusedGenericPrefixes == 1);
    CHECK(hit.genericDeclines == 0);
}

TEST_CASE("Generic worker hints are gated, validated and independently budgeted",
          "[frozen-worker][frozen-source-integration]") {
    FrozenWorkerFixture fixture;
    SECTION("feature off") {
        fixture.initialize(3, 64, false);
        auto snapshot = fixture.snapshot();
        CHECK_FALSE(snapshot.metadata.trees[0].frozenPrefix);
    }
    SECTION("zero budget") {
        fixture.initialize(3, 0);
        auto snapshot = fixture.snapshot();
        CHECK_FALSE(snapshot.metadata.trees[0].frozenPrefix);
    }
    SECTION("explicit budget still constrains the worker") {
        fixture.initialize(3, 64);
        auto snapshot = fixture.snapshot();
        const auto& hint = snapshot.metadata.trees[0].frozenPrefix;
        REQUIRE(hint);
        REQUIRE(hint->maxBytes == 64 * 1024 * 1024);
        auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
        server::DiagnosticJobSession worker;
        server::DiagnosticJobStatistics stats;
        CHECK(rendered(worker.execute(job, {}, &stats)) ==
              rendered(server::executeDiagnosticJob(job)));
        CHECK(stats.retainedGenericBytes > 0);
        CHECK(stats.retainedGenericBytes <= *hint->maxBytes);
        CHECK(stats.retainedContextMeasurements == 1);
        server::DiagnosticJobStatistics resumed;
        CHECK(rendered(worker.execute(job, {}, &resumed)) ==
              rendered(server::executeDiagnosticJob(job)));
        CHECK(resumed.reusedGenericPrefixes == 1);
        CHECK(resumed.retainedContextMeasurements == 1);
        CHECK(resumed.reconstructedOptionSets == 0);
        CHECK(resumed.retainedGenericBytes > 0);
        CHECK(resumed.retainedGenericBytes <= *hint->maxBytes);
    }
    SECTION("no retention fits a tiny budget") {
        auto snapshot = fixture.snapshot();
        snapshot.metadata.trees[0].frozenPrefix->maxBytes = 1;
        auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
        server::DiagnosticJobSession worker;
        server::DiagnosticJobStatistics stats;
        auto native = server::executeDiagnosticJob(job);
        for (int n = 0; n < 2; ++n)
            CHECK(rendered(worker.execute(job, {}, &stats)) == rendered(native));
        CHECK(stats.genericDeclines == 2);
        CHECK(stats.reusedGenericPrefixes == 0);
        CHECK(stats.retainedGenericBytes == 0);
    }
    SECTION("malformed root count is rejected before parsing") {
        auto snapshot = fixture.snapshot();
        snapshot.metadata.trees[0].frozenPrefix->roots = 1000;
        auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
        server::DiagnosticJobSession worker;
        CHECK_THROWS(worker.execute(job));
        CHECK_THROWS(server::executeDiagnosticJob(job));
    }
    SECTION("old private job schema is rejected explicitly") {
        auto snapshot = fixture.snapshot();
        snapshot.metadata.schema = 1;
        auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
        server::DiagnosticJobSession worker;
        CHECK_THROWS(worker.execute(job));
        CHECK_THROWS(server::executeDiagnosticJob(job));
    }
    SECTION("owner verification and decoding share the same metadata") {
        auto snapshot = fixture.snapshot();
        snapshot.metadata.parentPid = 4321;
        auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
        server::DiagnosticJobSession worker;
        server::DiagnosticJobStatistics stats;
        bool semantic = false;
        CHECK_THROWS_WITH(worker.execute(job, [&] { semantic = true; }, &stats, 1234),
                          "diagnostic job owner differs from worker parent");
        CHECK(stats.decodedJobs == 0);
        CHECK_FALSE(semantic);
        auto expected = server::executeDiagnosticJob(job);
        CHECK(rendered(worker.execute(job, {}, &stats, 4321)) == rendered(expected));
        CHECK(stats.decodedJobs == 1);
    }
    SECTION("source generation growth releases a context before exceeding retention") {
        auto snapshot = fixture.snapshot();
        auto seed = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
        server::DiagnosticJobSession probe;
        server::DiagnosticJobStatistics baseline;
        probe.execute(seed, {}, &baseline);
        REQUIRE(baseline.retainedGenericBytes > 0);
        auto budget = baseline.retainedGenericBytes + 4096;
        snapshot.metadata.trees[0].frozenPrefix->maxBytes = budget;
        server::DiagnosticJobSession worker;
        server::DiagnosticJobStatistics stats;
        bool releasedAfterReuse = false;
        for (int n = 0; n < 96; ++n) {
            auto input = *snapshot.input;
            replaceFile(input, "item.svh", fixture.user + "// edit " + std::to_string(n) + "\n");
            auto job = server::encodeDiagnosticJob(snapshot.metadata, input);
            auto resumes = stats.reusedGenericPrefixes;
            auto declines = stats.genericDeclines;
            CHECK(rendered(worker.execute(job, {}, &stats)) ==
                  rendered(server::executeDiagnosticJob(job)));
            CHECK(stats.retainedGenericBytes <= budget);
            releasedAfterReuse |= stats.reusedGenericPrefixes == resumes + 1 &&
                                  stats.genericDeclines == declines &&
                                  stats.retainedGenericBytes == 0;
        }
        CHECK(stats.reusedGenericPrefixes > 0);
        CHECK(stats.genericContextResets > 0);
        CHECK(releasedAfterReuse);
    }
}

TEST_CASE("The first diagnostic snapshot declines an active suffix undef of a fixed macro",
          "[frozen-worker][frozen-source-integration]") {
    std::string prefix;
    bool expectNative = false;
    SECTION("the included target undefines a fixed macro") {
        prefix = "`undef LIB_WIDTH\n`define LIB_WIDTH 9\n";
        expectNative = true;
    }
    SECTION("an inactive directive preserves the fixed definition") {
        prefix = "`ifdef NOT_DEFINED\n`undef LIB_WIDTH\n`endif\n";
    }
    SECTION("a comment is not an active directive") {
        prefix = "// `undef LIB_WIDTH\n";
    }
    SECTION("a suffix macro is not a fixed definition") {
        prefix = "`define SUFFIX_ONLY 1\n`undef SUFFIX_ONLY\n";
    }
    FrozenWorkerFixture fixture(prefix);
    auto snapshot = fixture.snapshot();
    REQUIRE(snapshot.metadata.trees.size() == 1);
    REQUIRE(snapshot.metadata.trees[0].frozenPrefix);
    CHECK(snapshot.metadata.trees[0].frozenPrefix->nativeOnly == expectNative);
    CHECK(snapshot.metadata.trees[0].frozenPrefix->suffixMacroDecline == expectNative);
    const auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
    server::DiagnosticJobSession worker;
    server::DiagnosticJobStatistics stats;
    CHECK(rendered(worker.execute(job, {}, &stats)) == rendered(server::executeDiagnosticJob(job)));
    CHECK(stats.genericDeclines == 0);
    CHECK(stats.parsedTrees == (expectNative ? 1 : 0));
    CHECK(stats.genericPrefixCaptureParses == (expectNative ? 0 : 1));
    CHECK(stats.genericSuffixParses == 0);
}

TEST_CASE("Cold diagnostic capture declines reuse on its one complete native tree",
          "[frozen-worker]") {
    FrozenWorkerFixture fixture;
    fixture.write("second.sv",
                  "package lib_second; localparam int WIDTH=lib_first::WIDTH; endpackage\n"
                  "`define TRAILING_MACRO 7\n");
    fixture.initialize();
    auto snapshot = fixture.snapshot();
    REQUIRE(snapshot.metadata.trees[0].frozenPrefix);
    REQUIRE_FALSE(snapshot.metadata.trees[0].frozenPrefix->nativeOnly);
    auto edited = *snapshot.input;
    replaceFile(edited, "item.svh", "`undef TRAILING_MACRO\n" + fixture.user);
    const auto rejected = server::encodeDiagnosticJob(snapshot.metadata, edited);
    server::DiagnosticJobSession worker;
    server::DiagnosticJobStatistics refused, repaired, reused;
    CHECK(rendered(worker.execute(rejected, {}, &refused)) ==
          rendered(server::executeDiagnosticJob(rejected)));
    CHECK(refused.genericPrefixCaptureParses == 1);
    CHECK(refused.genericSuffixParses == 0);
    CHECK(refused.parsedTrees == 1);
    CHECK(refused.genericDeclines == 1);
    CHECK(refused.retainedGenericBytes == 0);

    const auto clean = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
    const auto expected = rendered(server::executeDiagnosticJob(clean));
    CHECK(rendered(worker.execute(clean, {}, &repaired)) == expected);
    CHECK(repaired.genericPrefixCaptureParses == 1);
    CHECK(repaired.genericSuffixParses == 0);
    CHECK(repaired.genericDeclines == 0);
    CHECK(repaired.retainedGenericBytes > 0);
    CHECK(rendered(worker.execute(clean, {}, &reused)) == expected);
    CHECK(reused.reusedGenericPrefixes == 1);
    CHECK(reused.genericSuffixParses == 1);
}

TEST_CASE("A parent's macro decline keeps exact native suffix replay after a prefix proof",
          "[frozen-worker][frozen-source-integration]") {
    bool keepDuringNative = true;
    bool changeFixed = false;
    bool changeHistoricalMacro = false;
    SECTION("repair reuses the previous fixed inputs") {}
    SECTION("changed fixed bytes refuse the retained prefix") {
        changeFixed = true;
    }
    SECTION("other native-only reasons still release the prefix") {
        keepDuringNative = false;
    }
    SECTION("changed historical macro bytes refuse the old generated owner") {
        changeHistoricalMacro = true;
    }
    FrozenWorkerFixture fixture;
    fixture.initialize(3, 64);
    const auto uri = URI::fromFile(fixture.root / "item.svh");
    auto change = [&](int version, const std::string& text) {
        fixture.server->SlangServer::onDocDidChange(
            {.textDocument = {.version = version, .uri = uri},
             .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text}}});
    };
    server::DiagnosticJobSession worker;
    auto initial = fixture.snapshot();
    REQUIRE(initial.metadata.trees[0].frozenPrefix);
    CHECK_FALSE(initial.metadata.trees[0].frozenPrefix->nativeOnly);
    server::DiagnosticJobStatistics captured;
    worker.execute(server::encodeDiagnosticJob(initial.metadata, *initial.input), {}, &captured);
    REQUIRE(captured.retainedGenericBytes > 0);

    for (int version : {2, 3}) {
        change(version, "`undef LIB_WIDTH\n`define LIB_WIDTH 9\n" + fixture.user + "// version " +
                            std::to_string(version));
        auto rejected = fixture.snapshot();
        REQUIRE(rejected.metadata.trees[0].frozenPrefix);
        CHECK(rejected.metadata.trees[0].frozenPrefix->nativeOnly);
        CHECK(rejected.metadata.trees[0].frozenPrefix->suffixMacroDecline);
        if (!keepDuringNative)
            rejected.metadata.trees[0].frozenPrefix->suffixMacroDecline = false;
        auto job = server::encodeDiagnosticJob(rejected.metadata, *rejected.input);
        server::DiagnosticJobStatistics stats;
        CHECK(rendered(worker.execute(job, {}, &stats)) ==
              rendered(server::executeDiagnosticJob(job)));
        CHECK(stats.genericPrefixCaptureParses == 0);
        CHECK(stats.reusedGenericPrefixes == 0);
        CHECK(stats.parsedTrees == (keepDuringNative ? 0 : 1));
        CHECK(stats.genericSuffixParses == (keepDuringNative ? 1 : 0));
        if (keepDuringNative) {
            CHECK(stats.retainedGenericBytes >= captured.retainedGenericBytes);
            CHECK(stats.retainedGenericBytes <= 64 * 1024 * 1024);
        }
        else {
            CHECK(stats.retainedGenericBytes == 0);
        }
        CHECK(stats.sharedNativeSourceBytes == 0);
        CHECK(stats.alreadyCertifiedNativeSourceBytes == 0);
        CHECK(stats.retainedContextMeasurements == (keepDuringNative ? 1 : 0));
    }
    change(4, fixture.user);
    auto repaired = fixture.snapshot();
    REQUIRE(repaired.metadata.trees[0].frozenPrefix);
    CHECK_FALSE(repaired.metadata.trees[0].frozenPrefix->nativeOnly);
    REQUIRE(initial.metadata.trees[0].predefines.size() == 1);
    REQUIRE(repaired.metadata.trees[0].predefines.size() == 1);
    const auto& initialMacro =
        initial.input->sources.files.at(initial.metadata.trees[0].predefines.front() - 1);
    const auto& repairedMacro =
        repaired.input->sources.files.at(repaired.metadata.trees[0].predefines.front() - 1);
    CHECK(initialMacro.fullPath != repairedMacro.fullPath);
    CHECK(initialMacro.bytes == repairedMacro.bytes);
    auto input = *repaired.input;
    if (changeHistoricalMacro) {
        auto historical = std::ranges::find(input.sources.files, initialMacro.fullPath,
                                             &slang::SourceManager::SourceSnapshot::File::fullPath);
        REQUIRE(historical != input.sources.files.end());
        historical->bytes = "`define CLI_CONST 9\n";
        historical->bytes.push_back('\0');
    }
    if (changeFixed) {
        replaceFile(input, "first.sv", "`include \"shared.svh\"\n`define LIB_WIDTH 7\n"
                    "package lib_first; typedef logic [`LIB_WIDTH-1:0] word_t; "
                    "localparam int WIDTH=`CLI_CONST; endpackage\n");
    }
    auto job = server::encodeDiagnosticJob(repaired.metadata, input);
    server::DiagnosticJobStatistics prepared, reused;
    CHECK(rendered(worker.execute(job, {}, &prepared)) ==
          rendered(server::executeDiagnosticJob(job)));
    const bool expectReuse = keepDuringNative && !changeFixed && !changeHistoricalMacro;
    CHECK(prepared.genericPrefixCaptureParses == (expectReuse ? 0 : 1));
    CHECK(prepared.reusedGenericPrefixes == (expectReuse ? 1 : 0));
    worker.execute(job, {}, &reused);
    CHECK(reused.reusedGenericPrefixes == 1);
}

TEST_CASE("Diagnostic workers reuse selected module definitions",
          "[frozen-worker][frozen-module]") {
    FrozenWorkerFixture fixture;
    fixture.write("second.sv",
                  "package lib_second; localparam int WIDTH=lib_first::WIDTH; endpackage\n"
                  "module library_leaf; logic[lib_first::WIDTH-1:0] word; endmodule\n");
    fixture.initialize(3, 64, true, true);
    auto snapshot = fixture.snapshot();
    REQUIRE(snapshot.metadata.trees[0].frozenPrefix);
    auto& hint = *snapshot.metadata.trees[0].frozenPrefix;
    CHECK(hint.modules == std::vector<std::string>{"library_leaf"});
    hint.packages.clear(); // Prove module-only eligibility, not a package-enabled false positive.
    auto job = server::encodeDiagnosticJob(snapshot.metadata, *snapshot.input);
    server::DiagnosticJobSession worker;
    server::DiagnosticJobStatistics first, second;
    auto native = rendered(server::executeDiagnosticJob(job));
    CHECK(rendered(worker.execute(job, {}, &first)) == native);
    CHECK(first.genericPrefixCaptureParses == 1);
    CHECK(rendered(worker.execute(job, {}, &second)) == native);
    CHECK(second.reusedGenericPrefixes == 1);
}
