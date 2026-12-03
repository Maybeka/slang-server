// AI SLOP

#include "document/SyntaxIndexer.h"
#include "util/Converters.h"
#include "utils/ServerHarness.h"
#include <catch2/catch_test_macros.hpp>
#include <thread>

#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

using server::toRange;

TEST_CASE("Syntax indexing deep expressions preserves token and trivia order on a worker",
          "[syntax-indexer-deep-worker]") {
    using namespace slang;
    constexpr size_t operators = 4096;
    std::string source = "`define VALUE 7\nmodule deep; localparam int X = 1";
    for (size_t i = 0; i < operators; ++i)
        source += "+1";
    source += ";\n`ifndef OMIT\nint after = `VALUE;\n`else\nint disabled;\n`endif\nendmodule\n";
    SourceManager sm;
    auto tree = syntax::SyntaxTree::fromText(source, sm);
    REQUIRE(tree->diagnostics().empty());
    size_t plus = 0, ones = 0, expansions = 0, hints = 0;
    bool ordered = true, parents = true, expansionText = false;
    std::vector<std::string> disabled;
    std::exception_ptr failure;
    std::thread worker([&] {
        try {
            server::SyntaxIndexer indexer(*tree);
            size_t previous = 0;
            for (auto token : indexer.collected) {
                ordered &= token->location().offset() >= previous;
                previous = token->location().offset();
                parents &= indexer.getTokenParent(token) != nullptr;
                plus += token->rawText() == "+";
                ones += token->rawText() == "1";
            }
            expansions = indexer.macroExpansions.size();
            hints = indexer.collectedHints.size();
            for (const auto& [_, expansion] : indexer.macroExpansions)
                expansionText |= expansion.getText().find('7') != std::string::npos;
            for (auto range : indexer.disabledRegions)
                disabled.emplace_back(sm.getSourceText(range));
        }
        catch (...) {
            failure = std::current_exception();
        }
    });
    worker.join();
    if (failure)
        std::rethrow_exception(failure);
    CHECK(plus == operators);
    CHECK(ones == operators + 1);
    CHECK(ordered);
    CHECK(parents);
    CHECK(expansions == 1);
    CHECK(expansionText);
    CHECK(hints >= 1);
    REQUIRE(disabled.size() == 1);
    CHECK(disabled.front().find("int disabled;") != std::string::npos);
}

struct RegionInfo {
    lsp::Range range;
    std::string text;
};

TEST_CASE("ClientCapabilities_ExtractsSupportedFeatures") {
    auto capabilities = rfl::json::read<lsp::ClientCapabilities>(R"(
{
  "textDocument": {
    "definition": {"linkSupport": true},
    "completion": {
      "completionItem": {
        "resolveSupport": {
          "properties": ["insertText", "insertTextFormat", "textEdit"]
        }
      }
    }
  },
  "experimental": {
    "inactiveRegions": {"inactiveRegions": true}
  }
}
)");
    REQUIRE(capabilities);

    SlangLspClient::Capabilities extracted(*capabilities);
    CHECK(extracted.definitionLinksSupported);
    CHECK(extracted.completionEditResolveSupported);
    CHECK(extracted.inactiveRegionsSupported);
}

TEST_CASE("InactiveRegions_SyntaxIndexer") {
    using namespace slang;

    SourceManager sm;

    Bag options;

    auto tree = syntax::SyntaxTree::fromText(R"(
`ifdef FOO
logic a;
`else
logic b;
`endif

`undefineall

`define FOO

`ifdef FOO
logic c;
`else
logic d;
`endif

`undefineall

`define BAR
`ifdef FOO
logic e;
`elsif BAR
logic f;
`else
logic g;
`endif
logic h;
)",
                                             sm, "test", "", options);

    server::SyntaxIndexer indexer(*tree, tree->getSourceBufferIds().front());
    auto& disabled = indexer.disabledRegions;

    REQUIRE(disabled.size() >= 1);

    JsonGoldenTest golden;

    std::vector<RegionInfo> regions;
    for (auto& r : disabled) {
        regions.push_back({toRange(r, sm), std::string(sm.getSourceText(r))});
    }

    golden.record(regions);
}

TEST_CASE("InactiveRegions_ParseError") {
    using namespace slang;

    SourceManager sm;
    Bag options;

    auto tree = syntax::SyntaxTree::fromText(R"(
`ifdef ASDF
  `ASDF(width)
`endif

`
)",
                                             sm, "test", "", options);

    server::SyntaxIndexer indexer(*tree, tree->getSourceBufferIds().front());
    auto& disabled = indexer.disabledRegions;

    REQUIRE(disabled.size() == 1);
    auto text = std::string(sm.getSourceText(disabled[0]));
    CHECK(text.find("`ASDF") != std::string::npos);
}

