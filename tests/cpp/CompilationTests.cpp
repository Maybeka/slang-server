#include "ast/ServerCompilationAnalysis.h"
#include "ServerDiagClient.h"
#include <atomic>
#include <thread>
#include <fstream>
#include "slang/util/OS.h"
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "lsp/LspTypes.h"
#include "utils/ServerHarness.h"
#include <catch2/generators/catch_generators.hpp>
#include <cstdlib>
#include "slang/ast/RetiredScopeNameStorage.h"
#include "slang/diagnostics/DeclarationsDiags.h"
#include "slang/diagnostics/LookupDiags.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/util/BumpAllocator.h"

TEST_CASE("Recycled compilation storage preserves typed allocation lifetimes", "[compilation]") {
    struct alignas(16) Entry {
        explicit Entry(size_t& live) : live(live) { ++live; }
        ~Entry() { --live; }
        size_t& live;
        std::byte padding[1008];
    };

    size_t live = 0;
    auto previous = std::make_unique<slang::TypedBumpAllocator<Entry>>();
    for (size_t i = 0; i < 1500; ++i)
        previous->emplace(live);
    CHECK(live == 1500);

    {
        slang::BumpAllocator::SegmentReuse storage;
        previous.reset();
        CHECK(live == 0);
        CHECK_FALSE(storage.reusedStorage());

        storage.beginReplacement();
        slang::TypedBumpAllocator<Entry> replacement;
        auto* first = replacement.emplace(live);
        for (size_t i = 1; i < 1400; ++i)
            replacement.emplace(live);
        CHECK(reinterpret_cast<uintptr_t>(first) % alignof(Entry) == 0);
        CHECK(storage.reusedStorage());

        size_t visited = 0;
        replacement.visitAll([&](const Entry& entry) {
            REQUIRE(&entry.live == &live);
            ++visited;
        });
        CHECK(visited == live);
    }
    CHECK(live == 0);

    {
        auto cancelled = std::make_unique<slang::TypedBumpAllocator<Entry>>();
        for (size_t i = 0; i < 1400; ++i)
            cancelled->emplace(live);
        slang::BumpAllocator::SegmentReuse storage;
        cancelled.reset();
        CHECK_FALSE(storage.reusedStorage());
        // Abandon the replacement before consuming the retired storage.
    }
    CHECK(live == 0);
}

TEST_CASE("Reused name table storage starts empty and belongs to one replacement",
          "[compilation][retired-scope-name-storage]") {
    const auto model = [](std::string_view source) {
        auto compilation = std::make_unique<slang::ast::Compilation>();
        compilation->addSyntaxTree(slang::syntax::SyntaxTree::fromText(source));
        return compilation;
    };
    auto previous = model("module top; logic retired_name; endmodule");
    REQUIRE(previous->getRoot().topInstances.front()->body.find("retired_name"));

    auto retained = model("module top; logic retained_name; endmodule");
    const auto& retainedBody = retained->getRoot().topInstances.front()->body;
    const auto* retainedName = retainedBody.find("retained_name");
    REQUIRE(retainedName);

    {
        slang::ast::RetiredScopeNameStorage storage(*previous);
        previous.reset();
        CHECK_FALSE(storage.reusedStorage());
        CHECK(retainedBody.find("retained_name") == retainedName);

        storage.beginReplacement();
        auto replacement = model("module top; logic new_name; endmodule");
        const auto& body = replacement->getRoot().topInstances.front()->body;
        CHECK(body.find("new_name"));
        CHECK_FALSE(body.find("retired_name"));
        CHECK_FALSE(body.find("retained_name"));
        CHECK(storage.reusedStorage());
    }
    CHECK(retainedBody.find("retained_name") == retainedName);
}

TEST_CASE("SetBuildFile") {
    ServerHarness server("comp_repo");

    server.setBuildFile("cpu_design.f");

    server.openFile("cpu.sv");

    auto scope = server.getScope("");

    CHECK(scope.size() > 0);
}

TEST_CASE("SetTopLevel") {
    ServerHarness server("comp_repo");

    auto hdl = server.openFile("cpu.sv");

    server.setTopLevel(std::string{hdl.m_uri.getPath()});

    auto scope = server.getScope("");

    CHECK(scope.size() > 0);
}

