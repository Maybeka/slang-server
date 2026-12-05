// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "utils/GoldenTest.h"
#include "utils/ServerHarness.h"
#include "document/ShallowAnalysis.h"
#include <catch2/generators/catch_generators.hpp>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "slang/ast/ASTDiagMap.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/types/TypePrinter.h"
#include "slang/diagnostics/AnalysisDiags.h"
#include "slang/diagnostics/CompilationDiags.h"
#include "slang/diagnostics/ExpressionsDiags.h"
#include "slang/diagnostics/GeneralDiags.h"
#include "slang/diagnostics/LookupDiags.h"
#include "slang/diagnostics/SysFuncsDiags.h"

TEST_CASE("SingleFileDiag") {
    ServerHarness server;

    JsonGoldenTest golden;
    auto doc = server.openFile("blargh.sv", R"(
module top;
    localparam int x = 5;
    // trigger a warning that has a code
    localparam bit y = x;
    blargh
endmodule
)");

    golden.record(doc.getDiagnostics());
}

TEST_CASE("IncludedFileDiag") {
    ServerHarness server;

    JsonGoldenTest golden;
    auto header = server.openFile("blargh.svh", "`define BLARGH(foo) foo\n");
    auto doc = server.openFile("blargh.sv", R"(
`include "blargh.svh"
module top;
    `BLARGH(blargh)
    `BLARGH(blargh2)
endmodule
)");

    golden.record(doc.getDiagnostics());
}

TEST_CASE("Diagnostic code details survive repeated reports and severity changes",
          "[diagnostic-delta]") {
    slang::SourceManager sources;
    ClientHarness client;
    auto diagnostics = std::make_shared<server::ServerDiagClient>(sources, client);
    diagnostics->disableDestructorPublication();
    const auto buffer = sources.assignText("/tmp/slang-warning-details.sv", "first second\n");
    const auto uri = URI::fromFile(sources.getFullPath(buffer.id));
    slang::DiagnosticEngine engine(sources);
    engine.addClient(diagnostics);
    const auto code = slang::diag::UnusedVariable;
    auto update = diagnostics->beginUpdate();
    {
        engine.setSeverity(code, slang::DiagnosticSeverity::Warning);
        slang::Diagnostic first(code, {buffer.id, 0});
        first << std::string_view("first");
        engine.issue(first);
    }
    {
        engine.setSeverity(code, slang::DiagnosticSeverity::Error);
        slang::Diagnostic second(code, {buffer.id, 6});
        second << std::string_view("second");
        engine.issue(second);
    }
    update.commit();
    const auto& values = diagnostics->renderedDiagnostics().at(uri);
    REQUIRE(values.size() == 2);
    CHECK(values[0].severity == lsp::DiagnosticSeverity::Warning);
    CHECK(values[1].severity == lsp::DiagnosticSeverity::Error);
    CHECK(values[0].range.start != values[1].range.start);
    for (const auto& value : values) {
        REQUIRE(value.code);
        CHECK(rfl::json::write(*value.code) == "\"unused-variable\"");
        REQUIRE(value.codeDescription);
        CHECK(value.codeDescription->href ==
              URI::fromWeb("sv-lang.com/warning-ref.html#unused-variable"));
        REQUIRE(value.tags);
        CHECK(*value.tags == std::vector{lsp::DiagnosticTag::Unnecessary});
    }
}

TEST_CASE("Private diagnostic macro notes use the reporting source manager",
          "[diagnostic-source-manager]") {
    slang::SourceManager editorSources;
    ClientHarness client;
    auto diagnostics = std::make_shared<server::ServerDiagClient>(editorSources, client);
    diagnostics->disableDestructorPublication();
    slang::DiagnosticEngine editorEngine(editorSources);
    editorEngine.addClient(diagnostics);

    const auto editorFile = editorSources.assignText("/tmp/editor-macro-use.sv", "`MACRO\n");
    const auto editorHeader = editorSources.assignText("/tmp/editor-macro-header.svh", "missing\n");
    const slang::SourceLocation editorUse(editorFile.id, 0);
    const auto editorExpansion = editorSources.createExpansionLoc(
        {editorHeader.id, 0}, {editorUse, editorUse + 6}, "MACRO");

    slang::SourceManager modelSources;
    const auto modelHeader = modelSources.assignText("/tmp/model-macro-header.svh", "missing\n");
    const auto modelFile = modelSources.assignText("/tmp/model-macro-use.sv", "`MACRO\n");
    const slang::SourceLocation modelUse(modelFile.id, 0);
    const auto modelExpansion = modelSources.createExpansionLoc(
        {modelHeader.id, 0}, {modelUse, modelUse + 6}, "MACRO");
    REQUIRE(modelExpansion == editorExpansion);

    struct Forwarder : slang::DiagnosticClient {
        explicit Forwarder(server::ServerDiagClient& diagnostics) : diagnostics(diagnostics) {}
        void report(const slang::ReportedDiagnostic& diagnostic) override {
            diagnostics.reportWithEngine(diagnostic, *engine);
        }
        server::ServerDiagClient& diagnostics;
    };
    slang::DiagnosticEngine modelEngine(modelSources);
    modelEngine.addClient(std::make_shared<Forwarder>(*diagnostics));
    slang::Diagnostic diagnostic(slang::diag::UndeclaredIdentifier, modelExpansion);
    diagnostic << std::string_view("missing");
    modelEngine.issue(diagnostic);

    const auto modelUri = URI::fromFile(modelSources.getFullPath(modelFile.id));
    const auto& published = diagnostics->renderedDiagnostics().at(modelUri).values();
    REQUIRE(published.size() == 1);
    REQUIRE(published.front().relatedInformation);
    const auto& notes = *published.front().relatedInformation;
    REQUIRE(notes.size() == 1);
    CHECK(notes.front().location.uri == URI::fromFile(modelSources.getFullPath(modelHeader.id)));
}

TEST_CASE("MacroNoteSourceLocations") {
    ServerHarness server;

    JsonGoldenTest golden;
    auto doc = server.openFile("macro_note.sv", R"(
`define DRIVE(sig, val) assign sig = val;

module top(output logic out);
    `DRIVE(out, 1'b0)
    `DRIVE(out, 1'b1)
endmodule
)");

    golden.record(doc.getDiagnostics());
}

TEST_CASE("Macro diagnostic notes link physical definitions but not generated command text",
          "[macro-warnings][generated-macro-note]") {
    // Chip DV supplies hierarchical paths with -D. A retained or replayed
    // predefinition need not keep its generated buffer's internal path.
    const bool generated = GENERATE(false, true);
    const bool replayed = GENERATE(false, true);
    const bool captureAliased = GENERATE(false, true);
    const bool ranged = GENERATE(false, true);
    slang::SourceManager sources;
    ClientHarness client;
    auto diagnostics = std::make_shared<server::ServerDiagClient>(sources, client);
    diagnostics->disableDestructorPublication();
    const auto userUri = URI::fromFile("/tmp/slang-macro-user.sv");
    const auto definitionUri = URI::fromFile("/tmp/slang-macro-definition.svh");
    const auto userAlias = URI::fromFile("/tmp/slang-macro-user-alias.sv");
    const auto definitionAlias = URI::fromFile("/tmp/slang-macro-definition-alias.svh");
    std::optional<lsp::Diagnostic> physical;
    if (captureAliased) {
        diagnostics->setUriResolver([&](const URI& uri) {
            if (uri == userUri)
                return userAlias;
            return uri == definitionUri ? definitionAlias : uri;
        });
        diagnostics->exchangePhysicalReportObserver([&](const URI& uri, lsp::Diagnostic value) {
            CHECK(uri == userUri);
            CHECK(diagnostics->renderedDiagnostics().contains(userAlias));
            physical = std::move(value);
        });
    }
    slang::DiagnosticEngine engine(sources);
    engine.addClient(diagnostics);
    auto user = sources.assignText("/tmp/slang-macro-user.sv", "`PATH\n");
    auto definition = generated
                          ? (replayed ? sources.assignQueryText("", "missing\n")
                                      : sources.assignText("missing\n"))
                          : sources.assignText("/tmp/slang-macro-definition.svh", "missing\n");
    auto expansion = sources.createExpansionLoc(
        {definition.id, 0}, {{user.id, 0}, {user.id, 5}}, "PATH");
    slang::Diagnostic raw(slang::diag::UndeclaredIdentifier, expansion);
    raw << std::string_view("missing");
    if (ranged)
        raw << slang::SourceRange(expansion, expansion + 3);
    engine.issue(raw);
    diagnostics->pushDiags();
    auto values = client.getDiagnostics(captureAliased ? userAlias : userUri);
    REQUIRE(values.size() == 1);
    CHECK(values.front().severity == lsp::DiagnosticSeverity::Error);
    CHECK(values.front().message.find("missing") != std::string::npos);
    if (generated)
        CHECK_FALSE(values.front().relatedInformation);
    else {
        REQUIRE(values.front().relatedInformation);
        REQUIRE(values.front().relatedInformation->size() == 1);
        CHECK(values.front().relatedInformation->front().location.uri ==
              (captureAliased ? definitionAlias : definitionUri));
    }
    if (captureAliased) {
        REQUIRE(physical);
        CHECK(physical->message == values.front().message);
        if (generated)
            CHECK_FALSE(physical->relatedInformation);
        else {
            REQUIRE(physical->relatedInformation);
            REQUIRE(physical->relatedInformation->size() == 1);
            CHECK(physical->relatedInformation->front().location.uri == definitionUri);
            CHECK(physical->relatedInformation->front().location.range ==
                  values.front().relatedInformation->front().location.range);
        }
    }
}

TEST_CASE("LineDirectiveDiagnosticsUseBufferPositions") {
    ServerHarness server;
    auto doc = server.openFile("line_directive_diag.sv", R"(`line 100 "mapped.sv" 0
module top;
    localparam int value = 1;
    invalid
endmodule
)");

    auto diags = doc.getDiagnostics();
    REQUIRE_FALSE(diags.empty());
    for (const auto& diag : diags)
        CHECK(diag.range.start.line < 5);
}

TEST_CASE("DiagsPublishedOnOpenCachedDoc") {
    ServerHarness server("cached_dep");

    // Open top.sv first — this causes pkg.sv to be loaded as a dependency
    auto top = server.openFile("top.sv");
    auto topDiags = top.getDiagnostics();
    CHECK(!topDiags.empty());

    // Now open pkg.sv — it's already cached from being loaded as a dep,
    // so the fast path is taken, but diagnostics should still be published
    auto pkg = server.openFile("pkg.sv");
    auto pkgDiags = server.client.getDiagnostics(pkg.m_uri);
    CHECK(!pkgDiags.empty());
}

TEST_CASE("SyntaxOnlyOnChange") {
    ServerHarness server;

    JsonGoldenTest golden;
    auto header = server.openFile("blargh.svh", "`define BLARGH(foo) foo\n");
    auto doc = server.openFile("blargh.sv", R"(
`include "blargh.svh"
module top;
    `BLARGH(blargh)
endmodule
)");
    doc.after("(blargh)").write("\n`BLARGH(blargh2)");
    doc.publishChanges();
    golden.record("afterChange", doc.getDiagnostics());
    doc.save();
    golden.record("afterSave", doc.getDiagnostics());
}

TEST_CASE("CheckUninstantiated") {
    ServerHarness server;

    JsonGoldenTest golden;

    // Check that we have diags on all the branches
    // The conditional blocks are named the same on purpose so that we can check that
    // there aren't diags for that
    auto doc = server.openFile("test.sv", R"(
        module x #(
            parameter int p = 1
        );

        endmodule

        module y;
            localparam int cond = 1;
            localparam int n_loops = 0;

            if (cond) begin : gen_cond
                x #(.p1(1)) x1(.port1(1));
            end else begin : gen_else
                x #(.p2(1)) x2(.port2(1));
            end

            for(genvar i = 0; i < n_loops; i++) begin : gen_loop
                x #(.p3(i)) x3(.port3(i));
            end

        endmodule
        )");
    auto diags = doc.getDiagnostics();
    golden.record(diags);
}

TEST_CASE("NoParamTop") {
    ServerHarness server;

    auto hdl = server.openFile("tests/data/hdl_test.sv");

    JsonGoldenTest golden(true);
    golden.record(hdl.getDiagnostics());
}

TEST_CASE("PartialElaboration") {
    ServerHarness server;

    JsonGoldenTest golden(true);

    // Check that we can reason about diagnostics without having to fully elaborate
    auto doc = server.openFile("test.sv", R"(
        module x #(
            parameter int x = 1,
            parameter int y = 2,
            parameter int z
        );
            $static_assert(y == x);
        endmodule


        )");
    auto diags = doc.getDiagnostics();
    golden.record(diags);
}

TEST_CASE("ShallowCompilationDepthLimitIsNotReported") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
module leaf;
endmodule

module implementation;
    leaf #(.missing_param(1)) leaf_i(.missing_port(1'b0));
endmodule

module child;
    implementation implementation_i();
endmodule

module wrapper;
    child child_i();
endmodule
)");

    auto diags = doc.getDiagnostics();
    bool sawMissingParam = false;
    bool sawMissingPort = false;
    for (auto& diag : diags) {
        sawMissingParam |= diag.message == "parameter 'missing_param' does not exist in 'leaf'";
        sawMissingPort |= diag.message == "port 'missing_port' does not exist in 'leaf'";
    }

    CHECK(diags.size() == 2);
    CHECK(sawMissingParam);
    CHECK(sawMissingPort);
}

