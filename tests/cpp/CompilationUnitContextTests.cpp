// SPDX-License-Identifier: MIT
#include "Indexer.h"
#include "ServerDriver.h"
#include "catch2/matchers/catch_matchers.hpp"
#include "catch2/generators/catch_generators.hpp"
#include "document/ShallowAnalysis.h"
#include "document/SlangDoc.h"
#include "utils/ClientHarness.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <rfl/json.hpp>

#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/parsing/Preprocessor.h"

namespace {
namespace fs = std::filesystem;

class UnitWorkspace {
public:
    UnitWorkspace() {
        static std::atomic_uint64_t serial{0};
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (;;) {
            auto candidate = fs::temp_directory_path() /
                             ("slang-unit-context-" + std::to_string(stamp) + "-" +
                              std::to_string(serial++));
            std::error_code error;
            if (fs::create_directory(candidate, error)) {
                root = fs::canonical(candidate);
                break;
            }
            REQUIRE_FALSE(error);
        }
    }
    ~UnitWorkspace() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    fs::path path(std::string_view name) const { return root / name; }
    URI uri(std::string_view name) const { return URI::fromFile(path(name)); }
    void write(std::string_view name, std::string_view text) const {
        fs::create_directories(path(name).parent_path());
        std::ofstream output(path(name), std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output << text;
        output.close();
        REQUIRE(output.good());
    }
    fs::path root;
};

struct UnitDriver {
    Config config;
    Indexer indexer;
    ClientHarness client;
    std::unique_ptr<server::ServerDriver> driver;

    UnitDriver(const UnitWorkspace& workspace, std::string flags,
               std::vector<std::string> preincludes = {}, bool fastCwd = false,
               bool cooperative = false) {
        config.flagsByFile = std::vector<Config::FlagSource>{
            {workspace.path("server.json").string(), std::move(flags)}};
        config.explorePreincludeFiles = std::move(preincludes);
        config.fastCwdSnapshotChecks = fastCwd;
        config.experimentalCooperativeAnalysis = cooperative;
        driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                        workspace.root.string(), nullptr);
    }
};

uint64_t aliasWidth(const std::shared_ptr<slang::syntax::SyntaxTree>& tree,
                    std::string_view packageName, std::string_view aliasName) {
    REQUIRE(tree->diagnostics().empty());
    slang::ast::Compilation compilation;
    compilation.addSyntaxTree(tree);
    auto* package = compilation.getPackage(packageName);
    REQUIRE(package);
    auto* alias = package->find(aliasName);
    REQUIRE(alias);
    return alias->as<slang::ast::TypeAliasType>().getCanonicalType().getBitWidth();
}

void replaceText(server::SlangDoc& doc, std::string text) {
    doc.onChange({lsp::TextDocumentContentChangeWholeDocument{.text = std::move(text)}});
}
} // namespace

TEST_CASE("Document syntax keeps replaced source bytes until its last strong owner",
          "[source-lifetime][document-syntax-lease]") {
    const auto mode = GENERATE("standalone", "preinclude-root", "preinclude-input");
    const bool cancelled = GENERATE(false, true);
    CAPTURE(mode, cancelled);
    const bool preinclude = std::string_view(mode) != "standalone";
    const bool editPrelude = std::string_view(mode) == "preinclude-input";
    UnitWorkspace workspace;
    workspace.write("preamble.sv", "`define FIELD_TYPE byte\n");
    const std::string original = "// retained documentation and declaration spelling\n"
                                 "package p; typedef " +
                                 std::string(preinclude ? "`FIELD_TYPE" : "byte") +
                                 " field_t; endpackage\n";
    workspace.write("owner.sv", original);
    UnitDriver fixture(workspace, "--single-unit --threads 1",
                       preinclude ? std::vector{workspace.path("preamble.sv").string()}
                                  : std::vector<std::string>{});
    auto& driver = *fixture.driver;
    auto doc = driver.getDocument(workspace.uri("owner.sv"));
    if (cancelled) {
        lsp::RequestContext ctx("completed document parse", lsp::ID_t{971});
        ctx.setCheckpointObserverForTesting([&](std::string_view where) {
            if (where == "after syntax parsing")
                ctx.cancel();
        });
        CHECK_THROWS_AS(doc->getSyntaxTree(ctx), lsp::RequestCancelled);
    }
    auto old = cancelled ? doc->getCachedSyntaxTree() : doc->getSyntaxTree();
    REQUIRE(old);
    const auto rendered = old->root().toString();
    std::weak_ptr<slang::syntax::SyntaxTree> weakTree = old;
    const auto editedPath = workspace.path(editPrelude ? "preamble.sv" : "owner.sv");
    std::weak_ptr<void> oldStorage;
    for (auto id : old->getSourceBufferIds()) {
        if (driver.sm.getFullPath(id) == editedPath) {
            auto pins = driver.sm.retainBuffers(std::vector{id});
            REQUIRE(pins.size() == 1);
            oldStorage = pins.front();
            break;
        }
    }
    REQUIRE_FALSE(oldStorage.expired());
    if (editPrelude)
        (void)server::SlangDoc::fromText(driver, workspace.uri("preamble.sv"),
                                       "`define FIELD_TYPE shortint\n");
    else {
        auto next = original;
        next.replace(next.find(preinclude ? "`FIELD_TYPE" : "byte"),
                     preinclude ? 11 : 4, "shortint");
        replaceText(*doc, std::move(next));
    }
    REQUIRE_FALSE(oldStorage.expired());
    CHECK(old->root().toString() == rendered);
    CHECK(aliasWidth(old, "p", "field_t") == 8);
    CHECK(aliasWidth(doc->getSyntaxTree(), "p", "field_t") == 16);
    // An expired weak syntax cache must not retain the old source allocation.
    old.reset();
    CHECK(weakTree.expired());
    if (!editPrelude)
        CHECK(oldStorage.expired());
    // Repeated preinclude reads can leave source-manager aliases of its old
    // FileData. They are separate live owners, not ownership by the weak tree.
    doc.reset();
    fixture.driver.reset();
    CHECK(oldStorage.expired());
}