TEST_CASE("Instance index preserves design occurrences under generate and bind", "[instance-index]") {
    const bool deferLeaves = GENERATE(false, true);
    slang::SourceManager sources;
    slang::ast::Compilation compilation;
    compilation.addSyntaxTree(slang::syntax::SyntaxTree::fromText(R"(
        module leaf; endmodule
        module monitor; endmodule
        interface link_if; endinterface
        module top;
            link_if links[1:0]();
            for (genvar i = 0; i < 2; ++i) begin : branch
                leaf item();
            end
            if (0) begin : inactive
                leaf missing();
            end
            initial begin : procedural
                automatic int counter = 0;
            end
        endmodule
        bind leaf monitor observer();
    )", sources));
    InstanceIndexer index;
    index.reset(&compilation.getRoot(), {}, deferLeaves);
    auto paths = [&](std::string_view name) {
        auto found = index.moduleToInstances.find(name);
        REQUIRE(found != index.moduleToInstances.end());
        std::vector<std::string> result;
        for (const auto* instance : found->second)
            result.push_back(instance->getHierarchicalPath());
        return result;
    };
    CHECK(paths("leaf") == std::vector<std::string>{"top.branch[0].item", "top.branch[1].item"});
    CHECK(paths("monitor") == std::vector<std::string>{"top.branch[0].item.observer",
                                                      "top.branch[1].item.observer"});
    CHECK(paths("link_if") == std::vector<std::string>{"top.links[0]", "top.links[1]"});
    CHECK_FALSE(std::ranges::any_of(compilation.getSemanticDiagnostics(),
                                  [](const auto& diagnostic) { return diagnostic.isError(); }));
}

TEST_CASE("Instance indexing can leave leaf scopes pending for semantic analysis",
          "[instance-index]") {
    const bool deferLeaves = GENERATE(false, true);
    slang::SourceManager sources;
    slang::ast::Compilation compilation;
    compilation.addSyntaxTree(slang::syntax::SyntaxTree::fromText(R"(
        module leaf(value);
            input logic value;
            logic [3:0] bad;
            initial bad = missing_signal;
        endmodule
        module top;
            leaf first(1'b0), second(1'b1);
        endmodule
    )", sources));

    const auto& root = compilation.getRoot();
    InstanceIndexer index;
    index.reset(&root, {}, deferLeaves);
    const auto& leaves = index.moduleToInstances.at("leaf");
    REQUIRE(leaves.size() == 2);
    CHECK(leaves[0]->getHierarchicalPath() == "top.first");
    CHECK(leaves[1]->getHierarchicalPath() == "top.second");
    CHECK(leaves[0]->body.isUnelaboratedHierarchyLeaf() == deferLeaves);
    CHECK(leaves[1]->body.isUnelaboratedHierarchyLeaf() == deferLeaves);

    CHECK(std::ranges::any_of(compilation.getSemanticDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.isError();
    }));
    CHECK_FALSE(leaves[0]->body.isUnelaboratedHierarchyLeaf());
}

TEST_CASE("Instance indexing keeps incomplete instantiations in the live hierarchy",
          "[instance-index]") {
    const bool deferLeaves = GENERATE(false, true);
    slang::SourceManager sources;
    slang::ast::CompilationOptions options;
    options.topModules = {"top"};
    slang::ast::Compilation compilation{slang::Bag{options}};
    compilation.addSyntaxTree(slang::syntax::SyntaxTree::fromText(R"(
        module leaf; endmodule
        module mid;
            leaf unfinished;
        endmodule
        module generated;
            if (1) begin : branch
                leaf unfinished_in_generate;
            end
        endmodule
        module top;
            mid dut();
            generated gen();
        endmodule
    )", sources));

    InstanceIndexer index;
    index.reset(&compilation.getRoot(), {}, deferLeaves);
    const auto& leaves = index.moduleToInstances.at("leaf");
    REQUIRE(leaves.size() == 2);
    CHECK(leaves[0]->getHierarchicalPath() == "top.dut.unfinished");
    CHECK(leaves[1]->getHierarchicalPath() == "top.gen.branch.unfinished_in_generate");
    CHECK(std::ranges::count_if(compilation.getSemanticDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.code == slang::diag::InstanceMissingParens;
    }) == 2);
}

TEST_CASE("Instance indexing leaves hierarchy-free generate blocks for semantic analysis",
          "[instance-index]") {
    const bool deferLeaves = GENERATE(false, true);
    slang::SourceManager sources;
    slang::ast::Compilation compilation;
    compilation.addSyntaxTree(slang::syntax::SyntaxTree::fromText(R"(
        module leaf; endmodule
        module top;
            typedef logic word_t;
            if (1) begin : data_only
                word_t value = missing_signal;
            end
            if (1) begin : contains_child
                leaf child();
            end
        endmodule
    )", sources));

    const auto& root = compilation.getRoot();
    InstanceIndexer index;
    index.reset(&root, {}, deferLeaves);
    const auto& leaves = index.moduleToInstances.at("leaf");
    REQUIRE(leaves.size() == 1);
    CHECK(leaves[0]->getHierarchicalPath() == "top.contains_child.child");

    const auto* block = root.topInstances.front()->body.find("data_only");
    REQUIRE(block);
    const auto& generate = block->as<slang::ast::GenerateBlockSymbol>();
    CHECK(generate.isUnelaboratedHierarchyLeaf() == deferLeaves);
    CHECK(std::ranges::any_of(compilation.getSemanticDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.code == slang::diag::UndeclaredIdentifier;
    }));
    CHECK_FALSE(generate.isUnelaboratedHierarchyLeaf());
}

TEST_CASE("Instance indexing defers inactive generate subtrees outside lint mode",
          "[instance-index]") {
    const bool deferLeaves = GENERATE(false, true);
    const bool checkUninstantiated = GENERATE(false, true);
    slang::SourceManager sources;
    slang::ast::CompilationOptions options;
    options.topModules = {"top"};
    if (checkUninstantiated)
        options.flags |= slang::ast::CompilationFlags::CheckUninstantiated;
    slang::ast::Compilation compilation{slang::Bag{options}};
    compilation.addSyntaxTree(slang::syntax::SyntaxTree::fromText(R"(
        module leaf; endmodule
        module top;
            leaf live_child();
            if (0) begin : inactive
                missing missing_child();
                if (1) begin : nested
                    leaf hidden_child();
                end
            end
        endmodule
    )", sources));

    const auto& root = compilation.getRoot();
    InstanceIndexer index;
    index.reset(&root, {}, deferLeaves);
    const auto& leaves = index.moduleToInstances.at("leaf");
    REQUIRE(leaves.size() == 1);
    CHECK(leaves[0]->getHierarchicalPath() == "top.live_child");
    const auto* member = root.topInstances.front()->body.find("inactive");
    REQUIRE(member);
    const auto& inactive = member->as<slang::ast::GenerateBlockSymbol>();
    REQUIRE(inactive.getFirstMember());
    CHECK((inactive.getFirstMember()->kind == slang::ast::SymbolKind::DeferredMember) ==
          (deferLeaves && !checkUninstantiated));
    CHECK(std::ranges::any_of(compilation.getSemanticDiagnostics(), [](const auto& diagnostic) {
        return diagnostic.code == slang::diag::UnknownModule;
    }) == checkUninstantiated);
}

TEST_CASE("ServerStateSwitching") {
    ServerHarness server("comp_repo");

    auto hdl = server.openFile("cpu.sv");

    server.setTopLevel(std::string{hdl.m_uri.getPath()});
    CHECK(server.getScope("").size() > 0);

    server.setBuildFile("cpu_design.f");
    CHECK(server.getScope("").size() > 0);

    server.setBuildFile("");
    CHECK(server.getScope("").size() == 0);
}

TEST_CASE("ModifyOutOfCompilation") {
    ServerHarness server("comp_repo");
    server.setBuildFile("cpu_design.f");

    auto scope = server.getScope("");

    CHECK(scope.size() > 0);

    auto hdl = server.openFile("alu.sv");

    scope = server.getScope("");

    CHECK(scope.size() > 0);

    hdl.append("   ");

    auto tree = hdl.getSymbolTree();

    CHECK(tree.size() > 0);
}

TEST_CASE("SpamModifyCompilation") {
    ServerHarness server("comp_repo");
    server.loadConfig(Config{.indexGlobs = {std::vector<std::string>{"*.sv"}}});
    server.setBuildFile("cpu_design.f");

    auto scope = server.getScope("");
    CHECK(scope.size() > 0);

    // If file doesn't end in newline, buffer validation will fail
    auto hdl = server.openFile("memory_controller.sv");

    for (int i = 0; i < 10; i++) {
        hdl.insert(10, "   ");
        hdl.save();
    }
}

TEST_CASE("CompilationGotos") {
    ServerHarness server("comp_repo");

    // Open the CPU module and test goto definition for ALU instantiation
    auto hdl = server.openFile("cpu.sv");

    // Test goto definition in explore mode - look for ALU module reference
    auto cursor = hdl.after("alu_inst");
    lsp::DefinitionParams params{.textDocument = {.uri = hdl.m_uri},
                                 .position = cursor.getPosition()};

    // Should find the definition in explore mode
    CHECK(server.hasDefinition(params));

    // Set buildfile to get full compilation context with all modules
    server.setBuildFile("cpu_design.f");

    // Should still find the definition with buildfile (Open docs should be copied over, reparsed
    // with new options)
    CHECK(server.hasDefinition(params));

    // Unset buildfile (go back to explore mode)
    server.setBuildFile("");

    // Should still work in explore mode
    CHECK(server.hasDefinition(params));
}

TEST_CASE("CompilationDiags") {
    ServerHarness server("");

    // Create a test file with some intentional syntax/semantic errors
    auto testContent = R"(
module test_diag;
    logic clk;
    undeclared_type signal; // This should cause a diagnostic

    // Missing semicolon should cause syntax error
    logic reset

    // Using undeclared signal
    assign signal = unknown_signal;
endmodule
)";

    auto hdl = server.openFile("test_diag.sv", testContent);
    hdl.save();

    // Test diagnostics in explore mode
    auto exploreDiags = hdl.getDiagnostics();
    CHECK(exploreDiags.size() > 0); // Should have some diagnostics

    // Set buildfile to get full compilation context
    server.setBuildFile("test1.f");

    // Buildfile mode might clear syntax errors (this is expected behavior)
    // The important thing is that the diagnostic client transitions modes properly

    // Unset buildfile (go back to explore mode)
    server.setBuildFile("");

    // Test diagnostics after unsetting buildfile - should restore explore mode diagnostics
    auto postBuildDiags = hdl.getDiagnostics();
    CHECK(postBuildDiags.size() > 0); // Should have diagnostics restored in explore mode
}

namespace {
const std::string modelOriginal =
    "module leaf #(parameter W=8); logic [W-1:0] old_value; endmodule\n"
    "module model_top; leaf #(.W(8)) left(); leaf #(.W(16)) right(); endmodule\n";
const std::string modelEdited =
    "module leaf #(parameter W=8); logic [W-1:0] newest_value; endmodule\n"
    "module model_top; leaf #(.W(8)) left(); leaf #(.W(16)) right(); endmodule\n";
std::string nativeModelDiagnostics(const std::string& file, const std::string& text) {
    ServerHarness native;
    auto doc = native.openFile(file, text);
    native.setTopLevel(std::string(doc.m_uri.getPath()));
    return rfl::json::write(native.client.getDiagnostics(doc.m_uri));
}
void changeModel(ServerHarness& server, const URI& uri, int version, const std::string& text) {
    server.SlangServer::onDocDidChange(
        {.textDocument = {.version = version, .uri = uri},
         .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text}}});
}
} // namespace