TEST_CASE("IfacePortStaticAssertParamOverride") {
    // When a top-level module has an interface port (shallow / AllowTopLevelIfacePorts),
    // a `$static_assert(port.PARAM == const)` in the module body should override the value
    // of PARAM in the default-instantiated interface, even past the interface's own default.
    ServerHarness server;

    SECTION("Value param: override widens the interface so the access is in range") {
        auto doc = server.openFile("test.sv", R"(
interface my_if #(
    parameter int MY_PARAM = 1
);
    logic [MY_PARAM-1:0] data;
endinterface : my_if

module test_module (
    my_if my_if,
    output logic out
);
    $static_assert(my_if.MY_PARAM == 2);
    assign out = my_if.data[1];
endmodule : test_module
)");
        // With MY_PARAM overridden to 2, `data` is 2 bits wide so `data[1]` is in range.
        CHECK(doc.getDiagnostics().empty());
    }

    SECTION("Type param: override sets the interface type so the access is in range") {
        auto doc = server.openFile("test.sv", R"(
package pkg;
    typedef logic [7:0] my_t;
endpackage

interface my_if #(
    parameter type DT = logic
);
    DT data;
endinterface : my_if

module test_module (
    my_if my_if,
    output logic out
);
    $static_assert(type(my_if.DT) == type(pkg::my_t));
    assign out = my_if.data[7];
endmodule : test_module
)");
        // With DT overridden to pkg::my_t (8 bits), `data[7]` is in range.
        CHECK(doc.getDiagnostics().empty());
    }

    SECTION("Type param: override operand can use a module wildcard import") {
        auto doc = server.openFile("test.sv", R"(
package p0;
    typedef logic [7:0] word_t;
endpackage

interface stream_if #(
    parameter type ElemT
);
    ElemT beat;
    modport tx(output beat);
endinterface : stream_if

module wrapper
    import p0::*;
   (
    stream_if.tx chan,
    output word_t out
);
    $static_assert(type(chan.ElemT) == type(word_t));
    assign out = chan.beat;
endmodule : wrapper
)");
        // The override resolver needs the module body scope so the wildcard import is visible.
        CHECK(doc.getDiagnostics().empty());
    }

    SECTION("Without a matching assert the default leaves the access out of range") {
        auto doc = server.openFile("test.sv", R"(
interface my_if #(
    parameter int MY_PARAM = 1
);
    logic [MY_PARAM-1:0] data;
endinterface : my_if

module test_module (
    my_if my_if,
    output logic out
);
    assign out = my_if.data[1];
endmodule : test_module
)");
        // MY_PARAM stays at its default of 1, so `data` is 1 bit and `data[1]` is out of range.
        CHECK(!doc.getDiagnostics().empty());
    }
}

TEST_CASE("RecursiveModuleRegression") {
    ServerHarness server;

    auto doc = server.openFile("recursive.sv", R"(
module Nbitaddr #(parameter N = 8) (
    input  logic [N-1:0] a,
    input  logic [N-1:0] b,
    input  logic         cin,
    output logic [N-1:0] sum,
    output logic         cout
);
    logic carry_mid;
    Nbitaddr #(.N(N/2)) lo (
        .a(a[N/2-1:0]),
        .b(b[N/2-1:0]),
        .cin(cin),
        .sum(sum[N/2-1:0]),
        .cout(carry_mid)
    );
    Nbitaddr #(.N(N - N/2)) hi (
        .a(a[N-1:N/2]),
        .b(b[N-1:N/2]),
        .cin(carry_mid),
        .sum(sum[N-1:N/2]),
        .cout(cout)
    );
endmodule

module Top #()();
    Nbitaddr #(.N(8)) u_addr (
    .a(8'hFF),
    .b(8'h01),
    .cin(1'b0),
    .sum(),
    .cout()
);

)");

    CHECK(doc.getDiagnostics().size() > 0);
}

TEST_CASE("CompilationDiagnostics") {
    ServerHarness server("comp_repo");

    server.setBuildFile("cpu_design.f");

    JsonGoldenTest golden;

    // Get URIs for the files
    auto cpuUri = URI::fromFile(fs::current_path() / "cpu.sv");
    auto aluUri = URI::fromFile(fs::current_path() / "alu.sv");
    auto memUri = URI::fromFile(fs::current_path() / "memory_controller.sv");

    // Get diagnostics from the client (published diagnostics)
    auto cpuClientDiags = server.client.getDiagnostics(cpuUri);
    auto aluClientDiags = server.client.getDiagnostics(aluUri);
    auto memClientDiags = server.client.getDiagnostics(memUri);

    golden.record("cpu_client_diags", cpuClientDiags);

    // Assert that at least one file has diagnostics
    CHECK(cpuClientDiags.size() > 0);

    // Open the files
    auto cpu = server.openFile("cpu.sv");
    auto alu = server.openFile("alu.sv");
    auto mem = server.openFile("memory_controller.sv");

    // Get diagnostics from the document handles
    auto cpuDocDiags = cpu.getDiagnostics();
    auto aluDocDiags = alu.getDiagnostics();
    auto memDocDiags = mem.getDiagnostics();
    golden.record("cpuDocDiags", cpuDocDiags);

    // Verify that client diagnostics match original document diagnostics (no duplicates)
    CHECK(cpuClientDiags.size() == cpuDocDiags.size());
    CHECK(aluClientDiags.size() == aluDocDiags.size());
    CHECK(memClientDiags.size() == memDocDiags.size());
}

TEST_CASE("OpenBuildFileDoesNotOverwriteCompilationDiags") {
    ServerHarness server("comp_repo");
    server.setBuildFile("cpu_design.f");

    // Compilation diags are published before any file is opened
    auto cpuUri = URI::fromFile(fs::current_path() / "cpu.sv");
    auto compDiags = server.client.getDiagnostics(cpuUri);

    // Opening a file that's already in the compilation should not change diags
    auto cpu = server.openFile("cpu.sv");
    auto afterOpenDiags = server.client.getDiagnostics(cpuUri);

    CHECK(compDiags.size() == afterOpenDiags.size());

    // Diags should be identical, not just same count
    for (size_t i = 0; i < compDiags.size() && i < afterOpenDiags.size(); i++) {
        CHECK(compDiags[i].message == afterOpenDiags[i].message);
        CHECK(compDiags[i].range.start.line == afterOpenDiags[i].range.start.line);
    }
}