TEST_CASE("Native single-unit recipes retain root order and unsaved macro inputs",
          "[native-unit]") {
    UnitWorkspace workspace;
    workspace.write("preamble.sv", "`define FIELD_TYPE byte\n");
    workspace.write("owner.sv", "package p; typedef `FIELD_TYPE field_t; endpackage\n");
    workspace.write("poison.svh", "`define FIELD_TYPE bit\n");
    workspace.write("native.f", "preamble.sv\nowner.sv\n");
    UnitDriver fixture(workspace,
                       "--single-unit -F \"" + workspace.path("native.f").string() + "\"",
                       {workspace.path("poison.svh").string()});
    auto& driver = *fixture.driver;
    auto doc = driver.docs.at(workspace.uri("owner.sv"));
    REQUIRE(doc->isNativeCompilationUnit());
    CHECK_FALSE(doc->requiresNativeReplay());
    CHECK(std::vector<fs::path>(doc->getRootPaths().begin(), doc->getRootPaths().end()) ==
          std::vector<fs::path>{workspace.path("preamble.sv"), workspace.path("owner.sv")});
    auto original = doc->getSyntaxTree();
    CHECK(aliasWidth(original, "p", "field_t") == 8);

    auto preamble = server::SlangDoc::fromText(driver, workspace.uri("preamble.sv"),
                                               "`define FIELD_TYPE shortint\n");
    auto changed = doc->getSyntaxTree();
    CHECK(changed != original);
    CHECK(aliasWidth(changed, "p", "field_t") == 16);
    CHECK(doc->getSyntaxTree() == changed);

    replaceText(*doc, "package p; typedef `FIELD_TYPE edited_t; endpackage\n");
    CHECK(aliasWidth(doc->getSyntaxTree(), "p", "edited_t") == 16);
    CHECK(preamble->textMatches("`define FIELD_TYPE shortint\n"));
}

TEST_CASE("Native separate-unit recipes retain per-unit defines include paths and libraries",
          "[native-unit]") {
    UnitWorkspace workspace;
    workspace.write("includes/member.svh", "typedef `FIELD_TYPE field_t;\n");
    workspace.write("owner.sv", "package p;\n`include \"member.svh\"\nendpackage\n");
    workspace.write("unit.f", "+define+FIELD_TYPE=longint\n+incdir+includes\n"
                              "--library unit_library\nowner.sv\n");
    UnitDriver fixture(workspace, "-C \"" + workspace.path("unit.f").string() + "\"");
    auto& driver = *fixture.driver;
    auto doc = driver.docs.at(workspace.uri("owner.sv"));
    REQUIRE(doc->isNativeCompilationUnit());
    REQUIRE_FALSE(doc->requiresNativeReplay());
    REQUIRE(doc->getRootPaths().size() == 1);
    CHECK(doc->getRootPaths().front() == workspace.path("owner.sv"));
    auto original = doc->getSyntaxTree();
    REQUIRE(original->isLibraryUnit);
    REQUIRE(original->getSourceLibrary());
    CHECK(aliasWidth(original, "p", "field_t") == 64);
    const auto& options = original->options().getOrDefault<slang::parsing::PreprocessorOptions>();

    auto member = server::SlangDoc::fromText(driver, workspace.uri("includes/member.svh"),
                                             "typedef `FIELD_TYPE updated_t;\n");
    auto changed = doc->getSyntaxTree();
    CHECK(changed != original);
    CHECK(changed->isLibraryUnit);
    CHECK(changed->getSourceLibrary() == original->getSourceLibrary());
    const auto& changedOptions =
        changed->options().getOrDefault<slang::parsing::PreprocessorOptions>();
    CHECK(changedOptions.predefines == options.predefines);
    CHECK(changedOptions.additionalIncludePaths == options.additionalIncludePaths);
    CHECK(aliasWidth(changed, "p", "updated_t") == 64);
    CHECK(member->textMatches("typedef `FIELD_TYPE updated_t;\n"));

    doc->invalidateSyntax();
    CHECK(aliasWidth(doc->getSyntaxTree(), "p", "updated_t") == 64);
}

TEST_CASE("Native unit recipe survives editor replacement of its primary document",
          "[native-unit]") {
    UnitWorkspace workspace;
    workspace.write("preamble.sv", "`define FIELD_TYPE int\n");
    workspace.write("owner.sv", "package p; typedef `FIELD_TYPE field_t; endpackage\n");
    workspace.write("native.f", "preamble.sv\nowner.sv\n");
    UnitDriver fixture(workspace,
                       "--single-unit -F \"" + workspace.path("native.f").string() + "\"");
    auto& driver = *fixture.driver;
    auto recipe = driver.docs.at(workspace.uri("owner.sv"));
    auto editor = server::SlangDoc::fromText(
        driver, workspace.uri("owner.sv"), "package p; typedef `FIELD_TYPE editor_t; endpackage\n");
    driver.docs[workspace.uri("owner.sv")] = editor;
    CHECK_FALSE(editor->isNativeCompilationUnit());
    CHECK(recipe->isNativeCompilationUnit());
    CHECK(aliasWidth(recipe->getSyntaxTree(), "p", "editor_t") == 32);
    CHECK(recipe->getText() == editor->getText());
}