TEST_CASE("Full model cancellation publishes no partial indexes or frozen selections",
          "[model-cancellation]") {
    const auto expected = nativeModelDiagnostics("model_cancel.sv", modelEdited);
    const std::vector<std::string> boundaries = {
        "during full-model module indexing",     "during full-model syntax discovery",
        "before full-model library import",      "after full-model library import",
        "before full-model syntax installation", "after full-model syntax installation",
        "before full-model root binding",        "after full-model root binding",
        "during full-model instance indexing",   "after full-model instance indexing",
        "during full-model active selection",    "during full-model frozen selection",
        "after full-model frozen selection",     "before full-model publication"};
    for (const auto& boundary : boundaries) {
        DYNAMIC_SECTION(boundary) {
            ServerHarness server;
            auto doc = server.openFile("model_cancel.sv", modelOriginal);
            server.setTopLevel(std::string(doc.m_uri.getPath()));
            auto& comp = *server.m_driver->comp;
            REQUIRE(comp.setActiveInstance("model_top.right"));
            size_t callbacks = 0;
            comp.configureFrozenInstances({"model_top.right"}, 1024 * 1024, {},
                                          [&](const auto&) { ++callbacks; });
            auto before = comp.createActiveDesignContext({});
            auto original = before.retainCompilation();
            auto selections = rfl::json::write(comp.frozenInstances()->selections());
            const auto publications = server.client.diagnosticPublications.size();
            changeModel(server, doc.m_uri, 2, modelEdited);
            lsp::RequestContext ctx("textDocument/hover", 91);
            size_t visited = 0;
            ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
                if (phase == boundary &&
                    ++visited == (boundary == "during full-model instance indexing" ? 2 : 1))
                    ctx.cancel();
            });
            CHECK_THROWS_AS(comp.createActiveDesignContext({}, ctx), lsp::RequestCancelled);
            CHECK(ctx.isCancelled());
            CHECK(callbacks == 1);
            CHECK(server.client.diagnosticPublications.size() == publications);
            CHECK(rfl::json::write(comp.frozenInstances()->selections()) == selections);
            // Held public contexts still own a coherent previous compilation.
            REQUIRE(before.getAnalysis().instances.moduleToInstances.at("leaf").size() == 2);
            CHECK(before.retainCompilation() == original);
            auto current = comp.createActiveDesignContext({});
            CHECK(current.retainCompilation() != original);
            CHECK(callbacks == 2);
            auto scope = rfl::json::write(comp.getScope("model_top.right"));
            CHECK(scope.find("newest_value") != std::string::npos);
            CHECK(scope.find("old_value") == std::string::npos);
            auto selected = comp.getActiveInstance("leaf");
            REQUIRE(selected);
            CHECK(selected->instPath == "model_top.right");
            server.m_driver->runPendingDiagnostics();
            CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expected);
        }
    }
}

TEST_CASE("Full model refresh forwards cancellation into syntax and retries latest text",
          "[model-cancellation]") {
    const auto expected = nativeModelDiagnostics("model_syntax_cancel.sv", modelEdited);
    ServerHarness server;
    server.loadConfig(Config{.experimentalCooperativeAnalysis = true});
    auto doc = server.openFile("model_syntax_cancel.sv", modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    auto& comp = *server.m_driver->comp;
    auto original = comp.createActiveDesignContext({}).retainCompilation();
    auto edited = modelEdited;
    edited.insert(edited.find("logic"), std::string(20000, ' ') + "\n");
    changeModel(server, doc.m_uri, 2, edited);
    lsp::RequestContext ctx("textDocument/hover", 92);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "during disposable syntax parsing")
            ctx.cancel();
    });
    CHECK_THROWS_AS(comp.createActiveDesignContext({}, ctx), lsp::RequestCancelled);
    CHECK(ctx.isCancelled());
    changeModel(server, doc.m_uri, 3, modelEdited);
    auto current = comp.createActiveDesignContext({}).retainCompilation();
    CHECK(current != original);
    CHECK(rfl::json::write(comp.getScope("model_top.left")).find("newest_value") !=
          std::string::npos);
    server.m_driver->runPendingDiagnostics();
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expected);
}

TEST_CASE("Canceled frozen instance configuration leaves the previous selection intact",
          "[model-cancellation]") {
    ServerHarness server;
    auto doc = server.openFile("model_config_cancel.sv", modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    auto& comp = *server.m_driver->comp;
    size_t callbacks = 0;
    comp.configureFrozenInstances({"model_top.left"}, 1024 * 1024, {},
                                  [&](const auto&) { ++callbacks; });
    const auto before = rfl::json::write(comp.frozenInstances()->selections());
    lsp::RequestContext ctx("workspace/executeCommand", 93);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before frozen instance configuration publication")
            ctx.cancel();
    });
    CHECK_THROWS_AS(comp.configureFrozenInstances(
                        {"model_top.right"}, 1024 * 1024, {}, [&](const auto&) { ++callbacks; }, {},
                        ctx),
                    lsp::RequestCancelled);
    CHECK(callbacks == 1);
    CHECK(rfl::json::write(comp.frozenInstances()->selections()) == before);
    CHECK(comp.frozenInstances()->selected("model_top.left"));
    CHECK_FALSE(comp.frozenInstances()->selected("model_top.right"));
}

TEST_CASE("Canceled full model diagnostics retain publication then diagnose and repair latest text",
          "[model-cancellation]") {
    auto broken = modelEdited;
    broken.replace(broken.find("logic [W-1:0]"), std::string("logic [W-1:0]").size(),
                   "missing_type");
    const auto expectedBroken = nativeModelDiagnostics("model_diagnostics.sv", broken);
    const auto expectedFixed = nativeModelDiagnostics("model_diagnostics.sv", modelEdited);
    CHECK(expectedBroken != expectedFixed);
    ServerHarness server;
    auto doc = server.openFile("model_diagnostics.sv", modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    const auto old = rfl::json::write(server.client.getDiagnostics(doc.m_uri));
    const auto publications = server.client.diagnosticPublications.size();
    changeModel(server, doc.m_uri, 2, broken);
    lsp::RequestContext ctx("server/diagnostics", 94);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before full-model publication")
            ctx.cancel();
    });
    CHECK_THROWS_AS(server.m_driver->runPendingDiagnostics(ctx), lsp::RequestCancelled);
    CHECK(server.client.diagnosticPublications.size() == publications);
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == old);
    server.m_driver->runPendingDiagnostics();
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expectedBroken);
    changeModel(server, doc.m_uri, 3, modelEdited);
    server.m_driver->runPendingDiagnostics();
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expectedFixed);
}

namespace {
std::string manySemanticMethods(int count = 1600) {
    std::string text = "package many; class C;\n";
    for (int i = 0; i < count; ++i)
        text += "function int f" + std::to_string(i) + "(); return " + std::to_string(i) +
                "; endfunction\n";
    text += "endclass endpackage\nmodule top; many::C obj; initial begin obj=new; "
            "$display(obj.f" + std::to_string(count - 1) + "()); end endmodule\n";
    return text;
}
} // namespace