TEST_CASE("OpeningSingleUnitBuildFilePreservesCompilationDiags") {
    ServerHarness server("single_unit_build");

    auto hasInstanceDiag = [](const std::vector<lsp::Diagnostic>& diagnostics) {
        return std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
            return diagnostic.message.find("instance width differs") != std::string::npos;
        });
    };

    for (std::string_view fileName : {"submodule.sv", "submodule_two.sv"}) {
        auto childUri = URI::fromFile(fs::current_path() / fileName);
        REQUIRE(hasInstanceDiag(server.client.getDiagnostics(childUri)));
        server.openFile(std::string(fileName));
        CHECK(hasInstanceDiag(server.client.getDiagnostics(childUri)));
    }
}

TEST_CASE("RecreatingSingleUnitBuildDoesNotShallowAnalyzeOpenBuildFile") {
    ServerHarness server("single_unit_build");
    server.client.capabilities.inactiveRegionsSupported = false;

    auto childUri = URI::fromFile(fs::current_path() / "submodule.sv");
    std::ifstream file(fs::current_path() / "submodule.sv");
    REQUIRE(file);
    std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};

    server.onDocDidOpen(lsp::DidOpenTextDocumentParams{
        .textDocument = lsp::TextDocumentItem{
            .uri = childUri, .languageId = "systemverilog", .version = 1, .text = text}});
    REQUIRE(server.getDoc(childUri));
    CHECK_FALSE(server.getDoc(childUri)->hasAnalysis());

    server.setBuildFile("design.f");
    REQUIRE(server.getDoc(childUri));
    CHECK_FALSE(server.getDoc(childUri)->hasAnalysis());
}

TEST_CASE("OpenNonBuildFileGetsShallowDiags") {
    ServerHarness server("comp_repo");
    server.setBuildFile("cpu_design.f");

    // Open a file that is NOT in the build file — should still get shallow diags
    auto doc = server.openFile("external.sv", R"(
module ext;
    logic [7:0] a;
    assign a = "bad";  // type mismatch
endmodule
)");

    auto diags = doc.getDiagnostics();
    // Should have some diagnostics from the shallow compilation
    CHECK(!diags.empty());
    auto analysis = doc.doc->getAnalysis();
    const auto& driverDiags = analysis->getAnalysisDiags();
    CHECK(&analysis->getAnalysisDiags() == &driverDiags);
}

TEST_CASE("ShallowIncludesIfacePackages") {
    ServerHarness server("iface_pkg_dep");

    auto producer = server.openFile("producer.sv");

    // No diagnostics should be reported on producer.sv: the interface and its imported
    // package both resolve once the package is pulled in transitively.
    CHECK(producer.getDiagnostics().empty());

    // The struct member `data` is typed via payload_t in types_pkg, which is reachable only
    // through simple_if's package import. Goto-definition resolves it iff the package was
    // pulled into the shallow compilation.
    auto defs = producer.after("bus.payload.da").getDefinitions();
    REQUIRE(defs.size() == 1);
    CHECK(defs[0].targetUri.str().ends_with("types_pkg.sv"));

    auto consumer = server.openFile("consumer.sv");

    // An interface port without a modport must pull in the interface and its dependencies too.
    CHECK(consumer.getDiagnostics().empty());
    defs = consumer.after("bus.payload.va").getDefinitions();
    REQUIRE(defs.size() == 1);
    CHECK(defs[0].targetUri.str().ends_with("types_pkg.sv"));
}

TEST_CASE("LintOffPragma") {
    ServerHarness server;

    auto hasCode = [](const std::vector<lsp::Diagnostic>& diags, std::string_view code) {
        for (auto& d : diags) {
            if (d.code && rfl::holds_alternative<std::string>(*d.code) &&
                rfl::get<std::string>(*d.code) == code)
                return true;
        }
        return false;
    };

    // Without lint_off: should have constant-conversion warning
    auto docWithWarning = server.openFile("with_warning.sv", R"(
module top;
    localparam int x = 5;
    localparam bit y = x;
endmodule
)");
    CHECK(hasCode(docWithWarning.getDiagnostics(), "constant-conversion"));

    // With lint_off: constant-conversion should be suppressed
    auto docSuppressed = server.openFile("suppressed.sv", R"(
module top2;
    localparam int x = 5;
    // slang lint_off constant-conversion
    localparam bit y = x;
    // slang lint_on constant-conversion
endmodule
)");
    CHECK_FALSE(hasCode(docSuppressed.getDiagnostics(), "constant-conversion"));

    // With setTopLevel (full compilation path): lint_off should still work
    auto docCompilation = server.openFile("comp_suppressed.sv", R"(
module top3;
    localparam int x = 5;
    // slang lint_off constant-conversion
    localparam bit y = x;
    // slang lint_on constant-conversion
endmodule
)");
    server.setTopLevel(std::string{docCompilation.m_uri.getPath()});
    CHECK_FALSE(hasCode(docCompilation.getDiagnostics(), "constant-conversion"));
}

TEST_CASE("DiagsClearedWhenAllErrorsFixed") {
    // Regression: when an edit removes the last diagnostic from a file, the server
    // must publish an empty diagnostics list so the client clears its squiggles.
    // Previously this worked by accident via a duplicate publish in pushDiags(uri);
    // removing that duplicate must not regress the empty-publish behavior.
    ServerHarness server;

    auto doc = server.openFile("fix_me.sv", R"(
module top;
    blargh
endmodule
)");

    // File starts with a parse error; client should have at least one diag.
    CHECK(!server.client.getDiagnostics(doc.m_uri).empty());

    // Replace the body with valid SystemVerilog, so the file is now clean.
    doc.erase(0, doc.getText().size());
    doc.append(R"(
module top;
endmodule
)");
    doc.publishChanges();

    // Server must have published an empty diagnostics list to clear the prior errors.
    CHECK(server.client.getDiagnostics(doc.m_uri).empty());
}

TEST_CASE("RangeOOBSuppressedInUntakenGenerate") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
module test;
  parameter int WIDTH = 4;
  logic [WIDTH-1:0] data_i;
  logic data_o[WIDTH][WIDTH];

  generate
    for (genvar i = 0; i < WIDTH; i++) begin : g_i
      for (genvar j = 0; j < WIDTH; j++) begin : g_j
        if (i == 0) begin : g_i_0
          assign data_o[i][j] = 1'b1;
        end
        else if (i + j < WIDTH) begin : g_st_width
          assign data_o[i][j] = data_i[i+j:j] == {i{1'b0}};
        end
        else begin : g_ge_width
          assign data_o[i][j] = 1'b0;
        end
      end
    end
  endgenerate
endmodule
)");

    auto diags = doc.getDiagnostics();
    for (auto& d : diags) {
        if (d.code) {
            auto& code = rfl::get<std::string>(*d.code);
            CHECK((code == "unused-def" || code == "unassigned-variable" ||
                   code == "unused-but-set-variable"));
        }
    }
}

TEST_CASE("ShallowCompilationSuppressesMaxInstanceDepth") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(
module leaf;
endmodule

module level3;
    leaf child();
endmodule

module level2;
    level3 child();
endmodule

module level1;
    level2 child();
endmodule

module top;
    level1 child();
endmodule
)");

    auto& semanticDiags = doc.doc->getCompilation()->getSemanticDiagnostics();
    CHECK(std::ranges::any_of(semanticDiags, [](const auto& diag) {
        return diag.code == slang::diag::MaxInstanceDepthExceeded;
    }));
    CHECK(doc.getDiagnostics().empty());
}

TEST_CASE("ShallowCompilationKeepsExpressionDiagWithMatchingNumericCode") {
    CHECK(slang::diag::BadConditionalExpression.getCode() ==
          slang::diag::MaxInstanceDepthExceeded.getCode());
    CHECK(slang::diag::BadConditionalExpression.getSubsystem() !=
          slang::diag::MaxInstanceDepthExceeded.getSubsystem());

    ServerHarness server;
    auto doc = server.openFile("test.sv", R"(
module top(input bit choose);
    event event_value;
    initial $display(choose ? event_value : 0);
endmodule
)");

    auto diags = doc.getDiagnostics();
    CHECK(std::ranges::any_of(diags, [](const auto& diag) {
        return diag.message.find("invalid operands to conditional expression") != std::string::npos;
    }));
}

TEST_CASE("ShallowCompilationChecksExpressionsPastDepthLimit") {
    ServerHarness server;

    auto doc = server.openFile("test.sv", R"(`default_nettype none
module receiver #(
    parameter int WIDTH = 1,
    parameter int DEPTH = 1
) (input logic value);
endmodule

module checked_module;
    logic value;
    assign value = missing_assign_rhs;
    receiver #(
        .WIDTH(missing_param_rhs),
        .DEPTH(missing_second_param_rhs)
    ) receiver_i(.value(missing_port_rhs));
endmodule

module level_two;
    checked_module checked_module_i();
endmodule

module level_one;
    level_two level_two_i();
endmodule

module top;
    level_one level_one_i();
endmodule
)");

    auto diags = doc.getDiagnostics();
    bool sawAssignRhs = false;
    bool sawParamRhs = false;
    bool sawSecondParamRhs = false;
    bool sawPortRhs = false;
    for (const auto& diag : diags) {
        sawAssignRhs |= diag.message == "use of undeclared identifier 'missing_assign_rhs'";
        sawParamRhs |= diag.message == "use of undeclared identifier 'missing_param_rhs'";
        sawSecondParamRhs |= diag.message ==
                             "use of undeclared identifier 'missing_second_param_rhs'";
        sawPortRhs |= diag.message == "use of undeclared identifier 'missing_port_rhs'";
    }

    REQUIRE(diags.size() == 4);
    CHECK(sawAssignRhs);
    CHECK(sawParamRhs);
    CHECK(sawSecondParamRhs);
    CHECK(sawPortRhs);
}