TEST_CASE("SyntaxIndexer retains synthesized recovery tokens for context") {
    using namespace slang;

    SourceManager sm;
    Bag options;
    std::string_view text = R"(
module top;
    logic value;

    assign
    endmodule
)";
    auto tree = syntax::SyntaxTree::fromText(text, sm, "test", "", options);

    server::SyntaxIndexer indexer(*tree, tree->getSourceBufferIds().front());
    auto missing = std::ranges::find_if(indexer.collected,
                                        [](const auto* token) { return token->isMissing(); });
    REQUIRE(missing != indexer.collected.end());
    CHECK(indexer.getTokenParent(*missing) != nullptr);

    auto cursor = SourceLocation(tree->getSourceBufferIds()[0], text.find("assign\n") + 7);
    auto context = indexer.getSyntaxAt(cursor);
    REQUIRE(context);
    CHECK(context->kind == syntax::SyntaxKind::ContinuousAssign);
}

TEST_CASE("SyntaxIndexer retains editor trivia across unrelated design declarations",
          "[syntax-indexer][macro-hover]") {
    using namespace slang;
    SourceManager sm;
    const auto target = sm.assignText("editor.sv", R"(
`define ITEM logic source_value;
package editor_pkg;
    `ITEM
endpackage
`ifdef NEVER_SET
    logic disabled_tail;
`endif
)");
    const auto next = sm.assignText("unrelated.sv", "module unrelated; int other; endmodule\n");
    auto tree = syntax::SyntaxTree::fromBuffers(std::vector{target, next}, sm);
    REQUIRE(tree->diagnostics().empty());

    server::SyntaxIndexer indexer(*tree, target.id);
    REQUIRE(indexer.disabledRegions.size() == 1);
    CHECK(sm.getSourceText(indexer.disabledRegions.front()).find("disabled_tail") !=
          std::string_view::npos);
    CHECK(server::SyntaxIndexer::collectInactiveRegions(*tree, target.id) ==
          indexer.disabledRegions);
    CHECK(std::ranges::any_of(indexer.macroExpansions, [](const auto& item) {
        return item.second.getText().find("source_value") != std::string::npos;
    }));
    CHECK(std::ranges::none_of(indexer.collected, [](const auto* token) {
        return token->valueText() == "other";
    }));
}

