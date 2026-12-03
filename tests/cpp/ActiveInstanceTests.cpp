// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT

#include "utils/ServerHarness.h"
#include <algorithm>
#include <catch2/generators/catch_generators.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

TEST_CASE("EditingDocumentsPreservesActiveInstanceHover") {
    ServerHarness server("active_interface_port_hover");
    server.setBuildFile("design.f");

    auto doc = server.openFile("logger.sv");
    auto interfaceDoc = server.openFile("valid_data.sv");
    auto valueParameter = doc.before("width,");
    auto typeParameter = doc.before("data_t\n");
    auto signal = doc.before("typed_data;");
    auto interfaceWidth = doc.after("data_bus.");
    auto interfacePort = doc.before("data_bus\n");
    auto interfaceValueParameter = interfaceDoc.before("width = 1");
    auto interfaceTypeParameter = interfaceDoc.before("payload_t = logic");
    auto getHoverContent = [&](const Cursor& cursor) {
        auto hover = doc.getHoverAt(cursor.m_offset);
        REQUIRE(hover);
        return rfl::get<lsp::MarkupContent>(hover->contents).value;
    };
    auto getInterfaceHoverContent = [&](const Cursor& cursor) {
        auto hover = interfaceDoc.getHoverAt(cursor.m_offset);
        REQUIRE(hover);
        return rfl::get<lsp::MarkupContent>(hover->contents).value;
    };

    REQUIRE(server.setActiveInstance("top.tap8"));
    doc.append("\n");
    doc.publishChanges();

    CHECK(getHoverContent(valueParameter).find("Value: `8`") != std::string::npos);
    CHECK(getHoverContent(typeParameter).find("Value: `byte`") != std::string::npos);
    auto signalHover = getHoverContent(signal);
    CHECK(signalHover.find("Width: `8`") != std::string::npos);
    CHECK(signalHover.find("Driven by continuous assignment") != std::string::npos);
    CHECK(getHoverContent(interfaceWidth).find("Value: `8`") != std::string::npos);
    CHECK(getHoverContent(interfacePort).find("Connected to [`top.bus8`](<file:") !=
          std::string::npos);

    auto signalInfo = doc.getDefinitionInfoAt(signal.m_offset);
    REQUIRE(signalInfo);
    auto* signalTarget = std::get_if<server::DefinitionInfo::SymbolTarget>(
        &signalInfo->primaryTarget());
    REQUIRE(signalTarget);
    CHECK(signalTarget->symbol->getHierarchicalPath() == "top.tap8.typed_data");

    REQUIRE(server.setActiveInstance("top.wrapper8.tap.data_bus"));
    auto forwardedPortHover = getHoverContent(interfacePort);
    auto connectionSummary = forwardedPortHover.find("Connected to ");
    REQUIRE(connectionSummary != std::string::npos);
    CHECK(forwardedPortHover.find("Connected to ", connectionSummary + 1) == std::string::npos);

    interfaceDoc.append("\n");
    interfaceDoc.publishChanges();

    CHECK(getInterfaceHoverContent(interfaceValueParameter).find("Value: `8`") !=
          std::string::npos);
    CHECK(getInterfaceHoverContent(interfaceTypeParameter).find("Value: `byte`") !=
          std::string::npos);
}

TEST_CASE("InlayHintsShowActiveInstanceParameterValues") {
    ServerHarness server("active_instance_hover");
    server.setBuildFile("design.f");

    auto doc = server.openFile("leaf.sv");
    auto checkValues = [&](std::string_view instancePath, std::string_view width,
                           std::string_view enabled, std::string_view doubleWidth) {
        REQUIRE(server.setActiveInstance(std::string(instancePath)));
        auto hints = doc.getAllInlayHints();
        REQUIRE(hints.size() == 3);
        CHECK(rfl::get<std::string>(hints[0].label) == width);
        CHECK(rfl::get<std::string>(hints[1].label) == enabled);
        CHECK(rfl::get<std::string>(hints[2].label) == doubleWidth);
        CHECK(hints[0].position == doc.after("parameter int WIDTH").getPosition());
        CHECK(hints[1].position == doc.after("parameter bit ENABLED").getPosition());
        CHECK(hints[2].position == doc.after("localparam int DOUBLE_WIDTH").getPosition());
    };

    checkValues("top.leaf8", "8", "0", "16");
    checkValues("top.leaf16", "16", "1", "32");

    doc.append("\n");
    doc.publishChanges();
    checkValues("top.leaf8", "8", "0", "16");
}