TEST_CASE("Native inherited macro consumers require SourceLoader replay after invalidation",
          "[native-unit]") {
    UnitWorkspace workspace;
    workspace.write("source.sv", "`define FIELD_TYPE shortint\n");
    workspace.write("consumer.sv", "package p; typedef `FIELD_TYPE field_t; endpackage\n");
    workspace.write("consumer.f", "consumer.sv\n");
    workspace.write("native.f", "source.sv\n-C consumer.f\n");
    UnitDriver fixture(workspace,
                       "--single-unit -F \"" + workspace.path("native.f").string() + "\"");
    auto& driver = *fixture.driver;
    auto doc = driver.docs.at(workspace.uri("consumer.sv"));
    REQUIRE(doc->requiresNativeReplay());
    CHECK(aliasWidth(doc->getSyntaxTree(), "p", "field_t") == 16);
    replaceText(*doc, "package p; typedef `FIELD_TYPE changed_t; endpackage\n");
    CHECK(aliasWidth(doc->getSyntaxTree(), "p", "changed_t") == 16);

    auto source = server::SlangDoc::fromText(driver, workspace.uri("source.sv"),
                                             "`define FIELD_TYPE byte\n");
    CHECK(aliasWidth(doc->getSyntaxTree(), "p", "changed_t") == 8);
    CHECK(driver.docs.at(workspace.uri("consumer.sv")) == doc);
    CHECK(source->textMatches("`define FIELD_TYPE byte\n"));
    driver.openDocument(workspace.uri("consumer.sv"),
                        "package p; typedef `FIELD_TYPE changed_t; endpackage\n", 3, true);
    size_t admissionScans = 0;
    lsp::RequestContext capture("background/diagnostics", std::nullopt);
    capture.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before indexing inherited diagnostic trees")
            ++admissionScans;
    });
    server::ServerDriver::SequentialDiagnosticInputs sequential;
    CHECK_THROWS_WITH(driver.captureDiagnosticSnapshot(capture, &sequential),
                      "isolated diagnostics do not yet encode native inherited macro units");
    CHECK(admissionScans == 1);
    REQUIRE(sequential.graph);
    driver.runPendingDiagnostics(capture, &sequential);
    CHECK(fixture.client.diagnosticVersions.at(workspace.uri("consumer.sv")) == 3);
}

TEST_CASE("Native replay requirement survives when inherited macros leave no provenance",
          "[native-unit]") {
    UnitWorkspace workspace;
    workspace.write("source.sv", "`define UNUSED_INPUT\n");
    workspace.write("consumer.sv", "`undefineall\npackage p; typedef int field_t; endpackage\n");
    workspace.write("consumer.f", "consumer.sv\n");
    workspace.write("native.f", "source.sv\n-C consumer.f\n");
    UnitDriver fixture(workspace,
                       "--single-unit -F \"" + workspace.path("native.f").string() + "\"");
    auto& driver = *fixture.driver;
    auto original = driver.docs.at(workspace.uri("consumer.sv"))->getSyntaxTree();
    auto doc = server::SlangDoc::fromTree(driver, original, true);
    REQUIRE(doc->requiresNativeReplay());
    CHECK(aliasWidth(doc->getSyntaxTree(), "p", "field_t") == 32);
    doc->invalidateSyntax();
    CHECK(aliasWidth(doc->getSyntaxTree(), "p", "field_t") == 32);
    CHECK(doc->requiresNativeReplay());
}