TEST_CASE("Retired storage is reused for one completed diagnostic followup",
          "[model-cancellation][retired-segments]") {
    const std::string filename = "retired_segments.sv";
    const auto original = manySemanticMethods(8000);
    auto discarded = original;
    discarded.replace(discarded.find("return 7999;"), 12, "return discarded_value;");
    auto latest = original;
    latest.replace(latest.find("return 7999;"), 12, "return latest_value;");
    const auto expected = nativeModelDiagnostics(filename, latest);

    ServerHarness server;
    server.loadConfig(Config{.experimentalCooperativeAnalysis = true});
    auto doc = server.openFile(filename, original);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    server.m_driver->comp->prepareDiagnostics({});
    // Start with the same committed state as a successful certified local publication.
    server.m_driver->publishCertifiedLocalDiagnostics(doc.m_uri, false);

    const auto tracePath = std::filesystem::temp_directory_path() /
        ("slang-retired-segments-" + std::to_string(slang::OS::getpid()) + ".tsv");
    std::filesystem::remove(tracePath);
    std::optional<std::string> previousTrace;
    if (const auto* value = std::getenv("SLANG_UVM_PHASE_TRACE"))
        previousTrace = value;
    setenv("SLANG_UVM_PHASE_TRACE", tracePath.c_str(), 1);
    auto cleanup = slang::ScopeGuard([&] {
        if (previousTrace)
            setenv("SLANG_UVM_PHASE_TRACE", previousTrace->c_str(), 1);
        else
            unsetenv("SLANG_UVM_PHASE_TRACE");
        std::filesystem::remove(tracePath);
    });
    auto readTrace = [&] {
        std::ifstream stream(tracePath);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    };
    constexpr auto reuse = "\tretired-model-segments-reused\t";
    constexpr auto followup = "\tretired-model-followup-segments-reused\t";
    constexpr auto nameStorage = "\tretired-scope-name-storage-reused\t";
    auto run = [&] {
        server.m_driver->runPendingDiagnostics(
            lsp::RequestContext("background/diagnostics", std::nullopt));
    };
    auto cancelAndReplace = [&](int cancelledVersion, std::string_view event) {
        const auto before = readTrace().size();
        const auto publications = server.client.diagnosticPublications.size();
        lsp::RequestContext attempt("background/diagnostics", std::nullopt);
        attempt.setCheckpointObserverForTesting([&](std::string_view phase) {
            if (phase == "before full-model publication") {
                changeModel(server, doc.m_uri, cancelledVersion + 1, latest);
                attempt.cancelForContentChange();
            }
        });
        REQUIRE_THROWS_AS(server.m_driver->runPendingDiagnostics(attempt), lsp::RequestCancelled);
        CHECK(attempt.isContentModified());
        CHECK(server.client.diagnosticPublications.size() == publications);
        const auto cancelledTrace = readTrace();
        REQUIRE(cancelledTrace.find(event, before) != std::string::npos);

        run();
        CHECK(server.client.diagnosticVersions.at(doc.m_uri) == cancelledVersion + 1);
        const auto text = server.getDoc(doc.m_uri)->getText();
        REQUIRE(text.size() == latest.size() + 1);
        CHECK(text.back() == '\0');
        CHECK(text.substr(0, latest.size()) == latest);
        CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expected);
        const auto trace = readTrace();
        CHECK(trace.find(reuse, cancelledTrace.size()) == std::string::npos);
        CHECK(trace.find(followup, cancelledTrace.size()) == std::string::npos);
        CHECK(trace.find(nameStorage, cancelledTrace.size()) == std::string::npos);
    };

    changeModel(server, doc.m_uri, 2, discarded);
    SECTION("Cancellation before the first full model commits") {
        cancelAndReplace(2, reuse);
    }
    SECTION("A completed rebuild transfers storage to its immediate successor") {
        run();
        const auto firstTrace = readTrace();
        REQUIRE(firstTrace.find(reuse) != std::string::npos);
        changeModel(server, doc.m_uri, 3, latest);
        run();
        CHECK(server.client.diagnosticVersions.at(doc.m_uri) == 3);
        CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expected);
        const auto nextTrace = readTrace();
        REQUIRE(nextTrace.find(followup, firstTrace.size()) != std::string::npos);
        CHECK(nextTrace.find(nameStorage, firstTrace.size()) == std::string::npos);
        changeModel(server, doc.m_uri, 4, original);
        run();
        CHECK(server.client.diagnosticVersions.at(doc.m_uri) == 4);
        CHECK(readTrace().find(followup, nextTrace.size()) == std::string::npos);
    }
    SECTION("Cancellation consumes the one followup") {
        run();
        changeModel(server, doc.m_uri, 3, original);
        cancelAndReplace(3, followup);
    }
}

TEST_CASE("Private complete semantic cancellation retains model and native diagnostic baseline",
          "[semantic-cancellation]") {
    auto originalText = manySemanticMethods();
    auto broken = originalText;
    broken.replace(broken.find("return 1599;"), std::string("return 1599;").size(),
                   "return missing_user_value;");
    const auto expectedBroken = nativeModelDiagnostics("semantic_cancel.sv", broken);
    const auto expectedFixed = nativeModelDiagnostics("semantic_cancel.sv", originalText);
    CHECK(expectedBroken != expectedFixed);
    for (const auto& boundary :
         {"during private full-design semantics", "after private full-design semantics",
          "after private full-design diagnostics"}) {
        DYNAMIC_SECTION(boundary) {
            ServerHarness server;
            server.loadConfig(Config{.experimentalCooperativeAnalysis = true});
            auto doc = server.openFile("semantic_cancel.sv", originalText);
            server.setTopLevel(std::string(doc.m_uri.getPath()));
            auto& comp = *server.m_driver->comp;
            auto original = comp.createActiveDesignContext({}).retainCompilation();
            const auto oldDiagnostics = rfl::json::write(server.client.getDiagnostics(doc.m_uri));
            const auto publications = server.client.diagnosticPublications.size();
            changeModel(server, doc.m_uri, 2, broken);
            lsp::RequestContext ctx("server/diagnostics", 95);
            size_t visits = 0;
            std::shared_ptr<slang::ast::Compilation> observed;
            ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
                if (phase != boundary)
                    return;
                ++visits;
                if (std::string_view(boundary) == "during private full-design semantics" &&
                    visits < 3)
                    return;
                // During candidate work, reentrant discovery sees the old coherent model.
                observed = comp.createActiveDesignContext({}).retainCompilation();
                ctx.cancel();
            });
            CHECK_THROWS_AS(server.m_driver->runPendingDiagnostics(ctx), lsp::RequestCancelled);
            REQUIRE(observed);
            CHECK(observed == original);
            CHECK(server.client.diagnosticPublications.size() == publications);
            CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == oldDiagnostics);
            server.m_driver->runPendingDiagnostics();
            CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expectedBroken);
            changeModel(server, doc.m_uri, 3, originalText);
            server.m_driver->runPendingDiagnostics();
            CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expectedFixed);
        }
    }
}

TEST_CASE("Private semantic preparation reuses a completed current model",
          "[semantic-cancellation]") {
    ServerHarness server;
    auto doc = server.openFile("semantic_ready.sv", modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    auto& comp = *server.m_driver->comp;
    auto before = comp.createActiveDesignContext({}).retainCompilation();
    lsp::RequestContext ctx("server/diagnostics", 96);
    size_t constructions = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "during full-model module indexing")
            ++constructions;
    });
    comp.prepareDiagnostics(ctx);
    CHECK(comp.createActiveDesignContext({}).retainCompilation() == before);
    CHECK(constructions == 0);
}

TEST_CASE("Configured native model indexes and binds the same unit syntax",
          "[native-unit][model-cancellation]") {
    ServerHarness server("background_build");
    auto& model = *server.m_driver->comp;
    lsp::RequestContext ctx("server/diagnostics", 97);
    size_t syntaxReads = 0;
    size_t indexed = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before native compilation-unit syntax lookup")
            ++syntaxReads;
        else if (phase == "during full-model module indexing")
            ++indexed;
    });
    model.invalidate();
    auto design = model.createActiveDesignContext({}, ctx);
    CHECK(indexed > 1);
    CHECK(syntaxReads == indexed);
    const auto& analysis = design.getAnalysis();
    const auto trees = analysis.compilation.getSyntaxTrees();
    CHECK(trees.size() == indexed);
    std::vector<slang::BufferID> expected;
    for (const auto& tree : trees)
        for (auto id : tree->getSourceBufferIds())
            if (std::ranges::find(expected, id) == expected.end())
                expected.push_back(id);
    CHECK(std::ranges::equal(analysis.inputSourceBuffers(), expected));
}

TEST_CASE("Shallow compilation installs each dependency once in first-seen order") {
    slang::SourceManager sm;
    auto root = slang::syntax::SyntaxTree::fromText("package root_pkg; endpackage", sm);
    auto a = slang::syntax::SyntaxTree::fromText("package a_pkg; endpackage", sm);
    auto b = slang::syntax::SyntaxTree::fromText("package b_pkg; endpackage", sm);
    const std::vector inputs{b, root, a, b, a};
    server::ShallowCompilation compilation(sm, root, slang::Bag{}, inputs, nullptr, {}, true);
    auto installed = compilation.getCompilation()->getSyntaxTrees();
    CHECK(std::ranges::equal(installed, std::vector{root, b, a}));
    CHECK(compilation.getSemanticDiagnostics().empty());
}