TEST_CASE("EditingActiveInstanceRebindsTypeParameterToShallowCompilation") {
    std::string instancePath;
    SECTION("Direct package type") {
        instancePath = "top.selected_leaf";
    }
    SECTION("Local alias of package type") {
        instancePath = "top.aliased_leaf";
    }
    SECTION("Chain of local aliases") {
        instancePath = "top.chained_leaf";
    }
    SECTION("Alias forwarded through a type parameter") {
        instancePath = "top.wrapper.inst";
    }

    ServerHarness server("active_instance_type_parameter");
    server.setBuildFile("design.f");

    auto doc = server.openFile("leaf.sv");
    REQUIRE(doc.getDiagnostics().empty());
    REQUIRE(server.setActiveInstance(instancePath));

    doc.append("\n");
    doc.publishChanges();

    CHECK(doc.getDiagnostics().empty());
}

TEST_CASE("EditingActiveInstancePreservesParentLocalType") {
    ServerHarness server("active_instance_type_parameter");
    server.setBuildFile("design.f");

    auto doc = server.openFile("passthrough.sv");
    REQUIRE(server.setActiveInstance("top.local_leaf"));
    doc.append("\n");
    doc.publishChanges();

    CHECK(doc.getDiagnostics().empty());
    auto* shallowType = doc.doc->getAnalysis()->getCompilation()->getRoot().lookupName(
        "passthrough.T");
    REQUIRE(shallowType);
    // Unsaved edits can now refresh the full design. Compare against its current
    // type, rather than retaining a raw pointer from a retired compilation.
    auto* instance = server.m_driver->comp->getActiveInstanceSymbol("passthrough");
    REQUIRE(instance);
    auto* designType = instance->body.lookupName("T");
    REQUIRE(designType);
    CHECK(shallowType->as<slang::ast::Type>().isEnum());
    CHECK(&shallowType->as<slang::ast::Type>().getCanonicalType() ==
          &designType->as<slang::ast::Type>().getCanonicalType());
}

TEST_CASE("GotoDefinitionSelectsReferencedActiveInstance") {
    ServerHarness server("active_interface_port_hover");
    server.setBuildFile("design.f");

    auto declarations = server.openFile("logger.sv");
    auto top = server.openFile("top.sv");
    auto moduleDeclaration = declarations.after("module ");
    auto parameterDeclaration = declarations.after("parameter int ");
    auto portDeclaration = declarations.before("data_in,");

    auto checkGoto = [&](Cursor reference, const Cursor& declaration,
                         std::optional<std::string_view> expectedDesignPath = std::nullopt) {
        REQUIRE(server.setActiveInstance("top.tap16"));

        auto definitions = reference.getDefinitions();
        CHECK(std::ranges::any_of(definitions, [&](const auto& definition) {
            return definition.targetUri == declaration.getUri() &&
                   definition.targetSelectionRange.start == declaration.getPosition();
        }));

        REQUIRE_FALSE(server.client.m_activeInstanceChanges.empty());
        auto changed = server.client.m_activeInstanceChanges.front();
        server.client.m_activeInstanceChanges.pop_front();
        CHECK(changed.hierPath == "top.tap8");
        CHECK(changed.interactionSource == SlangLspClient::InteractionSource::editor);

        auto active = server.getActiveInstance("StageTap");
        REQUIRE(active);
        CHECK(active->instPath == "top.tap8");

        if (expectedDesignPath) {
            auto info = reference.m_doc.getDefinitionInfoAt(reference.m_offset);
            REQUIRE(info);
            REQUIRE(info->symbol());
            CHECK(info->symbol()->getHierarchicalPath() == *expectedDesignPath);
        }
    };

    auto tap8Module = top.before("StageTap #(.width(8)");
    checkGoto(tap8Module, moduleDeclaration);
    checkGoto(tap8Module.after("#(."), parameterDeclaration, "top.tap8.width");
    checkGoto(top.after("tap8(\n        ."), portDeclaration, "top.tap8.data_in");
}