TEST_CASE("Full design save retires deferred shallow diagnostics", "[background][lifecycle]") {
    ServerHarness server("background_build");
    server.client.capabilities.inactiveRegionsSupported = false;
    auto child = server.openFile("submodule.sv");
    auto sibling = server.openFile("submodule_two.sv");
    auto hasInstanceDiag = [&] {
        return std::ranges::any_of(child.getDiagnostics(), [](const auto& diagnostic) {
            return diagnostic.message.find("instance width differs") != std::string::npos;
        });
    };
    REQUIRE(hasInstanceDiag());
    for (const auto& document : {child.doc, sibling.doc}) {
        auto text = document->getText();
        std::string changed(text.data(), text.size() - 1);
        changed += "\n";
        server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
            .textDocument = {.version = 2, .uri = document->getURI()},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{changed}}});
    }
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    server.onDocDidSave(lsp::DidSaveTextDocumentParams{.textDocument = {child.doc->getURI()}});
    REQUIRE(hasInstanceDiag());
    size_t sourceScans = 0;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before full-design source coverage")
            ++sourceScans;
    });
    const auto publications = server.client.diagnosticPublications.size();
    server.m_driver->runPendingDiagnostics(ctx);
    // The batch index is used only when multiple document jobs are pending.
    CHECK(sourceScans == 1);
    CHECK(server.client.diagnosticPublications.size() == publications);
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    CHECK(hasInstanceDiag());
    CHECK(server.client.diagnosticVersions.at(child.doc->getURI()) == 2);
    CHECK(server.client.diagnosticVersions.at(sibling.doc->getURI()) == 2);
    CHECK(std::ranges::any_of(sibling.getDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.message.find("instance width differs") != std::string::npos;
    }));

    auto& compilation = *server.m_driver->comp;
    auto savedModel = compilation.createActiveDesignContext({}).retainCompilation();
    const auto beforeUnchangedSave = server.client.diagnosticPublications.size();
    server.onDocDidSave(lsp::DidSaveTextDocumentParams{.textDocument = {child.doc->getURI()}});
    CHECK(compilation.createActiveDesignContext({}).retainCompilation() == savedModel);
    REQUIRE(server.client.diagnosticPublications.size() == beforeUnchangedSave + 1);
    CHECK(server.client.diagnosticPublications.back() == child.doc->getURI());
    CHECK(hasInstanceDiag());
    CHECK(server.client.diagnosticVersions.at(child.doc->getURI()) == 2);
    CHECK(server.client.diagnosticVersions.at(sibling.doc->getURI()) == 2);

    auto& sources = server.m_driver->sm;
    const auto childPath = sources.getFullPath(child.doc->getBuffer());
    server::ServerCompilation::DiagnosticSourceCoverage coverage;
    REQUIRE(compilation.containsCurrentSource(childPath, coverage, {}));
    REQUIRE(compilation.containsCurrentSource(childPath));
    auto oldText = sibling.doc->getText();
    slang::SmallVector<char> replacement(oldText.begin(), oldText.end());
    REQUIRE(replacement.back() == '\0');
    replacement.insert(replacement.end() - 1, '\n');
    sources.replaceBuffer(sibling.doc->getBuffer(), std::move(replacement));
    // A lower-level source replacement can precede model invalidation.
    REQUIRE(compilation.hasCurrentModel());
    const auto scansBeforeStale = sourceScans;
    CHECK_FALSE(compilation.containsCurrentSource(childPath, coverage, ctx));
    CHECK_FALSE(compilation.containsCurrentSource(
        sources.getFullPath(sibling.doc->getBuffer()), coverage, ctx));
    CHECK(sourceScans == scansBeforeStale + 1);
    CHECK_FALSE(compilation.containsCurrentSource(childPath));

    server.onDocDidSave(lsp::DidSaveTextDocumentParams{.textDocument = {child.doc->getURI()}});
    CHECK(compilation.createActiveDesignContext({}).retainCompilation() != savedModel);
    CHECK(compilation.containsCurrentSource(childPath, coverage, ctx));
    CHECK(sourceScans == scansBeforeStale + 2);
}

TEST_CASE("Full save coverage excludes pending non-build documents", "[background][lifecycle]") {
    struct Harness : ServerHarness {
        using ServerHarness::ServerHarness;
        using SlangServer::m_diagnosticProcess;
        using SlangServer::runBackgroundWork;
    };
    Harness server("background_build");
    REQUIRE(server.m_driver->comp);
    server.enableIsolatedDiagnostics("/unused-diagnostic-worker");
    auto child = server.openFile("submodule.sv");
    auto extra = server.openFile("not_in_build.sv", "module extra; int value; endmodule\n");
    auto second = server.openFile("also_not_in_build.sv", "module another; int value; endmodule\n");
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = second.doc->getURI()},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
            "module another; another_missing_type value; endmodule\n"}}});
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = extra.doc->getURI()},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
            "module extra; latest_missing_type value; endmodule\n"}}});
    server.onDocDidSave(lsp::DidSaveTextDocumentParams{.textDocument = {child.doc->getURI()}});
    size_t syntaxScans = 0;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before indexing full-design syntax sources")
            ++syntaxScans;
    });
    server.runBackgroundWork(ctx);
    CHECK_FALSE(server.m_diagnosticProcess);
    CHECK(syntaxScans == 1);
    CHECK(std::ranges::any_of(extra.getDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.message.find("latest_missing_type") != std::string::npos;
    }));
    CHECK(server.client.diagnosticVersions.at(extra.doc->getURI()) == 2);
    CHECK(std::ranges::any_of(second.getDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.message.find("another_missing_type") != std::string::npos;
    }));
    CHECK(server.client.diagnosticVersions.at(second.doc->getURI()) == 2);
}

TEST_CASE("Direct design diagnostic fallback resolves the edited graph once",
          "[background][lifecycle]") {
    struct Harness : ServerHarness {
        using ServerHarness::ServerHarness;
        using SlangServer::m_diagnosticProcess;
        using SlangServer::runBackgroundWork;
    };
    Harness server;
    REQUIRE_FALSE(server.m_driver->comp);
    server.client.capabilities.inactiveRegionsSupported = false;
    const std::string_view route = GENERATE("native", "fallback", "discard-graph");
    CAPTURE(route);
    if (route == "fallback")
        server.enableIsolatedDiagnostics("/unused-diagnostic-worker");
    auto module = server.openFile("snapshot_fallback_module.sv",
                                  "module direct; int value; endmodule\n");
    const auto& uri = module.doc->getURI();
    auto edit = [&](int version, const std::string& text) {
        server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
            .textDocument = {.version = version, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{text}}});
    };
    int version = 2;
    std::string text = "module direct; missing_type value; endmodule\n";
    edit(version, text);
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    if (GENERATE(false, true)) {
        lsp::RequestContext cancelled("background/diagnostics", std::nullopt);
        cancelled.setCheckpointObserverForTesting([&](std::string_view phase) {
            if (phase == "before analysis construction")
                cancelled.cancel();
        });
        const auto publications = server.client.diagnosticPublications.size();
        CHECK_THROWS_AS(server.runBackgroundWork(cancelled), lsp::RequestCancelled);
        CHECK(server.client.diagnosticPublications.size() == publications);
        text = "module direct; latest_missing_type value; endmodule\n";
        edit(++version, text);
    }
    size_t resolutions = 0;
    size_t copiedOptions = 0;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view checkpoint) {
        if (checkpoint == "before owner resolution")
            ++resolutions;
        else if (checkpoint == "before copying isolated diagnostic options")
            ++copiedOptions;
    });
    if (route == "discard-graph") {
        // Replay the old handoff: snapshot capture rejects the target and
        // sequential diagnostics independently resolves the same editor text.
        CHECK_THROWS_WITH(server.m_driver->captureDiagnosticSnapshot(ctx),
                          "isolated diagnostics do not support direct design targets");
        server.m_driver->runPendingDiagnostics(ctx);
    }
    else
        server.runBackgroundWork(ctx);
    CHECK(resolutions == (route == "discard-graph" ? 2 : 1));
    CHECK(copiedOptions == 0);
    CHECK_FALSE(server.m_diagnosticProcess);
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    CHECK(module.doc->textMatches(text));
    REQUIRE(server.client.diagnosticVersions.contains(uri));
    CHECK(server.client.diagnosticVersions.at(uri) == version);
    REQUIRE(module.getDiagnostics().size() == 1);
    CHECK(module.getDiagnostics().front().message.find(
              version == 2 ? "'missing_type'" : "'latest_missing_type'") != std::string::npos);
}

TEST_CASE("Late isolated diagnostic rejection hands off the first pending graph",
          "[background][lifecycle]") {
    struct Harness : ServerHarness {
        using ServerHarness::m_diagnosticProcess;
        using ServerHarness::runBackgroundWork;
    };
    const bool superseded = GENERATE(false, true);
    Harness server;
    server.client.capabilities.inactiveRegionsSupported = false;
    server.enableIsolatedDiagnostics("/unused-diagnostic-worker");
    auto document = server.openFile("snapshot_late_refusal.sv",
                                    "class item; int value; endclass\n");
    const auto uri = document.m_uri;
    const auto edit = [&](int version, std::string text) {
        server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
            .textDocument = {.version = version, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{std::move(text)}}});
    };
    edit(2, "class item; first_snapshot_type value; endclass\n");

    size_t resolutions = 0;
    bool refused = false;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before owner resolution")
            ++resolutions;
        if (phase == "after capturing diagnostic snapshot") {
            refused = true;
            if (superseded)
                edit(3, "class item; latest_snapshot_type value; endclass\n");
            throw std::runtime_error("synthetic rejection after snapshot capture");
        }
    });
    server.runBackgroundWork(ctx);
    REQUIRE(refused);
    CHECK_FALSE(server.m_diagnosticProcess);
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    CHECK(resolutions == (superseded ? 2 : 1));
    CHECK(server.client.diagnosticVersions.at(uri) == (superseded ? 3 : 2));
    REQUIRE(document.getDiagnostics().size() == 1);
    CHECK(document.getDiagnostics().front().message.find(
              superseded ? "latest_snapshot_type" : "first_snapshot_type") != std::string::npos);
}