TEST_CASE("InactiveRegions_MacroInDisabledBranch") {
    using namespace slang;

    SourceManager sm;

    Bag options;

    auto tree = syntax::SyntaxTree::fromText(R"(
`define WIDTH 8
`ifdef FOO
    logic [`WIDTH-1:0] a;
`else
    logic b;
`endif
)",
                                             sm, "test", "", options);

    server::SyntaxIndexer indexer(*tree, tree->getSourceBufferIds().front());
    auto& disabled = indexer.disabledRegions;

    // The macro usage `WIDTH should not split the disabled region
    REQUIRE(disabled.size() == 1);
    CHECK(sm.getSourceText(disabled[0]) == "\n    logic [`WIDTH-1:0] a;\n");
}

TEST_CASE("InactiveRegions_CommentsAndWhitespace") {
    using namespace slang;

    const std::string_view bodies[] = {
        "\n    logic a; // trailing comment\n    // disabled comment\n",
        "\n    // leading comment\n    logic a;\n",
        "\n    // comment only\n",
        "\n    /* comment only */\n",
        " logic a; ",
        " \t\n\n",
        "",
    };

    for (std::string_view prefix :
         {"`ifdef FOO", "`ifndef FOO\n`else", "`ifndef FOO\n`elsif BAR", "`ifdef (FOO || BAR)"}) {
        for (auto body : bodies) {
            CAPTURE(prefix, body);
            SourceManager sm;
            auto tree = syntax::SyntaxTree::fromText(
                "// preceding comment\n" + std::string(prefix) + std::string(body) + "`endif\n",
                sm);
            server::SyntaxIndexer indexer(*tree, tree->getSourceBufferIds().front());
            const auto regionsOnly = server::SyntaxIndexer::collectInactiveRegions(
                *tree, tree->getSourceBufferIds().front());
            REQUIRE(regionsOnly.size() == indexer.disabledRegions.size());
            if (!regionsOnly.empty()) {
                CHECK(regionsOnly.front().start() == indexer.disabledRegions.front().start());
                CHECK(regionsOnly.front().end() == indexer.disabledRegions.front().end());
            }

            if (body.empty()) {
                CHECK(indexer.disabledRegions.empty());
            }
            else {
                REQUIRE(indexer.disabledRegions.size() == 1);
                CHECK(sm.getSourceText(indexer.disabledRegions[0]) == body);
            }

            CHECK(std::ranges::none_of(indexer.collected, [](const auto* token) {
                return token->kind == parsing::TokenKind::Placeholder;
            }));
        }
    }
}

TEST_CASE("InactiveRegions_NestedDirectivesMerged") {
    using namespace slang;

    SourceManager sm;
    Bag options;

    auto tree = syntax::SyntaxTree::fromText(R"(
`ifdef TOOL_A
    `ifndef FLAG_X
       `define RESULT
    `endif
`elsif TOOL_B
    `ifndef FLAG_X
       `define RESULT
    `endif
`elsif TOOL_C
    `ifndef FLAG_X
       `define RESULT
    `endif
`endif
)",
                                             sm, "test", "", options);

    server::SyntaxIndexer indexer(*tree, tree->getSourceBufferIds().front());
    auto& disabled = indexer.disabledRegions;

    // Each disabled branch is its own region (the `elsif lines between
    // them are evaluated condition checks and should not be greyed out).
    // Each region should include the full inner `ifndef/`endif block.
    REQUIRE(disabled.size() == 3);
    for (auto& region : disabled) {
        auto text = std::string(sm.getSourceText(region));
        CHECK(text.find("`ifndef FLAG_X") != std::string::npos);
        CHECK(text.find("`endif") != std::string::npos);
    }
}

TEST_CASE("InactiveRegions_Document") {
    ServerHarness server;
    JsonGoldenTest golden;

    auto header = server.openFile("foo.svh", "`define FOO\n");
    auto doc = server.openFile("test.sv", R"(
module top;
`ifdef FOO
    logic[2:0] a;
`else
    logic b;
`endif

`define BAR
`define BAZ

`ifndef BAR
    bit[2:0] c[13];
`elsif BAZ
    int d;
`else
    int e;
`endif
endmodule

`ifdef A logic foo; `else logic bar; `endif

`include "foo.svh"

`ifdef FOO
    logic[7:0] foot;
`else
    logic[7:0] bart;
`endif
)");

    auto& sm = server.sourceManager();
    auto& syntaxes = doc.doc->getAnalysis()->syntaxes;

    std::vector<RegionInfo> regions;
    regions.reserve(syntaxes.disabledRegions.size());
    for (auto& r : syntaxes.disabledRegions) {
        regions.push_back({toRange(r, sm), std::string(sm.getSourceText(r))});
    }

    golden.record(regions);
}

TEST_CASE("Sequential diagnostic fallback resolves inactive regions with the same analysis",
          "[background][lifecycle]") {
    struct Harness : ServerHarness {
        using SlangServer::runBackgroundWork;
    } server;
    server.client.capabilities.inactiveRegionsSupported = true;
    const std::string branches =
        "module top;\n`ifdef SELECT\n    int selected;\n`else\n    int other;\n`endif\n"
        "    missing_type value;\nendmodule\n";
    auto doc = server.openFile("inactive_fallback.sv", branches);
    const auto initial = server.client.getInactiveRegions(doc.m_uri);
    REQUIRE_FALSE(initial.empty());
    // Direct design targets decline isolated diagnostics before using the worker.
    server.enableIsolatedDiagnostics("/unused-diagnostic-worker");
    const std::string edited = "`define SELECT\n" + branches;
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = doc.m_uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = edited}}});
    size_t resolutions = 0;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        resolutions += phase == "before owner resolution" ||
                       phase == "before cached owner resolution";
    });
    server.runBackgroundWork(ctx);
    CHECK(resolutions == 1);
    CHECK(server.client.diagnosticVersions.at(doc.m_uri) == 2);
    CHECK(doc.doc->textMatches(edited));
    REQUIRE(std::ranges::any_of(doc.getDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.message.find("missing_type") != std::string::npos;
    }));
    const auto regions = server.client.getInactiveRegions(doc.m_uri);
    REQUIRE_FALSE(regions.empty());
    CHECK(regions != initial);
    CHECK(regions == doc.getInactiveRegions());
}

TEST_CASE("Configured full diagnostics publish inactive regions without building query indexes",
          "[background][lifecycle]") {
    ServerHarness server("background_build");
    server.client.capabilities.inactiveRegionsSupported = true;
    auto child = server.openFile("submodule.sv");
    REQUIRE(server.m_driver->comp);
    auto previous = child.doc->getText();
    previous.remove_suffix(1);
    std::string edited(previous);
    edited.insert(edited.find("endmodule"), "`ifdef DEFAULT_WIDTH\n    logic active_branch;\n"
                                          "`else\n    logic inactive_branch;\n`endif\n");
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = child.m_uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = edited}}});
    size_t queryIndexes = 0, syntaxPasses = 0;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        queryIndexes += phase == "before analysis construction";
        syntaxPasses += phase == "after collecting syntax-only inactive regions";
    });
    server.m_driver->runPendingDiagnostics(ctx);
    CHECK(queryIndexes == 0);
    CHECK(syntaxPasses == 1);
    CHECK_FALSE(child.doc->hasAnalysis());
    CHECK(child.doc->textMatches(edited));
    CHECK(server.client.diagnosticVersions.at(child.m_uri) == 2);
    CHECK(std::ranges::any_of(child.getDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.message.find("instance width differs") != std::string::npos;
    }));

    const auto actual = server.client.getInactiveRegions(child.m_uri);
    REQUIRE_FALSE(actual.empty());
    std::vector<lsp::Range> expected;
    auto analysis = child.doc->getAnalysis();
    for (const auto& range : analysis->syntaxes.disabledRegions)
        expected.push_back(toRange(range, server.sourceManager()));
    CHECK(actual == expected);
}