TEST_CASE("Full model binds the same trees it indexes for editor documents", "[model-cancellation]") {
    ServerHarness server;
    auto first = server.openFile("editor_model_first.sv", "module first; endmodule\n");
    auto second = server.openFile("editor_model_second.sv", "module second; endmodule\n");
    auto a = server.m_driver->getDocument(first.m_uri);
    auto b = server.m_driver->getDocument(second.m_uri);
    REQUIRE_FALSE(a->isNativeCompilationUnit());
    REQUIRE_FALSE(b->isNativeCompilationUnit());
    server::ServerCompilation model({a, b}, server.m_driver->options, a->getSourceManager(),
                                    server.client);
    auto original = a->getCachedSyntaxTree();
    changeModel(server, first.m_uri, 2, "module first; logic edited; endmodule\n");
    model.invalidate();
    lsp::RequestContext ctx("editor model", 98);
    size_t indexed = 0;
    size_t ownerIndexes = 0;
    std::vector<size_t> discoveryOrder;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "during full-model module indexing")
            ++indexed;
        else if (phase == "during full-model syntax discovery")
            discoveryOrder.push_back(indexed);
        else if (phase == "before shallow hierarchy owner indexing")
            ++ownerIndexes;
    });
    auto design = model.createActiveDesignContext({}, ctx);
    auto trees = design.getAnalysis().compilation.getSyntaxTrees();
    CHECK(discoveryOrder == std::vector<size_t>{1, 2});
    CHECK(a->getCachedSyntaxTree() != original);
    CHECK(std::ranges::find(trees, a->getCachedSyntaxTree()) != trees.end());
    CHECK(std::ranges::find(trees, b->getCachedSyntaxTree()) != trees.end());
    CHECK(a->getVersion() == 2);
    CHECK(ownerIndexes == 0);

    lsp::RequestContext cancel("first hierarchy location", 99);
    cancel.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before shallow hierarchy owner indexing")
            cancel.cancel();
    });
    CHECK_THROWS_AS(model.getHierLocation("first.edited", cancel), lsp::RequestCancelled);
    REQUIRE(model.getHierLocation("first.edited", ctx));
    REQUIRE(model.getHierLocation("first.edited", ctx));
    CHECK(ownerIndexes == 1);
}

TEST_CASE("Disposable symbol indexing can cancel midway and resolves latest fields on retry",
          "[semantic-cancellation]") {
    ServerHarness server;
    std::string text = "class C;\n";
    for (int i = 0; i < 2200; ++i)
        text += "int field_" + std::to_string(i) + ";\n";
    text += "endclass\nmodule top; C obj; function int read(); return obj.field_2199; "
            "endfunction endmodule\n";
    auto doc = server.openFile("symbol_index_cancel.sv", text);
    for (size_t at = 0; (at = text.find("field_2199", at)) != std::string::npos;) {
        text.replace(at, std::string("field_2199").size(), "newest_field");
        at += std::string("newest_field").size();
    }
    changeModel(server, doc.m_uri, 2, text);
    auto current = server.m_driver->getDocument(doc.m_uri);
    lsp::RequestContext ctx("textDocument/definition", 97);
    size_t visits = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "during symbol indexing" && ++visits == 2)
            ctx.cancel();
    });
    CHECK_THROWS_AS(current->getAnalysis(ctx), lsp::RequestCancelled);
    CHECK(visits == 2);
    CHECK_FALSE(current->hasAnalysis());
    const auto offset = text.rfind("newest_field") + 3;
    lsp::Position position{};
    for (size_t i = 0; i < offset; ++i) {
        if (text[i] == '\n') {
            ++position.line;
            position.character = 0;
        }
        else
            ++position.character;
    }
    auto definition = server.m_driver->getDefinitionInfoAt(doc.m_uri, position);
    REQUIRE(definition);
    auto locations = definition->getDefinitionLspLocs();
    REQUIRE(locations.size() == 1);
    CHECK(locations.front().uri == doc.m_uri);
    CHECK(locations.front().range.start == lsp::Position{2200, 4});
}

TEST_CASE("Private full semantic preparation remains behind the default-off cooperative setting",
          "[semantic-cancellation]") {
    const auto expected = nativeModelDiagnostics("semantic_flag.sv", modelEdited);
    for (bool enabled : {false, true}) {
        ServerHarness server;
        auto config = server.getConfig();
        if (!enabled)
            CHECK_FALSE(config.experimentalCooperativeAnalysis.value());
        config.experimentalCooperativeAnalysis = enabled;
        server.loadConfig(config);
        auto doc = server.openFile("semantic_flag.sv", modelOriginal);
        server.setTopLevel(std::string(doc.m_uri.getPath()));
        changeModel(server, doc.m_uri, 2, modelEdited);
        lsp::RequestContext ctx("server/diagnostics", 98);
        size_t privatePasses = 0;
        ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
            if (phase == "before private full-design semantics")
                ++privatePasses;
        });
        server.m_driver->runPendingDiagnostics(ctx);
        CHECK((privatePasses > 0) == enabled);
        CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expected);
    }
}

TEST_CASE("First diagnostics reuse only an unshared current full model",
          "[model-cancellation][unshared-model-diagnostics]") {
    const bool retained = GENERATE(false, true);
    ServerHarness server;
    auto doc = server.openFile("unshared_model.sv", modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    auto& comp = *server.m_driver->comp;
    comp.refresh();
    std::weak_ptr<slang::ast::Compilation> original;
    std::optional<::server::ActiveDesignContext> held;
    {
        auto view = comp.createActiveDesignContext({});
        CHECK_FALSE(view.getAnalysis().diagnosticsReady());
        original = view.retainCompilation();
        if (retained)
            held = std::move(view);
    }
    size_t roots = 0, reused = 0;
    lsp::RequestContext ctx("first current diagnostics", 290);
    ctx.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == "before full-model root binding")
            ++roots;
        if (where == "before unshared full-model diagnostics")
            ++reused;
    });
    comp.prepareDiagnostics(ctx);
    CHECK(roots == (retained ? 1 : 0));
    CHECK(reused == (retained ? 0 : 1));
    auto current = comp.createActiveDesignContext({});
    CHECK(current.getAnalysis().diagnosticsReady());
    if (held) {
        CHECK(current.retainCompilation() != original.lock());
        CHECK_FALSE(held->getAnalysis().diagnosticsReady());
        CHECK(held->getAnalysis().instances.moduleToInstances.at("leaf").size() == 2);
        // A retained old view can still prepare and use its own analysis.
        (void)held->getAnalysis().getAnalysisManager();
        CHECK(held->getAnalysis().diagnosticsReady());
    }
    else
        CHECK(current.retainCompilation() == original.lock());
    server.m_driver->runPendingDiagnostics();
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) ==
          nativeModelDiagnostics("unshared_model.sv", modelOriginal));
}

TEST_CASE("Finished query caches allow cooperative diagnostics to reuse an unborrowed model",
          "[cached-query-diagnostics]") {
    const bool enabled = GENERATE(false, true);
    const bool borrowed = GENERATE(false, true);
    ServerHarness server;
    server.loadConfig(Config{.experimentalCooperativeAnalysis = enabled});
    server.client.capabilities.inactiveRegionsSupported = false;
    auto doc = server.openFile("finished_query.sv", modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    changeModel(server, doc.m_uri, 2, modelEdited);
    auto document = server.m_driver->getDocument(doc.m_uri);
    auto cached = document->getAnalysis();
    REQUIRE(cached->getShallowCompilation()->hasActiveDesign());
    std::weak_ptr<slang::ast::Compilation> previous;
    {
        auto current = server.m_driver->comp->createActiveDesignContext({});
        previous = current.retainCompilation();
    }
    if (!borrowed)
        cached.reset();
    size_t indexes = 0;
    lsp::RequestContext diagnostics("finished-query diagnostics", 291);
    diagnostics.setCheckpointObserverForTesting([&](std::string_view phase) {
        indexes += phase == "before analysis construction";
    });
    server.m_driver->runPendingDiagnostics(diagnostics);
    CHECK(indexes == 0);
    CHECK(document->hasAnalysis() == (!enabled || borrowed));
    CHECK(document->hasMethodBodyQueryContext());
    CHECK(document->getCachedAnalysisTree());
    auto current = server.m_driver->comp->createActiveDesignContext({});
    if (!enabled || !borrowed)
        CHECK(current.retainCompilation() == previous.lock());
    else {
        CHECK_FALSE(previous.expired());
        CHECK(current.retainCompilation() != previous.lock());
    }
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) ==
          nativeModelDiagnostics("finished_query.sv", modelEdited));
    CHECK(document->getAnalysis(diagnostics));
    CHECK(indexes == (enabled && !borrowed ? 1 : 0));
}