TEST_CASE("Diagnostic fallback checks the newest pending direct-design target first",
          "[background][lifecycle]") {
    const bool closeNewest = GENERATE(false, true);
    struct Harness : ServerHarness {
        using ServerHarness::ServerHarness;
        using SlangServer::runBackgroundWork;
    };
    Harness server;
    server.client.capabilities.inactiveRegionsSupported = false;
    server.enableIsolatedDiagnostics("/unused-diagnostic-worker");
    auto older = server.openFile("a_pending_direct.sv", "module first; endmodule\n");
    auto newest = server.openFile("z_pending_direct.sv", "module second; endmodule\n");
    server.SlangServer::onDocDidChange({.textDocument = {.version = 2, .uri = older.m_uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
            "module first; first_missing signal; endmodule\n"}}});
    server.SlangServer::onDocDidChange({.textDocument = {.version = 3, .uri = newest.m_uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
            "module second; second_missing signal; endmodule\n"}}});
    if (closeNewest) {
        auto closed = server.openFile("closed_pending_direct.sv", "module closed; endmodule\n");
        server.SlangServer::onDocDidChange({.textDocument = {.version = 4, .uri = closed.m_uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                "module closed; closed_missing signal; endmodule\n"}}});
        server.m_driver->closeDocument(closed.m_uri);
    }
    size_t resolutions = 0;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        resolutions += phase == "before owner resolution";
    });
    server.runBackgroundWork(ctx);
    CHECK(resolutions == 2);
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    CHECK(server.client.diagnosticVersions.at(older.m_uri) == 2);
    CHECK(server.client.diagnosticVersions.at(newest.m_uri) == 3);
    REQUIRE(older.getDiagnostics().size() == 1);
    REQUIRE(newest.getDiagnostics().size() == 1);
    CHECK(older.getDiagnostics().front().message.find("first_missing") != std::string::npos);
    CHECK(newest.getDiagnostics().front().message.find("second_missing") != std::string::npos);
}

TEST_CASE("Saved full diagnostics lose coverage when a sibling buffer changes",
          "[background][lifecycle]") {
    ServerHarness server("background_build");
    server.client.capabilities.inactiveRegionsSupported = false;
    auto child = server.openFile("submodule.sv");
    auto definitions = server.openFile("defs.svh");
    auto text = child.doc->getText();
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = child.doc->getURI()},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
            std::string(text.data(), text.size() - 1) + "\n"}}});
    server.onDocDidSave(lsp::DidSaveTextDocumentParams{.textDocument = {child.doc->getURI()}});
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    auto childPath = server.m_driver->sm.getFullPath(child.doc->getBuffer());
    REQUIRE(server.m_driver->comp->containsCurrentSource(childPath));
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = definitions.doc->getURI()},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
            "`define DEFAULT_WIDTH invalid_width_token\n"}}});
    CHECK_FALSE(server.m_driver->comp->containsCurrentSource(childPath));
    // Semantic refresh is not a full diagnostic publication. Even when a query
    // makes the compilation current, the saved pass cannot cover the queued work.
    server.m_driver->comp->getScopesByModule();
    CHECK(server.m_driver->comp->containsCurrentSource(childPath));
    server.m_driver->runPendingDiagnostics();
    CHECK(std::ranges::any_of(child.getDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.message.find("invalid_width_token") != std::string::npos;
    }));
}

TEST_CASE("Full diagnostic fallback binds the configured syntax used for routing",
          "[background][lifecycle][native-unit]") {
    ServerHarness server("background_build");
    server.client.capabilities.inactiveRegionsSupported = false;
    const bool invalidateAfterRefresh = GENERATE(false, true);
    const bool multipleTargets = GENERATE(false, true);
    auto child = server.openFile("submodule.sv");
    auto sibling = server.openFile("submodule_two.sv");
    auto& sources = server.m_driver->sm;
    auto header = sources.readSource(sources.getFullPath(child.doc->getBuffer()).parent_path() /
                                     "defs.svh");
    REQUIRE(header);
    auto text = std::string(child.doc->getText());
    text.insert(text.find("endmodule"), "fallback_missing_type added;\n");
    text.pop_back(); // The LSP change omits the source buffer terminator.
    std::optional<URI> parentUri;
    if (multipleTargets) {
        auto parent = server.openFile("parent.sv");
        parentUri = parent.m_uri;
        auto parentText = std::string(parent.doc->getText());
        parentText.back() = '\n';
        server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
            .textDocument = {.version = 4, .uri = parent.m_uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{parentText}}});
        auto siblingText = std::string(sibling.doc->getText());
        siblingText.back() = '\n';
        server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
            .textDocument = {.version = 3, .uri = sibling.m_uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{siblingText}}});
    }
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = child.m_uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{text}}});
    REQUIRE_FALSE(server.m_driver->comp->hasCurrentModel());
    REQUIRE(server.m_driver->hasPendingDiagnostics());

    size_t routed = 0;
    size_t repeatedReads = 0;
    size_t indexed = 0;
    size_t publicationSourceScans = 0;
    size_t coverageScans = 0;
    bool refreshed = false;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "after configured syntax parsing" && !refreshed) {
            refreshed = true;
            if (invalidateAfterRefresh) {
                constexpr char latest[] = "`define DEFAULT_WIDTH fallback_latest_width\n";
                slang::SmallVector<char> replacement(std::begin(latest), std::end(latest));
                sources.replaceBuffer(header->id, std::move(replacement));
            }
        }
        else if (phase == "during full-model module indexing")
            ++indexed;
        else if (phase == "during full-design syntax discovery" && !indexed)
            ++routed;
        else if (phase == "before native compilation-unit syntax lookup" && refreshed)
            ++repeatedReads;
        else if (phase == "before scanning full-design diagnostic sources")
            ++publicationSourceScans;
        else if (phase == "before full-design source coverage")
            ++coverageScans;
    });
    server.m_driver->runPendingDiagnostics(ctx);
    CHECK(refreshed);
    CHECK(indexed > 1);
    CHECK(publicationSourceScans == (multipleTargets ? 0 : 1));
    CHECK(coverageScans == 0);
    if (invalidateAfterRefresh) {
        CHECK(repeatedReads == indexed);
        CHECK(std::ranges::any_of(child.getDiagnostics(), [](const auto& diagnostic) {
            return diagnostic.message.find("fallback_latest_width") != std::string::npos;
        }));
    }
    else {
        CHECK(routed == indexed);
        CHECK(repeatedReads == 0);
        CHECK(std::ranges::any_of(sibling.getDiagnostics(), [](const auto& diagnostic) {
            return diagnostic.message.find("instance width differs") != std::string::npos;
        }));
    }
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    CHECK(child.doc->textMatches(text));
    CHECK(server.client.diagnosticVersions.at(child.m_uri) == 2);
    if (multipleTargets) {
        CHECK(server.client.diagnosticVersions.at(sibling.m_uri) == 3);
        CHECK(server.client.diagnosticVersions.at(*parentUri) == 4);
    }
    CHECK(std::ranges::any_of(child.getDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.message.find("fallback_missing_type") != std::string::npos;
    }));
}

TEST_CASE("Full diagnostics cannot publish a newer editor version from an older model",
          "[background][lifecycle][native-unit]") {
    ServerHarness server("background_build");
    auto child = server.openFile("submodule.sv");
    auto& driver = *server.m_driver;
    const auto original = std::string(child.doc->getText().data(), child.doc->getText().size() - 1);
    auto edit = [&](int version, std::string_view type) {
        auto text = original;
        text.insert(text.find("endmodule"), std::string(type) + " added;\n");
        driver.onDocDidChange({.textDocument = {.version = version, .uri = child.m_uri},
                               .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                                   std::move(text)}}});
    };
    edit(2, "stale_full_diagnostic_type");
    server.client.diagnosticPublications.clear();
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    bool changed = false;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before scanning full-design diagnostic sources" && !changed) {
            changed = true;
            edit(3, "latest_full_diagnostic_type");
        }
    });
    CHECK_THROWS_AS(driver.runPendingDiagnostics(ctx), lsp::RequestCancelled);
    REQUIRE(changed);
    CHECK(server.client.diagnosticPublications.empty());
    REQUIRE(driver.hasPendingDiagnostics());

    driver.runPendingDiagnostics();
    CHECK_FALSE(driver.hasPendingDiagnostics());
    CHECK(server.client.diagnosticVersions.at(child.m_uri) == 3);
    const auto diagnostics = child.getDiagnostics();
    CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.message.find("latest_full_diagnostic_type") != std::string::npos;
    }));
    CHECK(std::ranges::none_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.message.find("stale_full_diagnostic_type") != std::string::npos;
    }));
}