TEST_CASE("Native inherited replay preserves unit defines includes and named library",
          "[native-unit][native-replay]") {
    UnitWorkspace workspace;
    workspace.write("producer.sv", "`define FIELD_TYPE shortint\n");
    workspace.write("include/member.svh", "typedef `FIELD_TYPE field_t;\n");
    workspace.write("consumer.sv", "package p;\n`include \"member.svh\"\n"
                                  "typedef bit[`LOCAL_WIDTH-1:0] local_t; endpackage\n");
    workspace.write("consumer.f", "+define+LOCAL_WIDTH=7\n+incdir+include\n"
                                  "--library inherited_lib\nconsumer.sv\n");
    workspace.write("native.f", "producer.sv\n-C consumer.f\n");
    UnitDriver fixture(workspace, "--single-unit --libraries-inherit-macros -F \"" +
                                     workspace.path("native.f").string() + "\"");
    auto& driver = *fixture.driver;
    auto document = driver.docs.at(workspace.uri("consumer.sv"));
    REQUIRE(document->requiresNativeReplay());
    fs::create_symlink("consumer.sv", workspace.path("alias.sv"));
    driver.openDocument(workspace.uri("consumer.sv"),
                        "package p;\n`include \"member.svh\"\n"
                        "typedef bit[`LOCAL_WIDTH-1:0] local_t; endpackage\n",
                        3, true);
    auto opened = driver.docs.at(workspace.uri("consumer.sv"));
    driver.openDocument(workspace.uri("alias.sv"),
                        "package p;\n`include \"member.svh\"\n"
                        "typedef bit[`LOCAL_WIDTH-1:0] local_t; endpackage\n",
                        9, true);
    auto alias = driver.docs.at(workspace.uri("alias.sv"));
    REQUIRE(alias != opened);
    driver.openDocument(workspace.uri("unrelated.sv"), "module unrelated; endmodule\n", 11, true);
    auto unrelated = driver.docs.at(workspace.uri("unrelated.sv"));
    unsigned graphChecks = 0;
    unsigned inheritedInputChecks = 0;
    unsigned unitLookups = 0;
    unsigned replays = 0;
    lsp::RequestContext ctx("native replay", 969);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before checking configured replay inputs")
            ++graphChecks;
        else if (phase == "before validating refreshed inherited inputs")
            ++inheritedInputChecks;
        else if (phase == "before native compilation-unit syntax lookup")
            ++unitLookups;
        else if (phase == "before configured syntax parsing")
            ++replays;
    });
    auto original = document->getSyntaxTree(ctx);
    CHECK(graphChecks == 0); // The pending protocol revision checks the graph during refresh.
    CHECK(inheritedInputChecks == 1);
    CHECK(unitLookups == 1); // Only the requested document, not its already-checked peers.
    CHECK(replays == 0);
    REQUIRE(original->getSourceLibrary());
    CHECK(aliasWidth(original, "p", "field_t") == 16);
    CHECK(aliasWidth(original, "p", "local_t") == 7);
    auto member = server::SlangDoc::fromText(driver, workspace.uri("include/member.svh"),
                                             "typedef `FIELD_TYPE changed_t;\n");
    auto changed = document->getSyntaxTree(ctx);
    CHECK(graphChecks == 0); // A stale target already forces replay.
    CHECK(replays == 1);
    CHECK(changed->getSourceLibrary() == original->getSourceLibrary());
    CHECK(changed->isLibraryUnit == original->isLibraryUnit);
    CHECK(aliasWidth(changed, "p", "changed_t") == 16);
    CHECK(aliasWidth(changed, "p", "local_t") == 7);
    auto producer = server::SlangDoc::fromText(driver, workspace.uri("producer.sv"),
                                               "`define FIELD_TYPE byte\n");
    auto latest = document->getSyntaxTree(ctx);
    CHECK(graphChecks == 1); // A producer change outside the protocol still needs a graph check.
    CHECK(replays == 2);
    CHECK(aliasWidth(latest, "p", "changed_t") == 8);
    CHECK(aliasWidth(latest, "p", "local_t") == 7);
    CHECK(latest->getSourceLibrary() == original->getSourceLibrary());
    CHECK(driver.docs.at(workspace.uri("consumer.sv")) == opened);
    CHECK(driver.docs.at(workspace.uri("alias.sv")) == alias);
    CHECK(opened->getCachedSyntaxTree() == latest);
    CHECK(alias->getCachedSyntaxTree() == latest);
    CHECK(opened->getVersion() == 3);
    CHECK(alias->getVersion() == 9);
    CHECK(unrelated->getVersion() == 11);
    CHECK_FALSE(unrelated->isNativeCompilationUnit());
    CHECK(unrelated->textMatches("module unrelated; endmodule\n"));
    CHECK(member->textMatches("typedef `FIELD_TYPE changed_t;\n"));
    CHECK(producer->textMatches("`define FIELD_TYPE byte\n"));

    // Checking the consumer can reuse its result during graph validation. A
    // direct replacement of a different tree still invalidates inherited macros.
    CHECK(document->getSyntaxTree() == latest);
    auto directProducer = server::SlangDoc::fromText(driver, workspace.uri("producer.sv"),
                                                     "`define FIELD_TYPE longint\n");
    auto refreshed = document->getSyntaxTree();
    CHECK(aliasWidth(refreshed, "p", "changed_t") == 64);
    CHECK(alias->getCachedSyntaxTree() == refreshed);
    CHECK(alias->getVersion() == 9);
    CHECK(directProducer->textMatches("`define FIELD_TYPE longint\n"));

    lsp::RequestContext changingInputs("native replay", 975);
    std::shared_ptr<server::SlangDoc> replacementMember;
    changingInputs.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before checking configured replay inputs" && !replacementMember)
            replacementMember = server::SlangDoc::fromText(
                driver, workspace.uri("include/member.svh"),
                "typedef `FIELD_TYPE changed_t; typedef bit checked_t;\n");
    });
    auto afterCheckpoint = document->getSyntaxTree(changingInputs);
    REQUIRE(replacementMember);
    CHECK(aliasWidth(afterCheckpoint, "p", "checked_t") == 1);

    driver.openDocument(workspace.uri("producer.sv"), "`define FIELD_TYPE int\n", 12, true);
    auto pendingEdit = document->getSyntaxTree(ctx);
    CHECK(graphChecks == 1);
    CHECK(inheritedInputChecks == 2);
    CHECK(unitLookups == 4);
    CHECK(replays == 3);
    CHECK(aliasWidth(pendingEdit, "p", "changed_t") == 32);
    CHECK(alias->getVersion() == 9);
    CHECK(driver.docs.at(workspace.uri("producer.sv"))->getVersion() == 12);
}