TEST_CASE("On-demand instance indexes survive cancellation and retained query views",
          "[cached-query-diagnostics][model-cancellation]") {
    const bool borrowDuringDiagnostics = GENERATE(false, true);
    ServerHarness server;
    server.loadConfig(Config{.experimentalCooperativeAnalysis = true});
    server.client.capabilities.inactiveRegionsSupported = false;
    auto doc = server.openFile("deferred_query_index.sv", modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    REQUIRE(server.setActiveInstance("model_top.right"));
    changeModel(server, doc.m_uri, 2, modelEdited);

    auto& design = *server.m_driver->comp;
    const std::string_view names[] = {"leaf"};
    auto query = design.createActiveDesignContext(names, {},
        server::ServerCompilation::InstanceIndexMode::OnDemand);
    const auto* leaf = query.getBoundInstance("leaf");
    REQUIRE(leaf);
    CHECK(leaf->getHierarchicalPath() == "model_top.right");
    CHECK(leaf->body.lookupName("newest_value"));
    REQUIRE(query.getAnalysis().instances.empty());

    lsp::RequestContext cancelled("slang.scopes", 293);
    cancelled.setCheckpointObserverForTesting([&](std::string_view checkpoint) {
        if (checkpoint == "before publishing deferred instance index")
            cancelled.cancel();
    });
    REQUIRE_THROWS_AS(design.getScopesByModule(cancelled), lsp::RequestCancelled);
    CHECK(query.getAnalysis().instances.empty());

    if (borrowDuringDiagnostics) {
        server.m_driver->runPendingDiagnostics();
        CHECK(query.getAnalysis().instances.empty());
        CHECK(leaf->body.lookupName("newest_value"));
    }
    const auto modules = design.getScopesByModule();
    const auto found = std::ranges::find(modules, std::string("leaf"), &hier::InstanceSet::declName);
    REQUIRE(found != modules.end());
    CHECK(found->instCount == 2);
    REQUIRE(found->inst);
    CHECK(found->inst->instPath == "model_top.right");
    if (!borrowDuringDiagnostics)
        CHECK_FALSE(query.getAnalysis().instances.empty());
}

TEST_CASE("Completed document views use the current active instance and preserve unit declarations",
          "[cached-query-diagnostics]") {
    const bool unitDeclaration = GENERATE(false, true);
    ServerHarness server;
    server.loadConfig(Config{.experimentalCooperativeAnalysis = true});
    server.client.capabilities.inactiveRegionsSupported = false;
    const std::string prefix = unitDeclaration ? "typedef logic unit_type;\n" : "";
    auto doc = server.openFile("completed_doc_view.sv", prefix + modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    changeModel(server, doc.m_uri, 2, prefix + modelEdited);
    auto document = server.m_driver->getDocument(doc.m_uri);
    (void)document->getAnalysis();
    server.m_driver->runPendingDiagnostics();
    auto& design = *server.m_driver->comp;
    REQUIRE_FALSE(design.needsDiagnosticPreparation());

    for (const auto* path : {"model_top.left", "model_top.right"}) {
        REQUIRE(server.setActiveInstance(path));
        const auto analysis = document->getAnalysis();
        const auto& instances = analysis->getShallowCompilation()->getSourceInstances();
        if (unitDeclaration) {
            CHECK(instances.empty());
        }
        else {
            REQUIRE(instances.size() == 2);
            CHECK(std::ranges::any_of(instances, [&](const auto* instance) {
                return instance->getHierarchicalPath() == path;
            }));
        }
        CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) ==
              nativeModelDiagnostics("completed_doc_view.sv", prefix + modelEdited));
    }
}

TEST_CASE("Diagnostic preparation replaces a clean root when its discovered inputs differ",
          "[cached-query-diagnostics]") {
    const bool previouslyPrepared = GENERATE(false, true);
    ServerHarness server;
    REQUIRE(server.loadConfig(Config{.experimentalCooperativeAnalysis = true}));
    server.client.capabilities.inactiveRegionsSupported = false;
    auto doc = server.openFile("changed_discovered_input.sv", modelOriginal);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    changeModel(server, doc.m_uri, 2, "module model_top; logic before_replacement; endmodule\n");

    auto& driver = *server.m_driver;
    auto& design = *driver.comp;
    if (previouslyPrepared)
        driver.runPendingDiagnostics();
    auto prior = design.createActiveDesignContext({}).retainCompilation();
    if (!previouslyPrepared)
        REQUIRE(design.needsDiagnosticPreparation());
    else
        REQUIRE_FALSE(design.needsDiagnosticPreparation());

    // A direct source replacement can be discovered before an LSP notification.
    const std::string edited = "module model_top; missing_type after_replacement; endmodule\n";
    auto document = driver.getDocument(doc.m_uri);
    slang::SmallVector<char> bytes(edited.begin(), edited.end());
    bytes.push_back('\0');
    driver.sm.replaceBuffer(document->getBuffer(), std::move(bytes));
    const lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    const auto inputs = design.getCurrentSyntaxTrees(ctx, {});
    REQUIRE_FALSE(inputs.trees.empty());
    REQUIRE(design.hasCurrentModel());
    REQUIRE_FALSE(std::ranges::equal(prior->getSyntaxTrees(), inputs.trees));

    design.prepareDiagnostics(ctx, inputs.trees, inputs.inheritedSyntaxSynchronized);
    REQUIRE_FALSE(design.needsDiagnosticPreparation());
    auto current = design.createActiveDesignContext({}).retainCompilation();
    REQUIRE(current != prior);
    CHECK(std::ranges::equal(current->getSyntaxTrees(), inputs.trees));
    REQUIRE(current->getRoot().topInstances.size() == 1);
    REQUIRE(prior->getRoot().topInstances.size() == 1);
    CHECK(current->getRoot().topInstances.front()->body.lookupName("after_replacement"));
    CHECK(prior->getRoot().topInstances.front()->body.lookupName("before_replacement"));
    CHECK_FALSE(current->getSemanticDiagnostics().empty());
}

TEST_CASE("Cancelled preparation after releasing a query cache never restores a partial view",
          "[cached-query-diagnostics][model-cancellation]") {
    const auto boundary = GENERATE("during private full-design semantics",
                                   "before reused full-model publication");
    const auto text = manySemanticMethods();
    ServerHarness server;
    server.loadConfig(Config{.experimentalCooperativeAnalysis = true});
    auto doc = server.openFile("finished_cancel.sv", text);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    auto edited = text;
    edited.replace(edited.find("return 1599;"), std::string("return 1599;").size(),
                   "return missing_user_value;");
    changeModel(server, doc.m_uri, 2, edited);
    auto document = server.m_driver->getDocument(doc.m_uri);
    {
        auto cached = document->getAnalysis();
        REQUIRE(cached->getShallowCompilation()->hasActiveDesign());
    }
    std::weak_ptr<slang::ast::Compilation> previous;
    {
        auto current = server.m_driver->comp->createActiveDesignContext({});
        previous = current.retainCompilation();
    }
    const auto publications = server.client.diagnosticPublications.size();
    lsp::RequestContext ctx("cancel finished query diagnostics", 293);
    size_t visits = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == boundary &&
            ++visits == (std::string_view(boundary) ==
                                 "during private full-design semantics" ? 3u : 1u))
            ctx.cancel();
    });
    CHECK_THROWS_AS(server.m_driver->runPendingDiagnostics(ctx), lsp::RequestCancelled);
    CHECK(ctx.isCancelled());
    CHECK_FALSE(document->hasAnalysis());
    CHECK_FALSE(document->hasMethodBodyQueryContext());
    CHECK(server.client.diagnosticPublications.size() == publications);
    auto fresh = document->getAnalysis();
    REQUIRE(fresh);
    auto current = server.m_driver->comp->createActiveDesignContext({});
    CHECK(current.retainCompilation() != previous.lock());
    fresh.reset();
    server.m_driver->runPendingDiagnostics();
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) ==
          nativeModelDiagnostics("finished_cancel.sv", edited));
}