TEST_CASE("Pending diagnostics keep newest first across cancellation", "[background][lifecycle]") {
    ServerHarness server;
    auto first = server.openFile("first_pending.sv", "module first_pending; endmodule\n");
    auto second = server.openFile("second_pending.sv", "module second_pending; endmodule\n");
    auto third = server.openFile("third_pending.sv", "module third_pending; endmodule\n");
    auto edit = [&](const auto& document, int version, std::string text) {
        server.SlangServer::onDocDidChange(
            {.textDocument = {.version = version, .uri = document.m_uri},
             .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{std::move(text)}}});
    };
    edit(first, 2, "module first_pending; stale_type value; endmodule\n");
    edit(second, 2, "module second_pending; second_missing value; endmodule\n");
    edit(third, 2, "module third_pending; third_missing value; endmodule\n");
    edit(first, 3, "module first_pending; first_latest value; endmodule\n");
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    server.client.diagnosticPublications.clear();
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    unsigned starts = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before analysis" && ++starts == 2)
            ctx.cancel();
    });
    CHECK_THROWS_AS(server.m_driver->runPendingDiagnostics(ctx), lsp::RequestCancelled);
    CHECK(server.client.diagnosticPublications == std::vector<URI>{first.m_uri});
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    server.m_driver->runPendingDiagnostics();
    CHECK_FALSE(server.m_driver->hasPendingDiagnostics());
    CHECK(server.client.diagnosticPublications ==
          std::vector<URI>{first.m_uri, third.m_uri, second.m_uri});
    CHECK(server.client.diagnosticVersions.at(first.m_uri) == 3);
    CHECK(server.client.diagnosticVersions.at(second.m_uri) == 2);
    CHECK(server.client.diagnosticVersions.at(third.m_uri) == 2);
    REQUIRE(first.getDiagnostics().size() == 1);
    CHECK(first.getDiagnostics().front().message.find("first_latest") != std::string::npos);
}

TEST_CASE("Generic class diagnostics have stable specialization order", "[diagnostic-order]") {
    // Parameter-specialization hash order must not choose arbitrary representative
    // messages or change the number of diagnostics coalesced at one source location.
    std::string text = "class base; endclass\n";
    for (int i = 0; i < 12; ++i)
        text += fmt::format("class C{:02}{}; endclass\n", i, i % 2 ? "" : " extends base");
    text += R"(
class holder #(type T=base);
    function void check(T source);
        base dest;
        void'($cast(dest,source));
    endfunction
endclass
module top;
)";
    for (int i = 0; i < 12; ++i)
        text += fmt::format("holder#(C{:02}) value{};\n", i, i);
    text += "endmodule\n";
    slang::SourceManager sm;
    auto tree = slang::syntax::SyntaxTree::fromText(text, sm);
    slang::ast::Compilation compilation;
    compilation.addSyntaxTree(tree);
    INFO(slang::DiagnosticEngine::reportAll(sm, compilation.getAllDiagnostics()));
    slang::Diagnostics diagnostics;
    for (const auto& diagnostic : compilation.getAllDiagnostics()) {
        CHECK_FALSE(diagnostic.isError());
        if (diagnostic.code == slang::diag::DynamicCastConst)
            diagnostics.push_back(diagnostic);
    }
    REQUIRE(diagnostics.size() == 12);
    for (int i = 0; i < 12; ++i) {
        const auto& arg = std::get<slang::Diagnostic::CustomArgType>(diagnostics[i].args[0]);
        auto* type = std::any_cast<const slang::ast::Type*>(arg.second);
        CHECK(type->getCanonicalType().name == fmt::format("C{:02}", i));
        CHECK(std::get<std::string>(diagnostics[i].args.back()) == (i % 2 ? "fail" : "succeed"));
    }
}

TEST_CASE("Equivalent generic warning occurrences do not depend on binding order",
          "[generic-diagnostic-parity]") {
    slang::SourceManager sources;
    slang::ast::Compilation compilation;
    compilation.addSyntaxTree(slang::syntax::SyntaxTree::fromText(R"(
package stable;
    class Slot #(int W=1);
        typedef logic [W-1:0] word_t;
    endclass
endpackage
module top;
    stable::Slot#(32) first;
    stable::Slot#(64) second;
endmodule
)",
                                                                  sources));
    REQUIRE(compilation.getAllDiagnostics().empty());
    auto& body = compilation.getRoot().topInstances.front()->body;
    auto warning = [&](std::string_view name) {
        const auto& specialization =
            body.find(name)->as<slang::ast::VariableSymbol>().getType().as<slang::ast::ClassType>();
        const auto& type = specialization.find("word_t")->as<slang::ast::Type>();
        slang::Diagnostic result(specialization, slang::diag::SignCompare,
                                 specialization.genericClass->location);
        result << compilation.getIntType() << type;
        return result;
    };
    auto present = [&](bool reverse) {
        slang::ast::ASTDiagMap map;
        bool isNew;
        map.add(warning(reverse ? "second" : "first"), isNew);
        map.add(warning(reverse ? "first" : "second"), isNew);
        auto diagnostics = map.coalesce(&sources, &compilation);
        REQUIRE(diagnostics.size() == 1);
        CHECK_FALSE(diagnostics.front().coalesceCount);
        return slang::DiagnosticEngine(sources).formatMessage(diagnostics.front());
    };
    CHECK(present(false) == present(true));
}

TEST_CASE("Generic diagnostics show the concrete typedef through a forwarded type parameter",
          "[generic-diagnostic-parity]") {
    auto diagnostic = [](bool forwarded) {
        slang::SourceManager sources;
        slang::ast::Compilation compilation;
        const std::string library = R"(
package stable;
    typedef logic [7:0] word_t;
    class Sequence #(type T=word_t); endclass
    class Relay #(type K=word_t);
        typedef Sequence#(K) sequence_t;
    endclass
endpackage
module top;
)";
        const std::string declaration = forwarded
                                            ? "stable::Relay#(stable::word_t)::sequence_t value;"
                                            : "stable::Sequence#(stable::word_t) value;";
        compilation.addSyntaxTree(
            slang::syntax::SyntaxTree::fromText(library + declaration + "\nendmodule\n", sources));
        REQUIRE(compilation.getAllDiagnostics().empty());
        const auto& body = compilation.getRoot().topInstances.front()->body;
        const auto& type =
            body.find("value")->as<slang::ast::VariableSymbol>().getType().getCanonicalType();
        REQUIRE(type.kind == slang::ast::SymbolKind::ClassType);
        slang::Diagnostic result(slang::diag::DynamicCastConst, type.location);
        result << type << compilation.getIntType() << std::string("fail");
        return slang::DiagnosticEngine(sources).formatMessage(result);
    };
    const auto direct = diagnostic(false);
    CHECK(direct.find("word_t") != std::string::npos);
    CHECK(diagnostic(true) == direct);
}

TEST_CASE("Diagnostic deltas retain every visible field and document version",
          "[diagnostic-delta]") {
    slang::SourceManager sources;
    ClientHarness client;
    server::ServerDiagClient diagnostics(sources, client, true);
    diagnostics.disableDestructorPublication();
    const auto uri = URI::fromFile("/tmp/slang-delta.sv");
    lsp::Diagnostic value{.range = {{1, 2}, {1, 5}},
                          .severity = lsp::DiagnosticSeverity::Error,
                          .code = rfl::Variant<int, std::string>{1},
                          .codeDescription = lsp::CodeDescription{uri},
                          .source = "slang",
                          .message = "unknown name",
                          .tags = std::vector{lsp::DiagnosticTag::Unnecessary},
                          .relatedInformation = std::vector{lsp::DiagnosticRelatedInformation{
                              .location = {uri, {{0, 0}, {0, 1}}}, .message = "declared here"}},
                          .data = rfl::Generic{std::string("original")}};
    diagnostics.setVersion(uri, 1);
    diagnostics.replaceRendered(uri, {value});
    diagnostics.pushDiags();
    REQUIRE(client.diagnosticPublications.size() == 1);
    diagnostics.clear(uri);
    diagnostics.replaceRendered(uri, {value});
    diagnostics.pushDiags(uri);
    CHECK(client.diagnosticPublications.size() == 1);

    SECTION("range") {
        ++value.range.start.character;
    }
    SECTION("severity") {
        value.severity = lsp::DiagnosticSeverity::Warning;
    }
    SECTION("code value") {
        value.code = rfl::Variant<int, std::string>{2};
    }
    SECTION("code type") {
        value.code = rfl::Variant<int, std::string>{std::string("1")};
    }
    SECTION("code description") {
        value.codeDescription->href = URI::fromFile("/tmp/help");
    }
    SECTION("source") {
        value.source = "new source";
    }
    SECTION("message") {
        value.message = "different name";
    }
    SECTION("tags") {
        value.tags.reset();
    }
    SECTION("related URI") {
        value.relatedInformation->front().location.uri = URI::fromFile("/tmp/other");
    }
    SECTION("related range") {
        ++value.relatedInformation->front().location.range.end.character;
    }
    SECTION("related message") {
        value.relatedInformation->front().message = "another declaration";
    }
    SECTION("related presence") {
        value.relatedInformation.reset();
    }
    SECTION("data") {
        value.data = rfl::Generic{std::string("changed")};
    }
    SECTION("version only") {
        diagnostics.setVersion(uri, 2);
    }
    diagnostics.replaceRendered(uri, {value});
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 2);
    diagnostics.pushDiags(uri);
    CHECK(client.diagnosticPublications.size() == 2);
}