TEST_CASE("Cancelled Native replay keeps published recipes and can retry",
          "[native-unit][native-replay][cancellation]") {
    const std::string boundary = GENERATE("before configured syntax parsing",
                                          "during disposable syntax parsing",
                                          "after configured syntax parsing");
    CAPTURE(boundary);
    UnitWorkspace workspace;
    workspace.write("producer.sv", "`define FIELD_TYPE shortint\n");
    std::string text = "package p; typedef `FIELD_TYPE field_t;\n";
    for (int i = 0; i < 1500; ++i)
        text += "int padding_" + std::to_string(i) + ";\n";
    text += "endpackage\n";
    workspace.write("consumer.sv", text);
    workspace.write("consumer.f", "consumer.sv\n");
    workspace.write("native.f", "producer.sv\n-C consumer.f\n");
    UnitDriver fixture(workspace, "--single-unit --threads 1 -F \"" +
                                     workspace.path("native.f").string() + "\"", {}, false, true);
    auto& driver = *fixture.driver;
    auto document = driver.docs.at(workspace.uri("consumer.sv"));
    const auto original = document->getSyntaxTree();
    const auto previousTrees = driver.driver.syntaxTrees;
    text.replace(text.find("field_t"), 7, "changed_t");
    replaceText(*document, text);
    bool cancelled = false;
    lsp::RequestContext ctx("native replay", lsp::ID_t{970});
    ctx.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == boundary) {
            cancelled = true;
            ctx.cancel();
        }
    });
    CHECK_THROWS_AS(document->getSyntaxTree(ctx), lsp::RequestCancelled);
    REQUIRE(cancelled);
    CHECK(driver.driver.syntaxTrees == previousTrees);
    CHECK(document->getCachedSyntaxTree() == nullptr);
    CHECK(driver.docs.at(workspace.uri("consumer.sv")) == document);
    // Exercise old borrowed tokens under allocation churn after cancellation;
    // the published tree must keep its characters independently of the document.
    std::vector<slang::SmallVector<char>> churn;
    for (int i = 0; i < 32; ++i) {
        slang::SmallVector<char> bytes;
        bytes.resize(text.size() - 1); // original spelling is two characters shorter
        std::fill(bytes.begin(), bytes.end(), 'x');
        churn.push_back(std::move(bytes));
    }
    CHECK(aliasWidth(original, "p", "field_t") == 16);
    CHECK(aliasWidth(document->getSyntaxTree(), "p", "changed_t") == 16);
    CHECK(document->textMatches(text));
}

TEST_CASE("Full model rebuild checks inherited preprocessing once for all units",
          "[native-unit][native-replay]") {
    UnitWorkspace workspace;
    workspace.write("producer.sv", "`define FIELD_TYPE shortint\n");
    workspace.write("first.sv", "package first; typedef `FIELD_TYPE field_t; endpackage\n");
    workspace.write("second.sv", "package second; typedef `FIELD_TYPE field_t; endpackage\n");
    workspace.write("first.f", "first.sv\n");
    workspace.write("second.f", "second.sv\n");
    workspace.write("native.f", "--single-unit --libraries-inherit-macros --threads 1\n"
                                "producer.sv\n-C first.f\n-C second.f\n");
    Config config;
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {workspace.path("native.f").string()}, workspace.root.string());
    REQUIRE(driver);
    REQUIRE(driver->comp);
    client.capabilities.inactiveRegionsSupported = false;
    REQUIRE(driver->docs.at(workspace.uri("first.sv"))->requiresNativeReplay());

    size_t graphChecks = 0;
    size_t unitLookups = 0;
    size_t replays = 0;
    size_t discoveryChecks = 0;
    bool indexing = false;
    lsp::RequestContext ctx("native rebuild", 972);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before checking configured replay inputs")
            ++graphChecks;
        else if (phase == "before native compilation-unit syntax lookup")
            ++unitLookups;
        else if (phase == "before configured syntax parsing")
            ++replays;
        else if (phase == "during full-model module indexing")
            indexing = true;
        else if (phase == "during full-design syntax discovery" && !indexing)
            ++discoveryChecks;
    });
    auto checkModel = [&](unsigned width) {
        indexing = false;
        driver->comp->invalidate();
        auto model = driver->comp->createActiveDesignContext({}, ctx);
        auto& compilation = model.getAnalysis().compilation;
        REQUIRE(compilation.getSyntaxTrees().size() == 3);
        for (auto* name : {"first", "second"}) {
            auto* package = compilation.getPackage(name);
            REQUIRE(package);
            auto* alias = package->find("field_t");
            REQUIRE(alias);
            CHECK(alias->as<slang::ast::TypeAliasType>().getCanonicalType().getBitWidth() == width);
        }
    };
    checkModel(16);
    CHECK(graphChecks == 1);
    CHECK(unitLookups == 0);
    CHECK(replays == 0);
    CHECK(discoveryChecks == 0);

    auto producer = server::SlangDoc::fromText(*driver, workspace.uri("producer.sv"),
                                               "`define FIELD_TYPE byte\n");
    checkModel(8);
    CHECK(graphChecks == 2);
    CHECK(unitLookups == 0);
    CHECK(replays == 1);
    CHECK(discoveryChecks == 3); // Replay is validated before handing off its new trees.
    CHECK(producer->textMatches("`define FIELD_TYPE byte\n"));

    bool replacedWhileIndexing = false;
    size_t indexedAfterReplacement = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase != "during full-model module indexing")
            return;
        if (!std::exchange(replacedWhileIndexing, true)) {
            server::SlangDoc::fromText(*driver, workspace.uri("producer.sv"),
                                      "`define FIELD_TYPE int\n");
        }
        ++indexedAfterReplacement;
    });
    checkModel(32);
    CHECK(indexedAfterReplacement == 6); // Both the supplied and refreshed graphs were indexed.

    auto uri = workspace.uri("first.sv");
    driver->openDocument(uri, "package first; typedef `FIELD_TYPE field_t; endpackage\n", 3);
    driver->onDocDidChange(lsp::DidChangeTextDocumentParams{
        .textDocument = {.version = 4, .uri = uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
            "package first; typedef `FIELD_TYPE field_t; route_missing_type bad; endpackage\n"}}});
    // A query can bring the model and configured revision up to date while
    // its edited document still awaits the complete diagnostic publication.
    driver->comp->createActiveDesignContext({});
    REQUIRE(driver->hasPendingDiagnostics());
    graphChecks = unitLookups = replays = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before checking configured replay inputs")
            ++graphChecks;
        else if (phase == "before native compilation-unit syntax lookup")
            ++unitLookups;
        else if (phase == "before configured syntax parsing")
            ++replays;
    });
    driver->runPendingDiagnostics(ctx);
    CHECK(graphChecks == 1);
    CHECK(unitLookups == 0);
    CHECK(replays == 0);
    CHECK(client.diagnosticVersions.at(uri) == 4);
    const auto& diagnostics = driver->diagClient->renderedDiagnostics().at(uri);
    CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.message.find("route_missing_type") != std::string::npos;
    }));
}