TEST_CASE("ActivateInstanceCommandNotifiesClientAndOnlyGotoOpensEditor") {
    ServerHarness server("active_instance_hover");
    server.setBuildFile("design.f");

    auto activate = [&](std::string hierPath, SlangLspClient::InteractionSource source) {
        auto params = SlangLspClient::ActivateInstanceParams{
            .hierPath = std::move(hierPath),
            .interactionSource = source,
        };
        auto result = server.executeCommand({
            .command = "slang.activateInstance",
            .arguments = std::vector<lsp::LSPAny>{rfl::to_generic<rfl::UnderlyingEnums>(params)},
        });
        REQUIRE(result);
        auto activated = rfl::from_generic<bool>(*result);
        REQUIRE(activated);
        CHECK(*activated);
        return params;
    };

    auto selected = activate("top.leaf16", SlangLspClient::InteractionSource::codeLensSelect);
    auto active = server.getActiveInstance("leaf");
    REQUIRE(active);
    CHECK(active->instPath == "top.leaf16");
    REQUIRE(server.client.m_activeInstanceChanges.size() == 1);
    CHECK(server.client.m_activeInstanceChanges.front().hierPath == selected.hierPath);
    CHECK(server.client.m_activeInstanceChanges.front().interactionSource ==
          selected.interactionSource);
    CHECK(server.client.m_showDocuments.empty());

    auto opened = activate("top.leaf8",
                           SlangLspClient::InteractionSource::codeLensGotoInstantiation);
    active = server.getActiveInstance("leaf");
    REQUIRE(active);
    CHECK(active->instPath == "top.leaf8");
    REQUIRE(server.client.m_activeInstanceChanges.size() == 2);
    CHECK(server.client.m_activeInstanceChanges.back().hierPath == opened.hierPath);
    CHECK(server.client.m_activeInstanceChanges.back().interactionSource ==
          opened.interactionSource);
    REQUIRE(server.client.m_showDocuments.size() == 1);
    CHECK(server.client.m_showDocuments.front().takeFocus);
}

TEST_CASE("RefreshDropsMissingActiveInstance") {
    ServerHarness server("active_instance_hover");
    server.setBuildFile("design.f");

    auto top = server.openFile("top.sv");
    REQUIRE(server.setActiveInstance("top.leaf16"));

    top.replaceAll(R"(
module top;
    leaf #(.WIDTH(8), .ENABLED(1'b0)) leaf8();
endmodule
)");
    top.save();

    auto active = server.getActiveInstance("leaf");
    REQUIRE(active);
    CHECK(active->instPath == "top.leaf8");
}

TEST_CASE("Background diagnostics preserve the last sole instance across unsaved edits",
          "[background][lifecycle]") {
    struct Harness : ServerHarness {
        using ServerHarness::ServerHarness;
        using SlangServer::runBackgroundWork;
    };
    Harness server("active_instance_hover");
    REQUIRE(server.loadConfig(Config{.experimentalCooperativeAnalysis = true}));
    server.setBuildFile("design.f");
    auto top = server.openFile("top.sv");
    const auto& uri = top.doc->getURI();

    auto analyze = [&](int version, const std::string& declarations) {
        server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
            .textDocument = {.version = version, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                "module top;\n" + declarations + "endmodule\n"}}});
        REQUIRE(server.m_driver->hasPendingDiagnostics());
        lsp::RequestContext ctx("background/diagnostics", std::nullopt);
        bool publishedFullModel = false;
        ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
            if (phase == "before full-model publication")
                publishedFullModel = true;
        });
        server.runBackgroundWork(ctx);
        REQUIRE(publishedFullModel);
        REQUIRE_FALSE(server.m_driver->hasPendingDiagnostics());
        REQUIRE(server.client.diagnosticVersions.at(uri) == version);
    };

    analyze(2, "leaf a();\n");
    analyze(3, "leaf b();\n");
    analyze(4, "leaf a();\nleaf b();\n");

    auto active = server.getActiveInstance("leaf");
    REQUIRE(active);
    CHECK(active->instPath == "top.b");
}