TEST_CASE("Diagnostic deltas preserve repair cancellation and alias retirement",
          "[diagnostic-delta]") {
    slang::SourceManager sources;
    ClientHarness client;
    server::ServerDiagClient diagnostics(sources, client, true);
    diagnostics.disableDestructorPublication();
    const auto physical = URI::fromFile("/tmp/slang-delta-physical.sv");
    const auto opened = URI::fromFile("/tmp/slang-delta-alias.sv");
    lsp::Diagnostic error{.range = {{0, 0}, {0, 1}}, .message = "error"};
    diagnostics.replaceRendered(physical, {error});
    diagnostics.pushDiags();
    const auto* previous = diagnostics.renderedDiagnostics().at(physical).data();
    {
        auto cancelled = diagnostics.beginUpdate();
        diagnostics.clear(physical);
        diagnostics.clear(physical);
        diagnostics.replaceRendered(physical, {});
    }
    CHECK(diagnostics.renderedDiagnostics().at(physical).data() == previous);
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 1);
    REQUIRE(client.getDiagnostics(physical).size() == 1);

    diagnostics.adoptDocumentUri(physical, opened);
    diagnostics.setVersion(opened, 1);
    diagnostics.replaceRendered(opened, {error});
    diagnostics.pushDiags(opened);
    REQUIRE(client.diagnosticPublications.size() == 3);
    CHECK(client.diagnosticPublications[1] == physical);
    CHECK(client.diagnosticPublications[2] == opened);
    CHECK(client.getDiagnostics(physical).empty());
    diagnostics.clear(opened);
    diagnostics.pushDiags();
    CHECK(client.getDiagnostics(opened).empty());
    CHECK(client.diagnosticPublications.size() == 4);
    diagnostics.clear(opened);
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 4);
    diagnostics.replaceRendered(opened, {error});
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 5);
}

TEST_CASE("Full-design clearing skips new empty closed buckets but retires published errors",
          "[diagnostic-delta]") {
    const bool delta = GENERATE(false, true);
    slang::SourceManager sources;
    ClientHarness client;
    server::ServerDiagClient diagnostics(sources, client, delta);
    diagnostics.disableDestructorPublication();
    const auto closed = URI::fromFile("/tmp/slang-full-design-closed.sv");
    const auto open = URI::fromFile("/tmp/slang-full-design-open.sv");
    diagnostics.clear(closed, false);
    diagnostics.clear(open);
    diagnostics.setVersion(open, 3);
    diagnostics.pushDiags(open);
    REQUIRE(client.diagnosticPublications == std::vector{open});
    CHECK(client.diagnosticVersions.at(open) == 3);

    lsp::Diagnostic error{.range = {{0, 0}, {0, 1}}, .message = "error"};
    diagnostics.replaceRendered(closed, {error});
    diagnostics.pushDiags();
    {
        auto cancelled = diagnostics.beginUpdate();
        diagnostics.clear(closed, false);
    }
    REQUIRE(client.getDiagnostics(closed).size() == 1);
    if (delta) {
        // A replacement can retain the editor's ledger before rebuilding its buckets.
        server::ServerDiagClient replacement(sources, client, true);
        REQUIRE(replacement.inheritPublications(diagnostics));
        CHECK(replacement.renderedDiagnostics().empty());
        replacement.clear(closed, false);
        replacement.pushDiags();
    }
    else {
        diagnostics.clear(closed, false);
        diagnostics.pushDiags();
    }
    CHECK(client.getDiagnostics(closed).empty());
    CHECK(client.diagnosticPublications == std::vector{open, closed, closed});
    diagnostics.clear(closed, false);
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 3);
}

TEST_CASE("Diagnostic delta publication stays off by default", "[diagnostic-delta]") {
    slang::SourceManager sources;
    ClientHarness client;
    server::ServerDiagClient diagnostics(sources, client);
    diagnostics.disableDestructorPublication();
    const auto uri = URI::fromFile("/tmp/slang-delta-default.sv");
    for (int i = 0; i < 2; ++i) {
        diagnostics.replaceRendered(uri, {});
        diagnostics.pushDiags();
    }
    CHECK(client.diagnosticPublications.size() == 2);
    CHECK_FALSE(Config{}.experimentalDiagnosticDeltaPublishing.value());
}

TEST_CASE("Diagnostic deltas ignore ordering but preserve duplicate counts", "[diagnostic-delta]") {
    slang::SourceManager sources;
    ClientHarness client;
    server::ServerDiagClient diagnostics(sources, client, true);
    diagnostics.disableDestructorPublication();
    const auto uri = URI::fromFile("/tmp/slang-delta-order.sv");
    lsp::Diagnostic a{.range = {{0, 0}, {0, 1}}, .message = "a"};
    auto b = a;
    b.data = rfl::Generic{std::string("distinct payload, same hash")};
    diagnostics.replaceRendered(uri, {a, b, a});
    diagnostics.pushDiags();
    diagnostics.replaceRendered(uri, {b, a, a});
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 1);
    diagnostics.replaceRendered(uri, {b, a, b});
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 2);
}

TEST_CASE("Diagnostic delta history survives compiler retirement without clearing",
          "[diagnostic-delta]") {
    slang::SourceManager sources;
    ClientHarness client;
    auto previous = std::make_unique<server::ServerDiagClient>(sources, client, true);
    const auto uri = URI::fromFile("/tmp/slang-delta-retirement.sv");
    lsp::Diagnostic error{.range = {{0, 0}, {0, 1}}, .message = "error"};
    previous->setVersion(uri, 1);
    previous->replaceRendered(uri, {error});
    previous->pushDiags();
    {
        server::ServerDiagClient failedReplacement(sources, client, true);
        REQUIRE(failedReplacement.inheritPublications(*previous));
        CHECK_FALSE(failedReplacement.publishesOnDestruction());
    }
    CHECK(client.diagnosticPublications.size() == 1);
    server::ServerDiagClient replacement(sources, client, true);
    REQUIRE(replacement.inheritPublications(*previous));
    replacement.completePublicationHandoff(*previous);
    previous.reset();
    CHECK(client.diagnosticPublications.size() == 1);
    replacement.setVersion(uri, 1);
    replacement.replaceRendered(uri, {error});
    replacement.pushDiags();
    CHECK(client.diagnosticPublications.size() == 1);
    replacement.setVersion(uri, 2);
    replacement.pushDiags(uri);
    CHECK(client.diagnosticPublications.size() == 2);
    replacement.clearAndPush();
    CHECK(client.getDiagnostics(uri).empty());
    CHECK(client.diagnosticPublications.size() == 3);
}

TEST_CASE("Staged retirement preserves closed diagnostics through cancellation and final teardown",
          "[cooperative-retirement][diagnostic-delta]") {
    const bool delta = GENERATE(false, true);
    slang::SourceManager sources;
    ClientHarness client;
    const auto closed = URI::fromFile("/tmp/slang-cooperative-closed.sv");
    lsp::Diagnostic error{.range = {{0, 0}, {0, 1}}, .message = "closed user error"};
    auto previous = std::make_unique<server::ServerDiagClient>(sources, client, delta);
    previous->replaceRendered(closed, {error});
    previous->pushDiags();
    const auto count = client.diagnosticPublications.size();
    {
        server::ServerDiagClient cancelled(sources, client, delta);
        REQUIRE(cancelled.inheritPublications(*previous, true));
        CHECK(cancelled.renderedDiagnostics().at(closed).size() == 1);
    }
    CHECK(client.diagnosticPublications.size() == count);
    {
        server::ServerDiagClient replacement(sources, client, delta);
        REQUIRE(replacement.inheritPublications(*previous, true));
        replacement.completePublicationHandoff(*previous);
        previous.reset();
        CHECK(client.diagnosticPublications.size() == count);
        REQUIRE(client.getDiagnostics(closed).size() == 1);
    }
    CHECK(client.getDiagnostics(closed).empty());
}

TEST_CASE("Certified bucket replacement compares complete payload and preserves priority versions",
          "[diagnostic-delta][certified-bucket-dirty]") {
    const bool delta = GENERATE(false, true);
    const bool borrowed = GENERATE(false, true);
    const auto field = GENERATE(std::string("range"), std::string("severity"), std::string("code"),
                                std::string("code-type"), std::string("description"),
                                std::string("source"), std::string("message"), std::string("tags"),
                                std::string("related-uri"), std::string("related-range"),
                                std::string("related-message"), std::string("related-presence"),
                                std::string("data"));
    CAPTURE(delta, borrowed, field);
    slang::SourceManager sources;
    ClientHarness client;
    server::ServerDiagClient diagnostics(sources, client, delta);
    diagnostics.disableDestructorPublication();
    auto replace = [&](URI uri, std::vector<lsp::Diagnostic> values) {
        if (!borrowed)
            return diagnostics.replaceRenderedIfChanged(uri, std::move(values));
        std::vector<const lsp::Diagnostic*> views;
        for (const auto& value : values)
            views.push_back(&value);
        return diagnostics.replaceRenderedViewsIfChanged(uri, views);
    };
    const auto uri = URI::fromFile("/tmp/slang-certified-bucket.sv");
    lsp::Diagnostic value{.range = {{1, 2}, {1, 5}},
                          .severity = lsp::DiagnosticSeverity::Error,
                          .code = rfl::Variant<int, std::string>{1},
                          .codeDescription = lsp::CodeDescription{uri},
                          .source = "slang",
                          .message = "unknown name",
                          .tags = std::vector{lsp::DiagnosticTag::Unnecessary},
                          .relatedInformation = std::vector{lsp::DiagnosticRelatedInformation{
                              .location = {uri, {{0, 0}, {0, 1}}}, .message = "declared here"}},
                          .data = rfl::Generic{std::string("original")}};
    diagnostics.setVersion(uri, 1);
    CHECK(replace(uri, {value}));
    diagnostics.pushDiags();
    REQUIRE(client.diagnosticPublications.size() == 1);
    CHECK_FALSE(replace(uri, {value}));
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 1);
    diagnostics.setVersion(uri, 2);
    CHECK_FALSE(replace(uri, {value}));
    diagnostics.pushDiags(uri);
    CHECK(client.diagnosticPublications.size() == 2);
    CHECK(client.diagnosticVersions.at(uri) == 2);
    if (field == "range")
        ++value.range.start.character;
    else if (field == "severity")
        value.severity = lsp::DiagnosticSeverity::Warning;
    else if (field == "code")
        value.code = rfl::Variant<int, std::string>{2};
    else if (field == "code-type")
        value.code = rfl::Variant<int, std::string>{std::string("1")};
    else if (field == "description")
        value.codeDescription->href = URI::fromFile("/tmp/help");
    else if (field == "source")
        value.source = "different source";
    else if (field == "message")
        value.message = "different name";
    else if (field == "tags")
        value.tags.reset();
    else if (field == "related-uri")
        value.relatedInformation->front().location.uri = URI::fromFile("/tmp/other");
    else if (field == "related-range")
        ++value.relatedInformation->front().location.range.end.character;
    else if (field == "related-message")
        value.relatedInformation->front().message = "other declaration";
    else if (field == "related-presence")
        value.relatedInformation.reset();
    else if (field == "data")
        value.data = rfl::Generic{std::string("changed")};
    CHECK(replace(uri, {value}));
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 3);
    CHECK(replace(uri, {}));
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 4);
    CHECK(client.getDiagnostics(uri).empty());
    CHECK_FALSE(replace(uri, {}));
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 4);
}