TEST_CASE("Dirty full diagnostics reuse the inherited syntax checked for routing",
          "[native-unit][native-replay]") {
    const bool replaceAfterRouting = GENERATE(false, true);
    UnitWorkspace workspace;
    workspace.write("producer.sv", "`define FIELD_TYPE shortint\n");
    const std::string source = "package consumer; typedef `FIELD_TYPE field_t; endpackage\n";
    workspace.write("consumer.sv", source);
    workspace.write("consumer.f", "consumer.sv\n");
    workspace.write("native.f", "--single-unit --libraries-inherit-macros --threads 1\n"
                                "producer.sv\n-C consumer.f\n");
    Config config;
    config.experimentalCooperativeAnalysis = true;
    Indexer indexer;
    ClientHarness client;
    client.capabilities.inactiveRegionsSupported = false;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {workspace.path("native.f").string()}, workspace.root.string());
    REQUIRE(driver);
    REQUIRE(driver->comp);
    const auto uri = workspace.uri("consumer.sv");
    driver->openDocument(uri, source, 1);
    const std::string edited = "package consumer; typedef `FIELD_TYPE field_t; "
                               "missing_after_routing bad; endpackage\n";
    driver->onDocDidChange({
        .textDocument = {.version = 2, .uri = uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = edited}}});
    auto doc = driver->getDocument(uri);
    REQUIRE(doc->getSyntaxTree());
    REQUIRE(doc->requiresNativeReplay());
    REQUIRE_FALSE(driver->comp->hasCurrentModel());

    size_t graphChecks = 0;
    size_t replays = 0;
    bool replaced = false;
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before checking configured replay inputs")
            ++graphChecks;
        else if (phase == "before configured syntax parsing")
            ++replays;
        else if (replaceAfterRouting && phase == "during full-model module indexing" &&
                 !std::exchange(replaced, true)) {
            server::SlangDoc::fromText(*driver, workspace.uri("producer.sv"),
                                      "`define FIELD_TYPE missing_producer_type\n");
        }
    });
    driver->runPendingDiagnostics(ctx);
    CHECK(replaced == replaceAfterRouting);
    if (!replaceAfterRouting)
        CHECK(graphChecks == 1);
    CHECK(replays == size_t(replaceAfterRouting));
    CHECK(doc->textMatches(edited));
    CHECK(client.diagnosticVersions.at(uri) == 2);
    const auto& diagnostics = driver->diagClient->renderedDiagnostics().at(uri);
    CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.message.find("missing_after_routing") != std::string::npos;
    }));
    CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.message.find("missing_producer_type") != std::string::npos;
    }) == replaceAfterRouting);
}

TEST_CASE("Frozen hierarchy refusal reuses synchronized inherited syntax",
          "[native-unit][native-replay][frozen-instance]") {
    const bool includeAncestors = GENERATE(false, true);
    UnitWorkspace workspace;
    const std::string modules = "module leaf; dep::field_t payload; endmodule\n"
                                "module top; leaf u(); endmodule\n";
    workspace.write("root.sv", "`define FIELD_TYPE logic[15:0]\n" + modules);
    workspace.write("dep.sv", "package dep; typedef `FIELD_TYPE field_t; endpackage\n");
    workspace.write("dep.f", "--library dependency\ndep.sv\n");
    workspace.write("native.f", "--single-unit --libraries-inherit-macros --threads 1 --top top\n"
                                "root.sv\n-C dep.f\n");
    Config config;
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {workspace.path("native.f").string()}, workspace.root.string());
    REQUIRE(driver);
    REQUIRE(driver->comp);
    auto& model = *driver->comp;
    auto query = [&](const lsp::RequestContext& ctx) {
        return includeAncestors ? rfl::json::write(model.getScopes("top.u", ctx))
                                : rfl::json::write(model.getScope("top.u", ctx));
    };
    const auto native = query({});
    REQUIRE(native.find("payload") != std::string::npos);
    model.configureFrozenInstances({"top.u"}, 1024 * 1024,
                                   [](const lsp::RequestContext&) { return true; }, {});
    REQUIRE(model.frozenInstances()->selected("top.u"));

    size_t graphChecks = 0;
    size_t unitLookups = 0;
    size_t replays = 0;
    lsp::RequestContext ctx("hierarchy", 973);
    size_t sourceProofCollections = 0;
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before checking configured replay inputs")
            ++graphChecks;
        else if (phase == "before native compilation-unit syntax lookup")
            ++unitLookups;
        else if (phase == "before configured syntax parsing")
            ++replays;
        else if (phase == "before collecting instance hierarchy source proof")
            ++sourceProofCollections;
    });
    CHECK(query(ctx) == native);
    CHECK(graphChecks == 1);
    CHECK(unitLookups == 0);
    CHECK(model.frozenInstances()->statistics().lastReason ==
          "instance certificate requires current, error-free ordinary syntax inputs");

    auto edited = server::SlangDoc::fromText(*driver, workspace.uri("root.sv"),
                                             "`define FIELD_TYPE logic[7:0]\n" + modules);
    auto current = query(ctx);
    CHECK(current != native);
    CHECK(current.find("[7:0]") != std::string::npos);
    CHECK(graphChecks == 2); // One full graph check per query, including the rebuild.
    CHECK(unitLookups == 0);
    CHECK(replays == 1);
    CHECK(sourceProofCollections == 0);
    REQUIRE(edited);
}