TEST_CASE("Cancelled unshared semantic preparation rebuilds latest input without publishing",
          "[model-cancellation][unshared-model-diagnostics]") {
    const auto boundary = GENERATE("during private full-design semantics",
                                   "after private full-design semantics",
                                   "after private full-design diagnostics",
                                   "before reused full-model publication");
    const auto original = manySemanticMethods();
    auto broken = original;
    broken.replace(broken.find("return 1599;"), std::string("return 1599;").size(),
                   "return missing_user_value;");
    const auto expectedBroken = nativeModelDiagnostics("unshared_cancel.sv", broken);
    const auto expectedFixed = nativeModelDiagnostics("unshared_cancel.sv", original);
    ServerHarness server;
    auto doc = server.openFile("unshared_cancel.sv", original);
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    auto& comp = *server.m_driver->comp;
    comp.refresh();
    std::weak_ptr<slang::ast::Compilation> previous;
    {
        auto view = comp.createActiveDesignContext({});
        previous = view.retainCompilation();
        CHECK_FALSE(view.getAnalysis().diagnosticsReady());
    }
    const auto diagnostics = rfl::json::write(server.client.getDiagnostics(doc.m_uri));
    const auto publications = server.client.diagnosticPublications.size();
    size_t visited = 0;
    lsp::RequestContext ctx("cancel unshared diagnostics", 291);
    ctx.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == boundary &&
            ++visited ==
                (std::string_view(boundary) == "during private full-design semantics" ? 3u : 1u))
            ctx.cancel();
    });
    CHECK_THROWS_AS(comp.prepareDiagnostics(ctx), lsp::RequestCancelled);
    CHECK(ctx.isCancelled());
    CHECK_FALSE(comp.containsCurrentSource(std::filesystem::path(doc.m_uri.getPath())));
    CHECK(server.client.diagnosticPublications.size() == publications);
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == diagnostics);
    changeModel(server, doc.m_uri, 2, broken);
    comp.prepareDiagnostics({});
    CHECK(previous.expired());
    CHECK(comp.containsCurrentSource(std::filesystem::path(doc.m_uri.getPath())));
    server.m_driver->runPendingDiagnostics();
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expectedBroken);
    changeModel(server, doc.m_uri, 3, original);
    server.m_driver->runPendingDiagnostics();
    CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expectedFixed);
}

TEST_CASE("Cancelled private root binding retains the previous published design",
          "[model-cancellation][disposable-root]") {
    const std::string suffix = "module bound_monitor; endmodule\n"
                               "bind leaf bound_monitor i_monitor();\n";
    const auto initial = modelOriginal + suffix;
    const auto edited = modelEdited + suffix;
    const auto expected = nativeModelDiagnostics("root_cancel.sv", edited);
    for (size_t cancelAt : {size_t(1), size_t(4)}) {
        CAPTURE(cancelAt);
        ServerHarness server;
        server.loadConfig(Config{.experimentalCooperativeAnalysis = true});
        auto doc = server.openFile("root_cancel.sv", initial);
        server.setTopLevel(std::string(doc.m_uri.getPath()));
        auto& comp = *server.m_driver->comp;
        REQUIRE(comp.setActiveInstance("model_top.right"));
        auto held = comp.createActiveDesignContext({});
        auto original = held.retainCompilation();
        auto oldDiagnostics = rfl::json::write(server.client.getDiagnostics(doc.m_uri));
        auto publications = server.client.diagnosticPublications.size();
        changeModel(server, doc.m_uri, 2, edited);
        lsp::RequestContext ctx("textDocument/hover", 391);
        size_t checkpoints = 0;
        ctx.setCheckpointObserverForTesting([&](std::string_view name) {
            if (name == "during private root binding" && ++checkpoints == cancelAt)
                ctx.cancel();
        });
        CHECK_THROWS_AS(comp.createActiveDesignContext({}, ctx), lsp::RequestCancelled);
        CHECK(checkpoints == cancelAt);
        CHECK(held.retainCompilation() == original);
        CHECK(held.getAnalysis().instances.moduleToInstances.at("leaf").size() == 2);
        CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == oldDiagnostics);
        CHECK(server.client.diagnosticPublications.size() == publications);
        auto current = comp.createActiveDesignContext({});
        CHECK(current.retainCompilation() != original);
        CHECK(current.getAnalysis().instances.moduleToInstances.at("leaf").size() == 2);
        auto active = comp.getActiveInstance("leaf");
        REQUIRE(active);
        CHECK(active->instPath == "model_top.right");
        server.m_driver->runPendingDiagnostics();
        CHECK(rfl::json::write(server.client.getDiagnostics(doc.m_uri)) == expected);
    }
}

TEST_CASE("A retained native design view owns its source namespace", "[source-owner-lifetime]") {
    std::shared_ptr<slang::ast::Compilation> retained;
    std::weak_ptr<const void> sources;
    const slang::SourceManager* sourceManager = nullptr;
    {
        ServerHarness server("comp_repo");
        server.setBuildFile("cpu_design.f");
        auto design = server.m_driver->comp->createActiveDesignContext({});
        retained = design.retainCompilation();
        sources = server.m_driver->driver.getSourceOwner();
        sourceManager = &server.m_driver->sm;
        REQUIRE_FALSE(sources.expired());
    }
    REQUIRE_FALSE(sources.expired());
    CHECK(retained->getSourceManager() == sourceManager);
    retained.reset();
    CHECK(sources.expired());
}

TEST_CASE("Source accounting observes retired views without retaining them",
          "[source-owner-lifetime][source-storage-accounting]") {
    ServerHarness server("comp_repo");
    server.setBuildFile("cpu_design.f");
    auto old = server.m_driver->comp->createActiveDesignContext({}).retainCompilation();
    auto before = server.m_driver->sourceStorageUsage();
    REQUIRE(before.current.managers == 1);
    server.setBuildFile("cpu_design.f");
    auto shared = server.m_driver->sourceStorageUsage();
    CHECK(shared.current.managers == 1);
    CHECK(shared.retained.managers >= 1);
    CHECK(shared.total.managers >= 2);
    old.reset();
    auto after = server.m_driver->sourceStorageUsage();
    CHECK(after.current.managers == 1);
    CHECK(after.retained.managers == 0);
    CHECK(after.total.managers == 1);
}

TEST_CASE("Deferred replacement models restore selections privately and retry cancelled binding",
          "[model-cancellation][deferred-retirement-model]") {
    const auto boundary = GENERATE("during full-model selection restoration",
                                   "before active instance selection commit",
                                   "during full-model frozen selection",
                                   "before full-model publication");
    ServerHarness server;
    auto doc = server.openFile("deferred_model.sv",
        "module leaf; int member_value; endmodule\n"
        "module helper; endmodule\n"
        "module model_top; helper h0(), h1(); "
        "for(genvar i=0;i<2;i++) begin:g leaf inst(); end endmodule\n");
    server.setTopLevel(std::string(doc.m_uri.getPath()));
    auto& previous = *server.m_driver->comp;
    REQUIRE(previous.setActiveInstance("model_top.h1"));
    REQUIRE(previous.setActiveInstance("model_top.g[1].inst"));
    size_t models = 0, callbacks = 0;
    lsp::RequestContext construction("replacement inputs", std::nullopt);
    construction.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before full-model publication")
            ++models;
    });
    auto currentDoc = server.m_driver->getDocument(doc.m_uri);
    server::ServerCompilation replacement({currentDoc}, server.m_driver->options,
        server.m_driver->sm, server.client, "model_top", &previous, construction, true,
        server.m_driver->driver.getSourceOwner(), true);
    replacement.configureFrozenInstances({"model_top.g[1].inst"}, 1024*1024, {},
        [&](const auto&) { ++callbacks; }, {}, construction);
    CHECK(models == 0);
    CHECK(callbacks == 0);
    const auto selections = rfl::json::write(replacement.frozenInstances()->selections());
    lsp::RequestContext cancelled("first replacement binding", 617);
    bool reached = false;
    cancelled.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == boundary) { reached = true; cancelled.cancel(); }
    });
    CHECK_THROWS_AS(replacement.createActiveDesignContext({}, cancelled), lsp::RequestCancelled);
    REQUIRE(reached);
    CHECK(callbacks == 0);
    CHECK(rfl::json::write(replacement.frozenInstances()->selections()) == selections);
    auto active = replacement.getActiveInstance("leaf");
    REQUIRE(active);
    CHECK(active->instPath == "model_top.g[1].inst");
    auto helper = replacement.getActiveInstance("helper");
    REQUIRE(helper);
    CHECK(helper->instPath == "model_top.h1");
    const slang::syntax::LoopGenerateSyntax* loop = nullptr;
    auto visitor = slang::syntax::makeSyntaxVisitor(
        [&](auto&, const slang::syntax::LoopGenerateSyntax& node) { loop = &node; });
    visitor.visit(currentDoc->getSyntaxTree()->root());
    REQUIRE(loop);
    auto generate = replacement.getActiveGenerateLoop("model_top", *loop);
    REQUIRE(generate);
    CHECK(generate->activePath == "model_top.g[1]");
    CHECK(callbacks == 1);
    REQUIRE(replacement.frozenInstances()->selections().size() == 1);
    CHECK(replacement.frozenInstances()->selections()[0].resolved);
    CHECK(previous.getActiveInstance("leaf")->instPath == active->instPath);
}