TEST_CASE("First configured hierarchy uses projection only with cooperative analysis",
          "[projection]") {
    const bool cooperative = GENERATE(false, true);
    ServerHarness server("active_instance_hover");
    REQUIRE(server.loadConfig(Config{.experimentalCooperativeAnalysis = cooperative}));
    server.setBuildFile("design.f");

    lsp::RequestContext ctx("slang/instancesOfModule", std::nullopt);
    bool projected = false;
    ctx.setCheckpointObserverForTesting([&](std::string_view checkpoint) {
        if (checkpoint == "during projected module path collection")
            projected = true;
    });
    const auto paths = server.getInstancesOfModule("leaf", ctx);
    REQUIRE(paths.size() == 2);
    CHECK(paths[0].instPath == "top.leaf8");
    CHECK(paths[1].instPath == "top.leaf16");
    CHECK(projected == cooperative);
}

TEST_CASE("First definition and hover keep current overrides in a request-only view",
          "[projection]") {
    ServerHarness server("active_instance_hover");
    REQUIRE(server.loadConfig(Config{.experimentalCooperativeAnalysis = true}));
    server.setBuildFile("design.f");
    auto leaf = server.openFile("leaf.sv");
    REQUIRE(server.setActiveInstance("top.leaf16"));

    const bool hierarchicalBind = GENERATE(false, true);
    std::string edited = R"(
module leaf #(parameter int WIDTH = 1, parameter bit ENABLED = 0) ();
    localparam int CURRENT_WIDTH = WIDTH + 2;
endmodule
module extra #(parameter int EXTRA_WIDTH = 5) ();
endmodule
)";
    if (hierarchicalBind)
        edited += "bind top.leaf8 extra aux();\n";
    else
        edited += "bind leaf extra aux();\n";
    const auto& uri = leaf.doc->getURI();
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{edited}}});
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    REQUIRE_FALSE(leaf.doc->hasAnalysis());

    const lsp::Position widthUse{2, 36};
    const auto destination = server.getDocDefinition(lsp::DefinitionParams{
        .textDocument = {.uri = uri}, .position = widthUse});
    const auto& definition = rfl::get<lsp::Definition>(destination);
    const auto& locations = rfl::get<std::vector<lsp::Location>>(definition);
    REQUIRE(locations.size() == 1);
    CHECK(locations.front().uri == uri);
    CHECK(locations.front().range.start == lsp::Position{1, 28});
    CHECK(leaf.doc->hasAnalysis() == hierarchicalBind);

    const lsp::Position width{2, 19};
    lsp::RequestContext ctx("textDocument/hover", std::nullopt);
    size_t rebuiltViews = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view step) {
        rebuiltViews += step == "before analysis construction";
    });
    auto atWidthUse = server.m_driver->getDocHover(uri, widthUse, ctx);
    REQUIRE(atWidthUse);
    CHECK(rfl::get<lsp::MarkupContent>(atWidthUse->contents).value.find("Value: `16`") !=
          std::string::npos);
    CHECK(rebuiltViews == 0);
    CHECK(leaf.doc->hasAnalysis() == hierarchicalBind);

    auto analysis = leaf.doc->getQueryAnalysis(width, ctx);
    CHECK(analysis->getShallowCompilation()->isRequestScoped() == !hierarchicalBind);
    CHECK(leaf.doc->hasAnalysis() == hierarchicalBind);
    auto scoped = server.m_driver->getDocHover(uri, width, ctx, {}, analysis);
    REQUIRE(scoped);
    CHECK(rfl::get<lsp::MarkupContent>(scoped->contents).value.find("Value: `18`") !=
          std::string::npos);

    auto other = server.m_driver->getDocHover(uri, lsp::Position{4, 31}, ctx);
    REQUIRE(other);
    CHECK(rfl::get<lsp::MarkupContent>(other->contents).value.find("Value: `5`") !=
          std::string::npos);
    auto complete = server.m_driver->getDocHover(uri, width, ctx, {}, leaf.doc->getAnalysis(ctx));
    REQUIRE(complete);
    CHECK(rfl::get<lsp::MarkupContent>(scoped->contents).value ==
          rfl::get<lsp::MarkupContent>(complete->contents).value);
    auto fullDefinition = server.m_driver->getDefinitionInfoAt(uri, widthUse, ctx);
    REQUIRE(fullDefinition);
    CHECK(rfl::json::write(locations) == rfl::json::write(fullDefinition->getDefinitionLspLocs()));
    REQUIRE(server.setActiveInstance("top.leaf8"));
    auto newSelection = server.m_driver->getDocHover(uri, widthUse, ctx);
    REQUIRE(newSelection);
    CHECK(rfl::get<lsp::MarkupContent>(newSelection->contents).value.find("Value: `8`") !=
          std::string::npos);
}