TEST_CASE("Frozen hierarchy refusal hands independent units to native binding",
          "[native-unit][frozen-instance]") {
    const bool includeAncestors = GENERATE(false, true);
    UnitWorkspace workspace;
    workspace.write("root.sv", "module leaf; dep::field_t payload; endmodule\n"
                               "module top; leaf u(); endmodule\n");
    workspace.write("dep.sv", "package dep; typedef logic[15:0] field_t; endpackage\n");
    workspace.write("dep.f", "--library dependency\ndep.sv\n");
    workspace.write("native.f", "--threads 1 --top top\nroot.sv\n-C dep.f\n");
    Config config;
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {workspace.path("native.f").string()}, workspace.root.string());
    REQUIRE(driver);
    REQUIRE(driver->comp);
    auto& model = *driver->comp;
    REQUIRE_FALSE(driver->docs.at(workspace.uri("dep.sv"))->requiresNativeReplay());
    model.configureFrozenInstances({"top.u"}, 1024 * 1024,
                                   [](const lsp::RequestContext&) { return true; }, {});
    REQUIRE(model.frozenInstances()->selected("top.u"));

    auto edited = server::SlangDoc::fromText(*driver, workspace.uri("dep.sv"),
                                             "package dep; typedef logic[7:0] field_t; endpackage\n");
    REQUIRE(edited);
    REQUIRE(model.hasCurrentModel());
    size_t unitLookups = 0;
    lsp::RequestContext ctx("hierarchy", 974);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before native compilation-unit syntax lookup")
            ++unitLookups;
    });
    const auto result = includeAncestors ? rfl::json::write(model.getScopes("top.u", ctx))
                                         : rfl::json::write(model.getScope("top.u", ctx));
    CHECK(result.find("[7:0]") != std::string::npos);
    CHECK(unitLookups == 2);
    CHECK(model.frozenInstances()->statistics().lastReason ==
          "instance certificate requires current, error-free ordinary syntax inputs");
}

TEST_CASE("A late frozen scope refusal reuses the configured hierarchy plan",
          "[native-unit][scope-semantic]") {
    UnitWorkspace workspace;
    workspace.write("top.sv", "module leaf; logic [15:0] payload; endmodule\n"
                              "module top; leaf u(); endmodule\n");
    workspace.write("native.f", "--single-unit --threads 1 --top top\ntop.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"missing_package"},
        .instances = std::vector<std::string>{"top.u"}};
    Indexer indexer;
    ClientHarness client;

    const auto tracePath = workspace.path("startup.tsv");
    std::optional<std::string> previousTrace;
    if (const auto* value = std::getenv("SLANG_UVM_PHASE_TRACE"))
        previousTrace = value;
    setenv("SLANG_UVM_PHASE_TRACE", tracePath.c_str(), 1);
    const auto restoreTrace = slang::ScopeGuard([&] {
        if (previousTrace)
            setenv("SLANG_UVM_PHASE_TRACE", previousTrace->c_str(), 1);
        else
            unsetenv("SLANG_UVM_PHASE_TRACE");
    });
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"native.f"}, workspace.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->comp);
    CHECK(rfl::json::write(driver->scopeLibraryStatus()).find("unresolved-scope-selection") !=
          std::string::npos);
    CHECK(rfl::json::write(driver->comp->getScope("top.u")).find("[15:0]") != std::string::npos);

    const auto uri = workspace.uri("top.sv");
    driver->openDocument(uri, "module leaf; logic [15:0] payload; endmodule\n"
                              "module top; leaf u(); endmodule\n", 1);
    driver->onDocDidChange({
        .textDocument = {.version = 2, .uri = uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
            "module leaf; logic [7:0] payload; assign payload = new_error; endmodule\n"
            "module top; leaf u(); endmodule\n"}}});
    CHECK(rfl::json::write(driver->comp->getScope("top.u")).find("[7:0]") != std::string::npos);
    driver->runPendingDiagnostics({});
    CHECK(client.diagnosticVersions.at(uri) == 2);
    const auto& diagnostics = driver->diagClient->renderedDiagnostics().at(uri);
    CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.message.find("new_error") != std::string::npos;
    }));

    std::ifstream stream(tracePath);
    const std::string trace(std::istreambuf_iterator<char>{stream}, {});
    constexpr std::string_view reuse = "\tmodel-native-scope-plan-reused\t";
    const auto hit = trace.find(reuse);
    REQUIRE(hit != std::string::npos);
    CHECK(trace.find(reuse, hit + reuse.size()) == std::string::npos);
}