TEST_CASE("Cancelled certified bucket changes preserve pending siblings and alias clears",
          "[diagnostic-delta][certified-bucket-dirty]") {
    const bool borrowed = GENERATE(false, true);
    const bool appendBeforeReplace = GENERATE(false, true);
    CAPTURE(borrowed, appendBeforeReplace);
    slang::SourceManager sources;
    ClientHarness client;
    server::ServerDiagClient diagnostics(sources, client);
    diagnostics.disableDestructorPublication();
    auto replace = [&](URI uri, std::vector<lsp::Diagnostic> values) {
        if (!borrowed)
            return diagnostics.replaceRenderedIfChanged(uri, std::move(values));
        std::vector<const lsp::Diagnostic*> views;
        for (const auto& value : values)
            views.push_back(&value);
        return diagnostics.replaceRenderedViewsIfChanged(uri, views);
    };
    const auto physical = URI::fromFile("/tmp/slang-certified-physical.sv");
    const auto opened = URI::fromFile("/tmp/slang-certified-alias.sv");
    diagnostics.setUriResolver([&](const URI& uri) { return uri == physical ? opened : uri; });
    lsp::Diagnostic original{.range = {{0, 0}, {0, 1}}, .message = "original"};
    replace(physical, {original});
    CHECK_FALSE(replace(opened, {original}));
    diagnostics.pushDiags(); // The original pending update was not discarded.
    CHECK(client.diagnosticPublications.size() == 1);
    CHECK(client.diagnosticPublications.back() == opened);
    const auto incidental = URI::fromFile("/tmp/slang-certified-incidental.svh");
    const lsp::Diagnostic* rollbackStorage = nullptr;
    {
        auto update = diagnostics.beginUpdate();
        diagnostics.appendPhysicalRendered(physical, original);
        diagnostics.appendPhysicalRendered(incidental, original);
        const auto& live = diagnostics.renderedDiagnostics().at(opened);
        REQUIRE(live.size() == 2);
        rollbackStorage = live.data();
    }
    REQUIRE(diagnostics.renderedDiagnostics().at(opened).size() == 1);
    CHECK(diagnostics.renderedDiagnostics().at(opened).data() == rollbackStorage);
    CHECK_FALSE(diagnostics.renderedDiagnostics().contains(incidental));
    {
        auto update = diagnostics.beginUpdate();
        if (appendBeforeReplace)
            diagnostics.appendPhysicalRendered(physical, original);
        rollbackStorage = diagnostics.renderedDiagnostics().at(opened).data();
        CHECK(replace(physical, {}));
        // Roll back both the candidate payload and its dirty bit.
    }
    REQUIRE(diagnostics.renderedDiagnostics().at(opened).size() == 1);
    CHECK(diagnostics.renderedDiagnostics().at(opened).data() == rollbackStorage);
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 1);
    CHECK_FALSE(replace(physical, {original}));
    CHECK(replace(physical, {}));
    diagnostics.pushDiags();
    CHECK(client.diagnosticPublications.size() == 2);
    CHECK(client.getDiagnostics(opened).empty());
}

TEST_CASE("Native diagnostic routes preserve notes and restore cancelled bucket drafts",
          "[diagnostic-delta][formatted-diagnostic-reuse]") {
    const bool sealedPrefix = GENERATE(false, true);
    slang::SourceManager sources;
    ClientHarness client;
    auto diagnostics = std::make_shared<server::ServerDiagClient>(sources, client);
    diagnostics->disableDestructorPublication();
    auto main = sources.assignText("/tmp/slang-native-route.sv", "value\n");
    auto note = sources.assignText("/tmp/slang-native-note.svh", "value\n");
    const auto physical = URI::fromFile(sources.getFullPath(main.id));
    const auto noteUri = URI::fromFile(sources.getFullPath(note.id));
    const auto editor = URI::fromFile("/tmp/slang-native-route-alias.sv");
    const auto editorNote = URI::fromFile("/tmp/slang-native-note-alias.svh");
    bool aliasNotes = false;
    diagnostics->setUriResolver([&](const URI& uri) {
        if (uri == physical)
            return editor;
        return aliasNotes && uri == noteUri ? editorNote : uri;
    });
    size_t slot = 0;
    std::optional<lsp::Diagnostic> detached;
    diagnostics->exchangeNativeRouteObserver(
        [&](const URI& input, const URI& routed, size_t index,
            std::optional<lsp::Diagnostic> original) {
            CHECK(input == physical);
            CHECK(routed == editor);
            slot = index;
            detached = std::move(original);
        });
    slang::DiagnosticEngine engine(sources);
    engine.addClient(diagnostics);
    slang::Diagnostic raw(slang::diag::UndeclaredIdentifier, {main.id, 0});
    raw << std::string_view("value");
    raw.addNote(slang::diag::NoteDeclarationHere, {note.id, 0});
    engine.issue(raw);
    CHECK(slot == 0);
    CHECK_FALSE(detached);
    const auto* previous = diagnostics->renderedDiagnostics().at(editor).data();
    server::DiagnosticBucket::Lease prefix;
    if (sealedPrefix) {
        prefix = diagnostics->sealRendered(editor);
        CHECK(prefix->data() == previous);
    }
    diagnostics->setVersion(editor, 1);
    diagnostics->pushDiags(editor);
    REQUIRE(client.diagnosticPublications.size() == 1);
    server::DiagnosticBucket::Lease draft;
    aliasNotes = true;
    {
        auto cancelled = diagnostics->beginUpdate();
        engine.issue(raw);
        CHECK(slot == 1);
        REQUIRE(detached);
        REQUIRE(detached->relatedInformation);
        CHECK(detached->relatedInformation->front().location.uri == noteUri);
        draft = diagnostics->sealRendered(editor);
        REQUIRE(draft->size() == 2);
        REQUIRE(draft->back().relatedInformation);
        CHECK(draft->back().relatedInformation->front().location.uri == editorNote);
        diagnostics->setVersion(editor, 2);
    }
    diagnostics->pushDiags();
    CHECK(client.diagnosticPublications.size() == 1);
    CHECK(client.diagnosticVersions.at(editor) == 1);
    const auto& restored = diagnostics->renderedDiagnostics().at(editor);
    REQUIRE(restored.size() == 1);
    REQUIRE(restored[0].relatedInformation);
    CHECK(restored[0].relatedInformation->front().location.uri == noteUri);
    if (sealedPrefix)
        CHECK(restored.data() == previous);
    diagnostics->replaceRendered(editor, {lsp::Diagnostic{.message = "replacement"}});
    CHECK(draft->size() == 2);
    CHECK(draft->back().relatedInformation->front().location.uri == editorNote);
}

TEST_CASE("Physical rendered diagnostics reapply current aliases without mutating the cache",
          "[diagnostic-delta][formatted-diagnostic-reuse]") {
    slang::SourceManager sources;
    ClientHarness client;
    server::ServerDiagClient diagnostics(sources, client);
    diagnostics.disableDestructorPublication();
    const auto physical = URI::fromFile("/tmp/formatted-physical.sv");
    const auto notePhysical = URI::fromFile("/tmp/formatted-note.sv");
    auto opened = URI::fromFile("/tmp/formatted-alias-1.sv");
    auto noteOpened = URI::fromFile("/tmp/formatted-note-alias-1.sv");
    diagnostics.setUriResolver([&](const URI& value) {
        return value == physical ? opened : value == notePhysical ? noteOpened : value;
    });
    lsp::Diagnostic cached{.range = {{2, 3}, {2, 6}},
                           .severity = lsp::DiagnosticSeverity::Warning,
                           .message = "cached warning",
                           .relatedInformation = std::vector{lsp::DiagnosticRelatedInformation{
                               .location = {notePhysical, {{4, 1}, {4, 3}}},
                               .message = "declared here"}}};
    diagnostics.appendPhysicalRendered(physical, cached);
    diagnostics.setVersion(opened, 1);
    diagnostics.pushDiags();
    CHECK(client.getDiagnostics(opened).front().relatedInformation->front().location.uri ==
          noteOpened);
    const auto oldOpened = opened;
    diagnostics.clear(oldOpened);
    opened = URI::fromFile("/tmp/formatted-alias-2.sv");
    noteOpened = URI::fromFile("/tmp/formatted-note-alias-2.sv");
    diagnostics.appendPhysicalRendered(physical, cached);
    diagnostics.setVersion(opened, 2);
    diagnostics.pushDiags(opened);
    CHECK(client.getDiagnostics(oldOpened).empty());
    CHECK(client.diagnosticVersions.at(opened) == 2);
    CHECK(client.getDiagnostics(opened).front().relatedInformation->front().location.uri ==
          noteOpened);
    CHECK(cached.relatedInformation->front().location.uri == notePhysical);
}