TEST_CASE("First scoped definition resolves the declaration after activating the instance",
          "[projection]") {
    ServerHarness server("active_instance_hover");
    REQUIRE(server.loadConfig(Config{.experimentalCooperativeAnalysis = true}));
    server.setBuildFile("design.f");
    auto top = server.openFile("top.sv");
    auto leaf = server.openFile("leaf.sv");
    REQUIRE(server.setActiveInstance("top.leaf16"));

    const auto& uri = top.doc->getURI();
    std::string edited(top.doc->getText());
    edited.pop_back(); // The retained source buffer includes its terminator.
    edited += '\n';
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{edited}}});
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    REQUIRE_FALSE(top.doc->hasAnalysis());

    lsp::RequestContext ctx("textDocument/definition", std::nullopt);
    size_t projections = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view name) {
        if (name == "during query projection syntax validation")
            ++projections;
    });
    const auto destination = server.getDocDefinition(lsp::DefinitionParams{
        .textDocument = {.uri = uri}, .position = {1, 13}}, ctx);
    const auto& locations = rfl::get<std::vector<lsp::Location>>(
        rfl::get<lsp::Definition>(destination));
    REQUIRE(locations.size() == 1);
    CHECK(locations.front().uri == leaf.doc->getURI());
    CHECK(locations.front().range.start == leaf.before("WIDTH").getPosition());
    REQUIRE_FALSE(server.client.m_activeInstanceChanges.empty());
    CHECK(server.client.m_activeInstanceChanges.back().hierPath == "top.leaf8");
    CHECK(projections > 0);
    REQUIRE(server.getActiveInstance("leaf"));
    CHECK(server.getActiveInstance("leaf")->instPath == "top.leaf8");
}

TEST_CASE("Completed design queries skip unrelated modules in the same source", "[projection]") {
    struct Harness : ServerHarness {
        using ServerHarness::ServerHarness;
        using SlangServer::runBackgroundWork;
    };
    Harness server("active_instance_hover");
    REQUIRE(server.loadConfig(Config{.experimentalCooperativeAnalysis = true}));
    server.setBuildFile("design.f");
    auto leaf = server.openFile("leaf.sv");
    REQUIRE(server.setActiveInstance("top.leaf16"));
    const auto& uri = leaf.doc->getURI();
    server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 2, .uri = uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{R"(
module leaf #(parameter int WIDTH = 1, parameter bit ENABLED = 0) ();
    localparam int CURRENT_WIDTH = WIDTH + 2;
endmodule
module extra #(parameter int EXTRA_WIDTH = 5) ();
endmodule
bind leaf extra aux();
)"}}});
    const lsp::Position widthUse{2, 36};
    const lsp::DefinitionParams query{.textDocument = {.uri = uri}, .position = widthUse};
    const auto before = server.getDocDefinition(query);
    REQUIRE(server.m_driver->hasPendingDiagnostics());
    server.runBackgroundWork(lsp::RequestContext("background/diagnostics", std::nullopt));
    REQUIRE_FALSE(server.m_driver->hasPendingDiagnostics());
    REQUIRE(server.client.diagnosticVersions.at(uri) == 2);
    REQUIRE_FALSE(leaf.doc->hasAnalysis());

    lsp::RequestContext ctx("textDocument/definition", std::nullopt);
    size_t fullIndexes = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        fullIndexes += phase == "during full-model instance indexing";
    });
    const auto after = server.getDocDefinition(query, ctx);
    const auto& locations = rfl::get<std::vector<lsp::Location>>(
        rfl::get<lsp::Definition>(after));
    REQUIRE(locations.size() == 1);
    CHECK(locations.front().uri == uri);
    CHECK(locations.front().range.start == lsp::Position{1, 28});
    CHECK(rfl::json::write(before) == rfl::json::write(after));
    CHECK(fullIndexes == 0);
    CHECK_FALSE(leaf.doc->hasAnalysis());
    auto selected = server.m_driver->getDocHover(uri, widthUse, ctx);
    REQUIRE(selected);
    CHECK(rfl::get<lsp::MarkupContent>(selected->contents).value.find("Value: `16`") !=
          std::string::npos);

    auto other = server.m_driver->getDocHover(uri, lsp::Position{4, 31}, ctx);
    REQUIRE(other);
    CHECK(rfl::get<lsp::MarkupContent>(other->contents).value.find("Value: `5`") !=
          std::string::npos);
    REQUIRE(server.setActiveInstance("top.leaf8"));
    auto newSelection = server.m_driver->getDocHover(uri, widthUse, ctx);
    REQUIRE(newSelection);
    CHECK(rfl::get<lsp::MarkupContent>(newSelection->contents).value.find("Value: `8`") !=
          std::string::npos);
}