TEST_CASE("An unresolved explicit frozen declaration reports hierarchy from the native model",
          "[native-unit][scope-semantic]") {
    const bool missingTop = GENERATE(false, true);
    const bool missingModule = GENERATE(false, true);
    UnitWorkspace workspace;
    workspace.write("design.sv", "module leaf; endmodule\n"
                                 "module branch #(parameter int N=1);\n"
                                 "  if (N) begin : enabled leaf u(); end\n"
                                 "endmodule\n"
                                 "module top; branch a(), b(), c(); endmodule\n");
    workspace.write("native.f", missingTop
                                    ? "--single-unit --threads 1 --top top --top missing\ndesign.sv\n"
                                    : "--single-unit --threads 1 --top top\ndesign.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = missingModule ? std::vector<std::string>{}
                                  : std::vector<std::string>{"missing_package"},
        .modules = missingModule ? std::vector<std::string>{"missing_module"}
                                 : std::vector<std::string>{},
        .instances = missingTop ? std::vector<std::string>{"top", "missing"}
                                : std::vector<std::string>{"top"}};
    Indexer indexer;
    ClientHarness client;
    auto candidate = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"native.f"}, workspace.root.string(), nullptr, true);
    REQUIRE(candidate);
    REQUIRE(candidate->comp);
    const auto status = rfl::json::write(candidate->scopeLibraryStatus());
    CHECK(status.find("\"modules\":[\"branch\",\"leaf\",\"top\"]") != std::string::npos);
    const auto category = missingTop ? "unresolved-hierarchy-selection" :
                                       "unresolved-scope-selection";
    CHECK(status.find(category) != std::string::npos);

    Indexer nativeIndexer;
    ClientHarness nativeClient;
    config.experimentalScopeSemanticCache = false;
    auto native = server::ServerDriver::createFromFileLists(
        nativeIndexer, nativeClient, config, {"native.f"}, workspace.root.string(), nullptr, true);
    REQUIRE(native);
    REQUIRE(native->comp);
    CHECK(rfl::json::write(candidate->comp->getScope("top.a.enabled.u")) ==
          rfl::json::write(native->comp->getScope("top.a.enabled.u")));
    const auto& observed = candidate->diagClient->renderedDiagnostics();
    const auto& expected = native->diagClient->renderedDiagnostics();
    REQUIRE(observed.size() == expected.size());
    for (const auto& [uri, diagnostics] : observed) {
        REQUIRE(expected.contains(uri));
        CHECK(rfl::json::write(diagnostics.values()) == rfl::json::write(expected.at(uri).values()));
    }
}

TEST_CASE("Fast cwd preserves native filelist single-unit macro order after unsaved edits",
          "[fast-cwd]") {
    UnitWorkspace workspace;
    workspace.write("preamble.sv", "`define FIELD_TYPE byte\n");
    workspace.write("owner.sv", "package p; typedef `FIELD_TYPE field_t; endpackage\n");
    workspace.write("poison.svh", "`define FIELD_TYPE bit\n");
    workspace.write("nested/native.f", "../preamble.sv\n../owner.sv\n");
    workspace.write("native.f", "-F nested/native.f\n");
    for (bool fast : {false, true}) {
        UnitDriver fixture(workspace,
                           "--threads 4 --single-unit -F \"" + workspace.path("native.f").string() +
                               "\"",
                           {workspace.path("poison.svh").string()}, fast);
        auto& driver = *fixture.driver;
        auto doc = driver.docs.at(workspace.uri("owner.sv"));
        REQUIRE(doc->isNativeCompilationUnit());
        CHECK(aliasWidth(doc->getSyntaxTree(), "p", "field_t") == 8);
        auto preamble = server::SlangDoc::fromText(driver, workspace.uri("preamble.sv"),
                                                   "`define FIELD_TYPE shortint\n");
        CHECK(aliasWidth(doc->getSyntaxTree(), "p", "field_t") == 16);
        replaceText(*doc, "package p; typedef `FIELD_TYPE edited_t; endpackage\n");
        CHECK(aliasWidth(doc->getSyntaxTree(), "p", "edited_t") == 16);
        CHECK(preamble->textMatches("`define FIELD_TYPE shortint\n"));
    }
}

TEST_CASE("Configured package includes retain the filelist provider across edits",
          "[native-unit][configured-package-provider]") {
    UnitWorkspace workspace;
    workspace.write("vendor/base_pkg.sv",
                    "package base_pkg; class Base; int inherited; endclass endpackage\n");
    workspace.write("env/base_pkg.sv", "package base_pkg; int wrong; endpackage\n");
    workspace.write("env/env_pkg.sv", "package env_pkg; import base_pkg::*;\n"
                                      "`include \"item.svh\"\nendpackage\n");
    workspace.write("env/item.svh", "class Item extends Base; int own; endclass\n");
    workspace.write("top.sv", "module top; env_pkg::Item item; endmodule\n");
    workspace.write("design.f", "vendor/base_pkg.sv\nenv/env_pkg.sv\ntop.sv\n");
    Config config;
    config.flagsByFile = std::vector<Config::FlagSource>{
        {workspace.path("server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            workspace.root.string(), nullptr, true);
    REQUIRE(driver);
    driver->getDocument(workspace.uri("env/base_pkg.sv"))->getSyntaxTree();
    for (int version = 1; version <= 6; ++version) {
        auto text = "class Item extends Base; int own" + std::to_string(version) + "; endclass\n";
        if (version == 1)
            driver->openDocument(workspace.uri("env/item.svh"), text, version, true);
        else
            driver->onDocDidChange(
                {.textDocument = {.version = version, .uri = workspace.uri("env/item.svh")},
                 .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text}}});
        auto compilation =
            driver->getDocument(workspace.uri("env/item.svh"))->getAnalysis()->getCompilation();
        auto package = compilation->getPackage("env_pkg");
        REQUIRE(package);
        auto item = package->find("Item");
        REQUIRE(item);
        auto base = item->as<slang::ast::ClassType>().getBaseClass();
        REQUIRE(base);
        REQUIRE(base->isClass());
        CHECK(base->as<slang::ast::ClassType>().find("inherited"));
        CHECK(item->as<slang::ast::ClassType>().find("own" + std::to_string(version)));
        CHECK(compilation->getPackage("base_pkg")->find("wrong") == nullptr);
    }
}