namespace {
std::string parallelFixture(int count) {
    std::string text = "module parallel_top; endmodule\n";
    for (int i=0; i<count; ++i)
        text += "class P" + std::to_string(i) + "; function int f(input int v); int s=0; "
                "for(int i=0;i<4096;i++) s+=i+v; return s; endfunction endclass\n";
    return text;
}
slang::Bag parallelOptions(ServerHarness& server, uint32_t workers) {
    auto options = server.m_driver->options;
    options.set(server::ParallelDiagnosticOptions{true, workers});
    auto flags = options.getOrDefault<slang::ast::CompilationOptions>();
    flags.flags |= slang::ast::CompilationFlags::TrackSubroutineBodyDependencies;
    options.set(flags);
    return options;
}
std::string fullFlowPayload(server::ServerCompilationAnalysis& model, ServerHarness& server) {
    ClientHarness client;
    auto output = std::make_shared<server::ServerDiagClient>(server.m_driver->sm, client);
    output->disableDestructorPublication();
    slang::DiagnosticEngine engine(server.m_driver->sm);
    engine.addClient(output);
    model.issueDiagnosticsTo(engine, {}, {});
    std::vector<std::string> values;
    for (const auto& [uri, diagnostics] : output->renderedDiagnostics())
        for (const auto& diagnostic : diagnostics)
            values.push_back(rfl::json::write(uri) + rfl::json::write(diagnostic));
    std::ranges::sort(values);
    return rfl::json::write(values);
}
}
TEST_CASE("Bounded parallel native flow matches serial diagnostics and stays opt in", "[parallel-diagnostics]") {
    CHECK_FALSE(Config{}.experimentalParallelDiagnostics.value());
    const auto workers = GENERATE(0u, 1u, 2u);
    ServerHarness server;
    auto doc = server.openFile("parallel_flow.sv", parallelFixture(4));
    std::unordered_map<std::string,std::shared_ptr<server::SlangDoc>> docs{
        {std::string(doc.m_uri.getPath()), doc.doc}};
    auto serialOptions = parallelOptions(server, 0), options = parallelOptions(server, workers);
    server::ServerCompilationAnalysis serial(docs, serialOptions, server.m_driver->sm);
    const auto expected = fullFlowPayload(serial, server);
    server::ServerCompilationAnalysis parallel(docs, options, server.m_driver->sm);
    CHECK(fullFlowPayload(parallel, server) == expected);
    auto stats = parallel.parallelDiagnosticStats();
#if defined(SLANG_USE_THREADS)
    CHECK(stats.attempted == (workers > 1));
    CHECK(stats.kept == (workers > 1));
#endif
    CHECK_FALSE(parallel.compilation.isFrozen());
    // The SDK still rejects chains of transformed replay managers. Local edits
    // receive the original intrinsic manager, never the serial replay view.
    slang::analysis::AnalysisManager next(parallel.getAnalysisManager().getOptions());
    auto noDelete = [](const slang::analysis::AnalysisManager*) {};
    next.setProcedureReuse(std::shared_ptr<const slang::analysis::AnalysisManager>(
        &parallel.getProcedureReuseBaseline(), noDelete));
    parallel.compilation.freeze();
    auto thaw = slang::ScopeGuard([&] { parallel.compilation.unfreeze(); });
    CHECK_NOTHROW(next.analyze(parallel.compilation));
    CHECK(next.getProcedureReuseCounts().first > 0);
    CHECK(parallel.analysisMemoryBytes() >= parallel.getAnalysisManager().getStats().memoryUsage);
}
TEST_CASE("Parallel intrinsic summaries replay exact serial driver reports before publication", "[parallel-diagnostics]") {
    ServerHarness server;
    auto doc = server.openFile("parallel_drivers.sv",
        "module a(output wire q); assign q=1'b1; endmodule\n"
        "module b(output wire q); assign q=1'b0; endmodule\n"
        "module top; uwire q; a aa(q); b bb(q); endmodule\n");
    std::unordered_map<std::string,std::shared_ptr<server::SlangDoc>> docs{
        {std::string(doc.m_uri.getPath()), doc.doc}};
    auto nativeOptions = parallelOptions(server, 0), options = parallelOptions(server, 2);
    server::ServerCompilationAnalysis native(docs, nativeOptions, server.m_driver->sm);
    const auto expected = fullFlowPayload(native, server);
    server::ServerCompilationAnalysis parallel(docs, options, server.m_driver->sm);
    CHECK(fullFlowPayload(parallel, server) == expected);
#if defined(SLANG_USE_THREADS)
    CHECK(parallel.parallelDiagnosticStats().attempted);
    CHECK(parallel.parallelDiagnosticStats().serialReplay);
    CHECK(parallel.parallelDiagnosticStats().kept);
    CHECK(parallel.parallelDiagnosticStats().proceduresReused > 0);
#endif
}
TEST_CASE("Checkpoint observers retain caller-thread execution with parallel opt in", "[parallel-diagnostics]") {
    ServerHarness server;
    auto doc = server.openFile("parallel_observer.sv", parallelFixture(2));
    auto options = parallelOptions(server, 2);
    std::unordered_map<std::string,std::shared_ptr<server::SlangDoc>> docs{
        {std::string(doc.m_uri.getPath()), doc.doc}};
    server::ServerCompilationAnalysis model(docs, options, server.m_driver->sm);
    lsp::RequestContext ctx("observer", 19);
    const auto caller = std::this_thread::get_id();
    std::atomic_bool wrongThread=false;
    size_t callbacks=0;
    ctx.setCheckpointObserverForTesting([&](std::string_view) {
        if (std::this_thread::get_id()!=caller) wrongThread.store(true);
        else ++callbacks;
    });
    model.getAnalysisManager(ctx);
    CHECK(callbacks>0);
    CHECK_FALSE(wrongThread.load());
    CHECK(model.parallelDiagnosticStats().observerSerial);
    CHECK_FALSE(model.parallelDiagnosticStats().attempted);
}
#if defined(__APPLE__) || defined(__linux__)
TEST_CASE("Parallel cancellation drains actual workers before thaw and permits retry", "[parallel-diagnostics]") {
    ServerHarness server;
    auto doc = server.openFile("parallel_cancel.sv", parallelFixture(16));
    auto options = parallelOptions(server, 2);
    std::unordered_map<std::string,std::shared_ptr<server::SlangDoc>> docs{
        {std::string(doc.m_uri.getPath()), doc.doc}};
    server::ServerCompilationAnalysis model(docs, options, server.m_driver->sm);
    const auto path = std::filesystem::temp_directory_path() /
        ("slang-parallel-cancel-"+std::to_string(slang::OS::getpid())+".tsv");
    std::filesystem::remove(path);
    std::optional<std::string> previous;
    if (auto* value=std::getenv("SLANG_PARALLEL_DIAGNOSTIC_TRACE")) previous=value;
    setenv("SLANG_PARALLEL_DIAGNOSTIC_TRACE",path.c_str(),1);
    auto cleanup=slang::ScopeGuard([&] {
        if(previous) setenv("SLANG_PARALLEL_DIAGNOSTIC_TRACE",previous->c_str(),1);
        else unsetenv("SLANG_PARALLEL_DIAGNOSTIC_TRACE");
        std::filesystem::remove(path);
    });
    lsp::RequestContext ctx("parallel-cancel",31);
    std::atomic_bool stop=false, observed=false;
    std::thread cancel([&] {
        while(!stop.load()) {
            std::ifstream input(path);
            std::string value((std::istreambuf_iterator<char>(input)),{});
            if(value.find("worker-active")!=std::string::npos) {
                observed.store(true);ctx.cancel();return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    bool cancelled=false;
    try { model.getAnalysisManager(ctx); }
    catch (const lsp::RequestCancelled&) { cancelled=true; }
    stop.store(true);cancel.join();
    CHECK(observed.load());
    CHECK(cancelled);
    CHECK_FALSE(model.compilation.isFrozen());
    CHECK_FALSE(model.diagnosticsReady());
    std::ifstream input(path);
    std::string trace((std::istreambuf_iterator<char>(input)),{});
    auto drained=trace.find("drained"), unfrozen=trace.find("unfrozen");
    REQUIRE(drained!=std::string::npos);
    REQUIRE(unfrozen!=std::string::npos);
    CHECK(drained<unfrozen);
    model.getAnalysisManager({});
    CHECK(model.diagnosticsReady());
}
#endif