TEST_CASE("Projected instance publication and code lenses retry cancelled work", "[projection]") {
    struct Harness : ServerHarness {
        using ServerHarness::ServerHarness;
        using SlangServer::runBackgroundWork;
    };
    Harness server("active_instance_hover");
    REQUIRE(server.loadConfig(Config{.experimentalCooperativeAnalysis = true}));
    server.setBuildFile("design.f");
    auto top = server.openFile("top.sv");
    auto leaf = server.openFile("leaf.sv");
    const auto uri = top.doc->getURI();
    const lsp::CodeLensParams request{.textDocument = {leaf.doc->getURI()}};

    auto edit = [&](int version, const std::string& instances) {
        server.SlangServer::onDocDidChange(lsp::DidChangeTextDocumentParams{
            .textDocument = {.version = version, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                "module top;\n" + instances + "endmodule\n"}}});
        REQUIRE(server.m_driver->hasPendingDiagnostics());
    };
    auto background = [&] {
        lsp::RequestContext ctx("background/diagnostics", std::nullopt);
        bool projected = false;
        ctx.setCheckpointObserverForTesting([&](std::string_view checkpoint) {
            if (checkpoint == "during projected active selection")
                projected = true;
        });
        server.runBackgroundWork(ctx);
        REQUIRE(projected);
        REQUIRE_FALSE(server.m_driver->hasPendingDiagnostics());
    };

    edit(2, "leaf cancelled();\nleaf other();\n");
    const auto published = server.client.diagnosticPublications.size();
    lsp::RequestContext cancelModel("background/diagnostics", std::nullopt);
    cancelModel.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "during projected hierarchy publication")
            cancelModel.cancel();
    });
    REQUIRE_THROWS_AS(server.runBackgroundWork(cancelModel), lsp::RequestCancelled);
    CHECK(server.client.diagnosticPublications.size() == published);
    REQUIRE(server.m_driver->hasPendingDiagnostics());

    edit(3, "leaf a();\nleaf unfinished;\n");
    background();
    REQUIRE(server.client.diagnosticVersions.at(uri) == 3);
    REQUIRE_FALSE(top.getDiagnostics().empty());
    lsp::RequestContext activeQuery("slang/activeInstance", std::nullopt);
    activeQuery.setCheckpointObserverForTesting([&](std::string_view phase) {
        CHECK(phase != "during projected module path collection");
        CHECK(phase != "during full-model instance indexing");
    });
    const auto active = server.getActiveInstance("leaf", activeQuery);
    REQUIRE(active);
    CHECK(active->instPath == "top.a");
    lsp::RequestContext cancelQuery("textDocument/codeLens", std::nullopt);
    cancelQuery.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "during projected module path collection")
            cancelQuery.cancel();
    });
    REQUIRE_THROWS_AS(server.getDocCodeLens(request, cancelQuery), lsp::RequestCancelled);
    auto lenses = server.getDocCodeLens(request);
    REQUIRE(lenses);
    REQUIRE_FALSE(lenses->empty());
    auto paths = server.getInstancesOfModule("leaf");
    REQUIRE(paths.size() == 2);
    CHECK(paths[0].instPath == "top.a");
    CHECK(paths[1].instPath == "top.unfinished");

    edit(4, "leaf b();\nleaf a();\n");
    background();
    REQUIRE(server.client.diagnosticVersions.at(uri) == 4);
    CHECK(top.getDiagnostics().empty());
    paths = server.getInstancesOfModule("leaf");
    REQUIRE(paths.size() == 2);
    CHECK(paths[0].instPath == "top.b");
    CHECK(paths[1].instPath == "top.a");
    auto finalLenses = server.getDocCodeLens(request);
    REQUIRE(finalLenses);
    CHECK(finalLenses->size() == lenses->size());
}
