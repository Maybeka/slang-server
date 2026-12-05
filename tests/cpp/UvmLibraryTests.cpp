// SPDX-License-Identifier: MIT
#include "ServerDriver.h"
#include "ast/ScopeBodyCache.h"
#include "ast/ScopePreparationReport.h"
#include "ast/InstanceIndexer.h"
#include "ast/ServerCompilationAnalysis.h"
#include "ast/TrustedUvmLibrary.h"
#include "completions/CompletionContext.h"
#include "completions/MemberCompletions.h"
#include "utils/ServerHarness.h"
#include "util/UvmParseArtifact.h"
#include "util/QueryText.h"
#include <catch2/generators/catch_generators.hpp>
#include <fstream>
#include <sstream>
#include <rfl/json.hpp>

#include "slang/analysis/AnalysisManager.h"
#include "slang/analysis/AnalysisQueries.h"
#include "slang/analysis/ValueDriver.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/symbols/AttributeSymbol.h"
#include "slang/ast/symbols/CoverSymbols.h"
#include "slang/ast/EvalContext.h"
#include "slang/util/String.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/TypePrinter.h"
#include "slang/diagnostics/TextDiagnosticClient.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/util/OS.h"
#include "slang/util/ScopeGuard.h"

namespace {
namespace fs = std::filesystem;
using namespace slang;
std::vector<std::string> diagnosticMessages(const SourceManager& sources,
                                            const Diagnostics& diagnostics) {
    std::vector<std::string> rendered;
    for (const auto& diagnostic : diagnostics) {
        Diagnostics one;
        one.push_back(diagnostic);
        rendered.push_back(DiagnosticEngine::reportAll(sources, one));
    }
    std::ranges::sort(rendered);
    return rendered;
}
struct LibraryWorkspace {
    fs::path oldCwd = fs::current_path();
    inline static unsigned next = 0;
    fs::path root = fs::weakly_canonical(fs::temp_directory_path()) /
                    fmt::format("slang-uvm-path-{}-{}", OS::getpid(), next++);
    fs::path library = root / "third party/uvm ?sources";
    fs::path entry = library / "vendor_entry.sv";
    std::string source = "`include \"uvm_macros.svh\"\npackage uvm_pkg; "
                         "localparam int X=`VALUE; class object; int field; endclass endpackage\n";
    LibraryWorkspace() {
        fs::create_directories(library);
        write(entry, source);
        write(library / "uvm_macros.svh", "`define PASS(a) a\n");
        write(root / "consumer.sv", "`include \"uvm_macros.svh\"\nmodule consumer; "
                                    "uvm_pkg::object obj; localparam int Y=`PASS(1); endmodule\n");
        fs::current_path(root);
    }
    ~LibraryWorkspace() {
        fs::current_path(oldCwd);
        fs::remove_all(root);
    }
    void write(const fs::path& path, std::string_view text) {
        fs::create_directories(path.parent_path());
        std::ofstream out(path);
        REQUIRE(out.good());
        out << text;
    }
    Config config(bool cache = true) {
        Config result;
        result.uvm = Config::UvmConfig{.sourceDirectory = "third party/uvm ?sources",
                                       .entryFile = "vendor_entry.sv"};
        result.experimentalUvmPrefixCache = cache;
        result.flagsByFile = std::vector<Config::FlagSource>{
            {(root / "server.json").string(), "--single-unit --threads 1 -DVALUE=1"}};
        return result;
    }
};
std::shared_ptr<syntax::SyntaxTree> prepared(server::ServerDriver& driver) {
    for (auto& [_, doc] : driver.docs)
        if (auto tree = doc->getPreparedLibraryPrefix())
            return tree;
    return {};
}
int parameterValue(const std::shared_ptr<syntax::SyntaxTree>& tree) {
    ast::Compilation compilation;
    compilation.addSyntaxTree(tree);
    auto* package = compilation.getPackage("uvm_pkg");
    REQUIRE(package);
    auto* value = package->find("X");
    REQUIRE(value);
    return *value->as<ast::ParameterSymbol>().getValue().integer().as<int>();
}
struct LibraryAccess : server::CompletionQuery {
    using CompletionQuery::getIndexedSyntaxTree;
};
} // namespace

TEST_CASE("Full-unit macro facts respect opt-in and survive trusted library retirement",
          "[uvm-library][macro-proof]") {
    LibraryWorkspace files;
    const int mode = GENERATE(0, 1, 2, 3);
    auto config = files.config(false);
    CHECK_FALSE(config.experimentalMethodBodyMacroProof.value());
    config.experimentalUvmSemanticCache = true;
    config.experimentalMethodBodyQueries = true;
    config.experimentalMethodBodyMacroProof = mode != 0;
    config.methodBodyMacroProofMaxMiB = mode == 2 ? 0 : mode == 3 ? 1 : 16;
    config.compilationFilelist = "design.f";
    files.write(files.root / "design.f",
                "\"third party/uvm ?sources/vendor_entry.sv\"\nconsumer.sv\n");
    files.write(files.entry, "`ifdef ABSENT_UVM\n`define UNREACHED 1\n`endif\n" + files.source);
    files.write(files.root / "consumer.sv",
                "`ifdef ABSENT_USER\n`define USER_BRANCH 1\n`endif\n"
                "package user_pkg; class Test extends uvm_pkg::object; "
                "function int run(); return `PASS(1); endfunction endclass endpackage\n");
    Indexer indexer;
    ClientHarness client;
    auto current = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(current);
    auto setting = current->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    REQUIRE(library);
    REQUIRE(current->driver.precompiledUvm);
    const auto* root = &current->driver.precompiledUvm->root();
    const bool tracked = mode == 1 || mode == 3;
    auto verify = [&] {
        REQUIRE(current->driver.precompiledUvm);
        CHECK(&current->driver.precompiledUvm->root() == root);
        const auto& prefix = current->driver.precompiledUvm->getPreprocessorMetadata();
        CHECK(prefix.macroAccessTrackingComplete == tracked);
        CHECK(prefix.macroAccessNames.contains("ABSENT_UVM") == tracked);
        bool userFound = false;
        for (const auto& tree : current->driver.syntaxTrees) {
            if (!tree->getPreprocessorMetadata().macroAccessNames.contains("ABSENT_USER"))
                continue;
            userFound = true;
            CHECK(tree->getPreprocessorMetadata().macroAccessTrackingComplete);
            CHECK(tree->getPreprocessorMetadata().macroAccessEndedAtEof);
            CHECK(tree->getPreprocessorMetadata().macroAccessNames.contains("ABSENT_UVM"));
        }
        CHECK(userFound == tracked);
        // A successful private fragment EOF cannot certify the full source unit.
        auto options = current->driver.createParseOptionBag();
        server::QueryText fragment(current->sm, (files.root / "fragment.sv").string(),
                                    "module fragment; endmodule\n");
        auto tree = fragment.parse(options);
        CHECK_FALSE(tree->getPreprocessorMetadata().macroAccessTrackingComplete);
        CHECK(tree->getPreprocessorMetadata().macroAccessNames.empty());
    };
    verify();
    for (int i = 0; i < 3; ++i) {
        current->preserveTrustedUvmForRetirement();
        auto next = server::ServerDriver::createForExplore(indexer, client, config,
                                                           files.root.string(), current.get(),
                                                           true, true);
        REQUIRE(next);
        REQUIRE(next->options.get<server::TrustedUvmImport>());
        CHECK(next->options.get<server::TrustedUvmImport>()->library == library);
        current = std::move(next);
        verify();
    }
}

TEST_CASE("Retained UVM macro proof changes preserve the original syntax namespace",
          "[uvm-library][macro-proof-transition]") {
    LibraryWorkspace files;
    auto config = files.config(false);
    config.experimentalUvmSemanticCache = true;
    config.experimentalMethodBodyQueries = true;
    config.compilationFilelist = "design.f";
    files.write(files.root / "design.f",
                "\"third party/uvm ?sources/vendor_entry.sv\"\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto current = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(current);
    REQUIRE(current->options.get<server::TrustedUvmImport>());
    auto library = current->options.get<server::TrustedUvmImport>()->library;
    const auto* root = &current->driver.precompiledUvm->root();
    for (auto budget : {16u, 1u, 0u, 16u}) {
        config.experimentalMethodBodyMacroProof = true;
        config.methodBodyMacroProofMaxMiB = budget;
        for (int repeat = 0; repeat < 2; ++repeat) {
            current->preserveTrustedUvmForRetirement();
            auto next = server::ServerDriver::createForExplore(indexer, client, config,
                                                               files.root.string(), current.get(),
                                                               true, true);
            REQUIRE(next);
            REQUIRE(next->options.get<server::TrustedUvmImport>());
            CHECK(next->options.get<server::TrustedUvmImport>()->library == library);
            REQUIRE(next->driver.precompiledUvm);
            CHECK(&next->driver.precompiledUvm->root() == root);
            const auto& facts = next->driver.precompiledUvm->getPreprocessorMetadata();
            CHECK(facts.macroAccessTrackingComplete == (budget != 0));
            CHECK(facts.macroAccessNames.contains("VALUE") == (budget != 0));
            CHECK(parameterValue(next->driver.precompiledUvm) == 1);
            current = std::move(next);
        }
    }
}

TEST_CASE("Trusted UVM retains semantic identities through edits and source retirement",
          "[uvm-library][uvm-semantic]") {
    LibraryWorkspace files;
    auto config = files.config(false);
    config.experimentalUvmSemanticCache = true;
    config.compilationFilelist = "design.f";
    files.write(files.root / "design.f",
                "\"third party/uvm ?sources/vendor_entry.sv\"\nconsumer.sv\n");
    auto source = [](int value) {
        return fmt::format("package user_pkg; class Test extends uvm_pkg::object; "
                           "localparam int V={}; endclass endpackage\n",
                           value);
    };
    files.write(files.root / "consumer.sv", source(0));
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::TrustedUvmImport>();
    INFO(rfl::json::write(driver->trustedUvmStatus()));
    REQUIRE(setting);
    auto library = setting->library;
    REQUIRE(library);
    auto package = library->compilation->getPackage("uvm_pkg");
    auto object = package->find("object");
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, source(0), 1, true);
    auto verify = [&](server::ServerDriver& current, int value) {
        auto analysis = current.getDocument(uri)->getAnalysis();
        auto& compilation = *analysis->getCompilation();
        CHECK(compilation.getSemanticDiagnostics().empty());
        REQUIRE(compilation.getPackage("uvm_pkg") == package);
        auto type = compilation.getPackage("user_pkg")->find("Test");
        REQUIRE(type);
        CHECK(type->as<ast::ClassType>().getBaseClass() == object);
        auto parameter = type->as<ast::ClassType>().find("V");
        REQUIRE(parameter);
        CHECK(*parameter->as<ast::ParameterSymbol>().getValue().integer().as<int>() == value);
    };
    verify(*driver, 0);
    for (int value = 1; value <= 4; ++value) {
        driver->onDocDidChange({.textDocument = {.version = value + 1, .uri = uri},
                                .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                                    .text = source(value)}}});
        verify(*driver, value);
    }
    const auto generation = library->generation;
    CHECK(library->consumers.load() >= 5);
    driver->preserveTrustedUvmForRetirement();
    auto replacement = server::ServerDriver::createForExplore(indexer, client, config,
                                                              files.root.string(), driver.get(),
                                                              true, true);
    REQUIRE(replacement);
    REQUIRE(replacement->options.get<server::TrustedUvmImport>());
    CHECK(replacement->options.get<server::TrustedUvmImport>()->library == library);
    CHECK(&replacement->sm != &driver->sm);
    CHECK(replacement->sm.sharesImmutablePrefix(driver->sm));
    driver.reset();
    verify(*replacement, 4);
    CHECK(library->generation == generation);
    std::weak_ptr<const void> retiredSourceOwner =
        replacement->options.get<server::TrustedUvmImport>()->sourceOwner;
    std::weak_ptr<const void> retiredLibrarySource = library->sourceOwner;
    auto retainedAnalysis = replacement->getDocument(uri)->getAnalysis();
    auto retainedCompilation = retainedAnalysis->getCompilation();
    const auto retainedBuffer = retainedAnalysis->getBuffer();
    retainedAnalysis.reset();
    // Provider changes are intentionally unapplied until explicit reconstruction.
    files.write(files.entry, "package uvm_pkg; localparam int X=42; "
                             "class object; int newer; endclass endpackage\n");
    replacement->onWorkspaceDidChangeWatchedFiles(
        {.changes = {{.uri = URI::fromFile(files.entry), .type = lsp::FileChangeType::Changed}}});
    verify(*replacement, 4);
    replacement->invalidateUvmParseCache();
    auto rebuilt = server::ServerDriver::createForExplore(indexer, client, config,
                                                          files.root.string(), replacement.get(),
                                                          true, true);
    REQUIRE(rebuilt);
    auto refreshed = rebuilt->options.get<server::TrustedUvmImport>();
    REQUIRE(refreshed);
    CHECK(refreshed->library->generation != generation);
    auto newObject = refreshed->library->compilation->getPackage("uvm_pkg")->find("object");
    CHECK(newObject != object);
    REQUIRE(newObject->as<ast::ClassType>().find("newer"));
    replacement.reset();
    auto expectedSource = source(4);
    expectedSource.push_back('\0');
    CHECK(retainedCompilation->getSourceManager()->getSourceText(retainedBuffer) == expectedSource);
    CHECK_FALSE(retiredSourceOwner.expired());
    retainedCompilation.reset();
    CHECK(retiredSourceOwner.expired());
    library.reset();
    CHECK(retiredLibrarySource.expired());
}

TEST_CASE("Initial fixed provider isolation borrows the native parse and raw read history",
          "[scope-semantic][scope-initial-source-reuse]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", "module stable; endmodule\n");
    files.write(files.root / "consumer.sv", "module top; stable u(); endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto bootstrap = std::make_unique<server::ServerDriver>(indexer, client, config,
                                                            std::vector<std::string>{"design.f"},
                                                            files.root.string(), true);
    REQUIRE(bootstrap->options.get<server::TrustedUvmImport>());
    REQUIRE(bootstrap->driver.syntaxTrees.size() == 1);
    const auto tree = bootstrap->driver.syntaxTrees.front();
    auto consumer = std::make_unique<server::ServerDriver>(
        indexer, client, config, std::vector<std::string>{"design.f"}, files.root.string(), true,
        bootstrap.get(), nullptr, true, nullptr, true);
    REQUIRE(consumer->driver.syntaxTrees.size() == 1);
    CHECK(&consumer->driver.syntaxTrees.front()->root() == &tree->root());
    CHECK(&consumer->driver.syntaxTrees.front()->sourceManager() == &consumer->sm);
    CHECK(&consumer->sm != &bootstrap->sm);
    auto graph = tree->getSourceBufferIds();
    const auto recorded = consumer->sm.captureSnapshot(graph);
    CHECK(recorded.files.size() == bootstrap->sm.captureSnapshot(graph).files.size());
    CHECK_FALSE(consumer->sm.sourceWitnessFailure({}));
    // Promotion can borrow semantic providers without borrowing their native
    // parse. It must not create a stitched retirement prefix whose retained
    // syntax owners inflate admission for the first complete design.
    auto promotion = std::make_unique<server::ServerDriver>(
        indexer, client, config, std::vector<std::string>{"design.f"}, files.root.string(), true,
        bootstrap.get(), nullptr, true);
    REQUIRE(promotion->driver.syntaxTrees.size() == 1);
    CHECK(&promotion->driver.syntaxTrees.front()->root() != &tree->root());
    CHECK(rfl::json::write(promotion->scopeLibraryStatus()).find("\"syntaxResumes\":0") !=
          std::string::npos);
    auto* provider = bootstrap->options.get<server::TrustedUvmImport>()
                         ->library->compilation->getSourceManager();
    const auto bytes = provider->getMemoryUsage();
    consumer->sm.assignText("unrelated-edit.sv", std::string(1024 * 1024, 'x'));
    CHECK(provider->getMemoryUsage() == bytes);
    files.write(files.root / "consumer.sv", "module top; int changed; endmodule\n");
    CHECK(consumer->sm.sourceWitnessFailure({}).has_value());
}

TEST_CASE("Retirement resumes a fixed prefix with current native loader inputs",
          "[scope-semantic][scope-retirement-prefix]") {
    const bool reorder = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "`define FIXED_VALUE 37\nmodule stable; endmodule\n");
    files.write(files.root / "side.sv", "module side; endmodule\n");
    const std::string disk =
        "module top; stable u(); localparam int V=`FIXED_VALUE+1; endmodule\n";
    const std::string edited =
        "module top; stable u(); localparam int V=`FIXED_VALUE+9; endmodule\n";
    files.write(files.root / "consumer.sv", disk);
    files.write(files.root / "design.f", "fixed.sv\nside.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->options.get<server::TrustedUvmImport>());
    const auto library = driver->options.get<server::TrustedUvmImport>()->library;
    auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, edited, 2, true);
    if (reorder)
        files.write(files.root / "design.f", "side.sv\nfixed.sv\nconsumer.sv\n");
    driver->preserveTrustedUvmForRetirement();
    auto replacement = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), driver.get(), true, true);
    REQUIRE(replacement);
    CHECK_FALSE(bool(replacement->driver.sourceLoader.singleUnitParseOverride));
    CHECK(replacement->options.get<server::TrustedUvmImport>()->library == library);
    INFO(rfl::json::write(replacement->scopeLibraryStatus()));
    CHECK(rfl::json::write(replacement->scopeLibraryStatus())
              .find(reorder ? "\"syntaxResumes\":0" : "\"syntaxResumes\":1") !=
          std::string::npos);
    auto& body = replacement->comp->getInstancesOfModule("top").front()->body;
    CHECK(body.find("V")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 46);
    CHECK(body.getCompilation().getSemanticDiagnostics().empty());
    driver.reset();
    CHECK(body.find("V")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 46);
}

TEST_CASE("Native retirement retains fixed semantics and edited root or include text",
          "[scope-semantic][scope-retirement-fixed-edit]") {
    const bool header = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const std::string rootText =
        "module stable;\n`include \"fixed.svh\"\nendmodule\n";
    const std::string headerText = "localparam int N=37;\n";
    files.write(files.root / "fixed.sv", rootText);
    files.write(files.root / "fixed.svh", headerText);
    files.write(files.root / "consumer.sv", "module top; stable u(); endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->options.get<server::TrustedUvmImport>());
    const auto generation = driver->options.get<server::TrustedUvmImport>()->library->generation;
    const auto uri = URI::fromFile(files.root / (header ? "fixed.svh" : "fixed.sv"));
    driver->openDocument(uri, header ? headerText : rootText, 1, true);
    const std::string edited = header ? "localparam int N=99;\n"
                                      : "module stable; int edited;\n"
                                        "`include \"fixed.svh\"\nendmodule\n";
    driver->onDocDidChange(
        {.textDocument = {.version = 2, .uri = uri},
         .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = edited}}});
    driver->preserveTrustedUvmForRetirement();
    auto retired = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), driver.get(), true, true);
    REQUIRE(retired);
    CHECK(retired->editorText(uri).starts_with(edited));
    CHECK(retired->editorVersion(uri) == 2);
    CHECK(retired->getDocument(uri)->getText().starts_with(header ? headerText : rootText));
    CHECK(retired->options.get<server::TrustedUvmImport>()->library->generation == generation);
    auto rebuilt = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), retired.get(), true, true);
    REQUIRE(rebuilt);
    CHECK(rebuilt->getDocument(uri)->getText().starts_with(edited));
    CHECK(rebuilt->options.get<server::TrustedUvmImport>()->library->generation != generation);
    CHECK(rebuilt->comp->getInstancesOfModule("top").size() == 1);
}

TEST_CASE("Cancelled RTL consumers release models and evicted source generations",
          "[scope-semantic][scope-source-lifetime]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 1};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "module stable #(parameter int N=1)(input int a, output int y);\n"
                "assign y=a+N; endmodule\n");
    auto source = [](int n) {
        return fmt::format("module top(input int a, output int y); "
                           "stable #(.N({})) u(.*); endmodule\n",
                           n);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    constexpr size_t unrelatedBytes = 4 * 1024 * 1024;
    {
        // Reproduce the original ownership mechanism without the factory's
        // isolation step. The real editor factory must never expose this setup
        // driver to subsequent editing.
        auto bootstrap = std::make_unique<server::ServerDriver>(
            indexer, client, config, std::vector<std::string>{"design.f"}, files.root.string(),
            true);
        auto imports = bootstrap->options.get<server::TrustedUvmImport>();
        REQUIRE(imports);
        auto library = imports->library;
        auto* sources = library->compilation->getSourceManager();
        REQUIRE(sources == &bootstrap->sm);
        std::weak_ptr<const void> sourceOwner = bootstrap->driver.getSourceOwner();
        const auto before = sources->getMemoryUsage();
        bootstrap->sm.assignText("baseline-unrelated.sv", std::string(unrelatedBytes, 'x'));
        bootstrap.reset();
        CHECK_FALSE(sourceOwner.expired());
        CHECK(sources->getMemoryUsage() >= before + unrelatedBytes);
        fmt::print(stderr, "scope-source-lifetime baselineBefore={} baselineAfter={}\n", before,
                   sources->getMemoryUsage());
        library.reset();
        CHECK(sourceOwner.expired());
    }
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    INFO(rfl::json::write(cache->status()));
    REQUIRE(cache->status().publications > 0);
    std::weak_ptr<const void> originalSource = driver->driver.getSourceOwner();
    const std::string_view names[] = {"stable"};
    std::weak_ptr<ast::Compilation> originalModel =
        driver->comp->createActiveDesignContext(names).retainCompilation();
    std::vector<std::weak_ptr<const void>> cancelledSources;
    driver->preserveTrustedUvmForRetirement();
    for (int n = 1; n <= 64; ++n) {
        CAPTURE(n);
        files.write(files.root / "consumer.sv", source(n));
        lsp::RequestContext construction("retirement construction", std::nullopt);
        auto candidate = server::ServerDriver::createFromFileLists(
            indexer, client, config, {"design.f"}, files.root.string(), driver.get(), true, true,
            &construction);
        REQUIRE(candidate);
        std::weak_ptr<ast::Compilation> model =
            candidate->comp->createActiveDesignContext(names).retainCompilation();
        cancelledSources.emplace_back(candidate->driver.getSourceOwner());
        const auto publications = cache->status().publications;
        lsp::RequestContext request("cancel candidate diagnostics", std::nullopt);
        bool reached = false;
        request.setCheckpointObserverForTesting([&](std::string_view where) {
            if (where == "after diagnostic scope") {
                reached = true;
                request.cancel();
            }
        });
        CHECK_THROWS_AS(candidate->comp->prepareDiagnostics(request), lsp::RequestCancelled);
        REQUIRE(reached);
        REQUIRE(cache->status().publications > publications);
        candidate.reset();
        CHECK(model.expired());
        // The cached body keeps its own namespace, never the cancelled editor's.
        CHECK(cancelledSources.back().expired());
        const auto usage = cache->status();
        CHECK(usage.baseBytes + usage.ownerBytes + usage.pinnedBytes + usage.admissionBytes <=
              usage.budgetBytes);
    }
    CHECK(cache->status().evictions > 0);
    CHECK(cancelledSources.front().expired());
    auto original = driver->comp->getActiveInstanceSymbol("stable");
    REQUIRE(original);
    CHECK(*original->body.find("N")->as<ast::ParameterSymbol>().getValue().integer().as<int>() ==
          0);
    CHECK_FALSE(originalModel.expired());
    CHECK_FALSE(originalSource.expired());
    // The provider must have a separate namespace before any editing begins.
    auto* providerSources =
        driver->options.get<server::TrustedUvmImport>()->library->compilation->getSourceManager();
    REQUIRE(providerSources != &driver->sm);
    const auto sourceBytesBefore = providerSources->getMemoryUsage();
    driver->sm.assignText("unrelated-generation.sv", std::string(unrelatedBytes, 'x'));
    CHECK(providerSources->getMemoryUsage() == sourceBytesBefore);
    files.write(files.root / "consumer.sv", source(100));
    auto replacement = server::ServerDriver::createFromFileLists(indexer, client, config,
                                                                 {"design.f"}, files.root.string(),
                                                                 driver.get(), true, true);
    REQUIRE(replacement);
    replacement->comp->prepareDiagnostics({});
    auto retained = replacement->comp->createActiveDesignContext(names).retainCompilation();
    std::weak_ptr<const void> replacementSource = replacement->driver.getSourceOwner();
    driver.reset();
    CHECK(originalModel.expired());
    CHECK(originalSource.expired());
    CHECK(providerSources->getMemoryUsage() == sourceBytesBefore);
    fmt::print(stderr, "scope-source-lifetime originBefore={} originAfter={} cacheBudget={}\n",
               sourceBytesBefore, providerSources->getMemoryUsage(), cache->status().budgetBytes);
    replacement.reset();
    CHECK_FALSE(replacementSource.expired());
    CHECK(retained->getSemanticDiagnostics().empty());
    retained.reset();
    cache.reset();
    CHECK(originalSource.expired());
    CHECK(replacementSource.expired());
    for (const auto& lease : cancelledSources)
        CHECK(lease.expired());
}

TEST_CASE("Stable RTL body reuse does not retain the retired editing source namespace",
          "[scope-semantic][scope-stable-source-lifetime]") {
    // Multiple tops now use compact proofs too. A real CLI override keeps
    // the full-context route covered independently of the top count.
    const bool fullContext = GENERATE(false, true);
    const bool edited = GENERATE(false, true);
    CAPTURE(fullContext);
    CAPTURE(edited);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --top top") + (fullContext ? " --top other -GFORCE_FULL=0" : "")}};
    files.write(files.root / "fixed.sv",
                "module stable #(parameter int N=1)(input int a, output int y); "
                "assign y=a+N; endmodule\n");
    files.write(files.root / "consumer.sv",
                "module top #(parameter FORCE_FULL=0)(input int a, output int y); stable u(.*); endmodule\n"
                "module other #(parameter FORCE_FULL=0); endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    REQUIRE(cache->status().publications > 0);
    CHECK(cache->status().compactPublications == 0);
    CHECK(cache->status().ownerBuilds == 0);
    if (edited) {
        const auto publications = cache->status().publications;
        const auto hits = cache->status().hits;
        const auto uri = URI::fromFile(files.root / "consumer.sv");
        const std::string first = "module top #(parameter FORCE_FULL=0)(input int a, output int y); stable u(.*); endmodule\n"
                                  "module other #(parameter FORCE_FULL=0); endmodule\n";
        driver->openDocument(uri, first, 1, true);
        driver->onDocDidChange(
            {.textDocument = {.version = 2, .uri = uri},
             .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                 .text = "module top #(parameter FORCE_FULL=0)(input int a, output int y); stable #(.N(2)) u(.*); "
                         "endmodule\nmodule other #(parameter FORCE_FULL=0); endmodule\n"}}});
        driver->comp->prepareDiagnostics({});
        CHECK(cache->status().publications == publications);
        CHECK(cache->status().hits > hits);
    }
    std::weak_ptr<const void> source = driver->driver.getSourceOwner();
    const std::string_view names[] = {"stable"};
    std::weak_ptr<ast::Compilation> model =
        driver->comp->createActiveDesignContext(names).retainCompilation();
    driver->sm.assignText("unrelated-edit.sv", std::string(4 * 1024 * 1024, 'x'));
    driver->preserveTrustedUvmForRetirement();
    auto replacement = server::ServerDriver::createFromFileLists(indexer, client, config,
                                                                 {"design.f"}, files.root.string(),
                                                                 driver.get(), true);
    REQUIRE(replacement);
    REQUIRE(cache->status().hits > 0);
    driver.reset();
    CHECK(model.expired());
    CHECK(source.expired());
    auto instance = replacement->comp->getActiveInstanceSymbol("stable");
    REQUIRE(instance);
    CHECK(*instance->body.find("N")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 1);
    const auto storage = replacement->sourceStorageUsage();
    CHECK(storage.retained.managers >= 2); // Fixed library and independent RTL body.
    CHECK(storage.total.source.dataBytes < 4 * 1024 * 1024);
    CHECK(storage.retained.source.queryBytes == 0);
    replacement.reset();
    cache.reset();
    CHECK(source.expired());
}

TEST_CASE("Trusted UVM stays opt-in and reports unavailable semantic preparation",
          "[uvm-library][uvm-semantic]") {
    CHECK_FALSE(Config{}.experimentalUvmSemanticCache.value());
    LibraryWorkspace files;
    auto config = files.config(false);
    config.experimentalUvmSemanticCache = true;
    config.uvm.value()->semanticMaxMiB = 0;
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    CHECK_FALSE(driver->options.get<server::TrustedUvmImport>());
    CHECK(rfl::json::write(driver->trustedUvmStatus()).find("semanticMaxMiB") != std::string::npos);
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri,
                         "`include \"uvm_macros.svh\"\nmodule consumer; "
                         "uvm_pkg::object obj; localparam int Y=`PASS(1); endmodule\n",
                         1, true);
    auto compilation = driver->getDocument(uri)->getAnalysis()->getCompilation();
    CHECK(compilation->getPackage("uvm_pkg"));
    CHECK(compilation->getSemanticDiagnostics().empty());
}

TEST_CASE("Oversized UVM syntax bypasses isolated binding and keeps native errors",
          "[uvm-library][uvm-semantic]") {
    LibraryWorkspace files;
    files.write(files.entry, "package uvm_pkg; class object; endclass missing_uvm_type broken; "
                             "endpackage\n/*" + std::string(2 * 1024 * 1024, 'x') + "*/\n");
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    const std::string initial = "module consumer; uvm_pkg::object obj; endmodule\n";
    const std::string edited =
        "module consumer; uvm_pkg::object obj; missing_editor_type value; endmodule\n";
    const auto run = [&](bool enabled, std::optional<uint32_t> limit, std::string_view reason) {
        auto config = files.config(false);
        config.experimentalUvmSemanticCache = enabled;
        if (limit)
            config.uvm.value()->semanticMaxMiB = *limit;
        Indexer indexer;
        ClientHarness client;
        auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                             files.root.string(), nullptr, true);
        REQUIRE(driver);
        CHECK_FALSE(driver->options.get<server::TrustedUvmImport>());
        if (enabled)
            CHECK(rfl::json::write(driver->trustedUvmStatus()).find(reason) != std::string::npos);
        driver->openDocument(uri, initial, 1, true);
        driver->onDocDidChange(
            {.textDocument = {.version = 2, .uri = uri},
             .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = edited}}});
        driver->runPendingDiagnostics();
        CHECK(client.diagnosticVersions.at(uri) == 2);
        auto doc = driver->getDocument(uri);
        REQUIRE(doc);
        CHECK(doc->textMatches(edited));
        auto analysis = doc->getAnalysis()->getCompilation();
        const auto& diagnostics = analysis->getSemanticDiagnostics();
        auto messages = diagnosticMessages(driver->sm, diagnostics);
        CHECK(std::ranges::any_of(messages, [](const auto& message) {
            return message.find("missing_uvm_type") != std::string::npos;
        }));
        CHECK(std::ranges::any_of(messages, [](const auto& message) {
            return message.find("missing_editor_type") != std::string::npos;
        }));
        return messages;
    };
    const auto native = run(false, {}, {});
    CHECK(run(true, 1, "UVM syntax exceeds semanticMaxMiB") == native);
    CHECK(run(true, {}, "isolated UVM semantic preparation has errors") == native);
}

TEST_CASE("Explicit UVM paths preserve native root and wrapper order", "[uvm-library]") {
    const std::string mode = GENERATE("missing", "root", "wrapper", "nonprefix");
    const bool cache = GENERATE(false, true);
    CAPTURE(mode, cache);
    LibraryWorkspace files;
    auto config = files.config(cache);
    std::string inputs;
    fs::path expectedRoot = files.entry;
    if (mode == "root")
        inputs = "\"third party/uvm ?sources/vendor_entry.sv\"\n";
    else if (mode == "wrapper") {
        files.write(files.root / "wrapper.sv",
                    "`include \"third party/uvm ?sources/vendor_entry.sv\"\n");
        inputs = "wrapper.sv\n";
        expectedRoot = files.root / "wrapper.sv";
    }
    else if (mode == "nonprefix") {
        files.write(files.root / "prelude.sv", "module prelude; endmodule\n");
        inputs = "prelude.sv\n\"third party/uvm ?sources/vendor_entry.sv\"\n";
        expectedRoot = files.root / "prelude.sv";
    }
    files.write(files.root / "design.f", inputs + "consumer.sv\n");
    config.compilationFilelist = "design.f";
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto paths = driver->driver.sourceLoader.getFilePaths();
    REQUIRE(!paths.empty());
    CHECK(paths.front() == expectedRoot);
    CHECK(paths.back() == files.root / "consumer.sv");
    CHECK(paths.size() == (mode == "nonprefix" ? 3 : 2));
    CHECK(parameterValue(driver->driver.syntaxTrees.front()) == 1);
    auto pp = driver->options.getOrDefault<parsing::PreprocessorOptions>();
    CHECK(pp.uvmPrefixRoot == files.entry.string());
    CHECK(pp.captureUvmPrefix == cache);
    auto prefix = prepared(*driver);
    if (cache && (mode == "root" || mode == "missing")) {
        REQUIRE(prefix);
        CHECK(parameterValue(prefix) == 1);
        for (int repeat = 0; repeat < 3; ++repeat)
            CHECK(LibraryAccess::getIndexedSyntaxTree(driver->completions, files.entry.string()) ==
                  prefix);
    }
    else
        CHECK_FALSE(prefix);
}

TEST_CASE("Configured standalone UVM prepares once and sees unsaved library changes",
          "[uvm-library]") {
    const bool cache = GENERATE(false, true);
    LibraryWorkspace files;
    auto config = files.config(cache);
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    CHECK(driver->driver.sourceLoader.getFilePaths() == std::vector<fs::path>{files.entry});
    auto prefix = prepared(*driver);
    CHECK(bool(prefix) == cache);
    if (prefix) {
        CHECK(parameterValue(prefix) == 1);
        CHECK(LibraryAccess::getIndexedSyntaxTree(driver->completions, files.entry.string()) ==
              prefix);
    }
    auto consumer = URI::fromFile(files.root / "consumer.sv");
    std::ifstream input(files.root / "consumer.sv");
    std::string text(std::istreambuf_iterator<char>(input), {});
    driver->openDocument(consumer, text, 1);
    auto analysis = driver->getDocument(consumer)->getAnalysis();
    auto* symbol = analysis->getCompilation()->getRoot().lookupName("consumer.obj");
    REQUIRE(symbol);
    CHECK(symbol->as<ast::VariableSymbol>().getType().isClass());
    if (cache)
        CHECK(prepared(*driver) == prefix);
    auto entryUri = URI::fromFile(files.entry);
    auto changed = files.source;
    changed.replace(changed.find("`VALUE"), 6, "2");
    driver->openDocument(entryUri, changed, 2);
    auto updated = LibraryAccess::getIndexedSyntaxTree(driver->completions, files.entry.string());
    REQUIRE(updated);
    CHECK(updated != prefix);
    CHECK(parameterValue(updated) == 2);
}

TEST_CASE("UVM distribution roots locate src and reject ambiguous or conflicting libraries",
          "[uvm-library]") {
    const std::string mode = GENERATE("distribution", "missing", "empty", "ambiguous", "conflict",
                                      "wrong-package");
    CAPTURE(mode);
    LibraryWorkspace files;
    auto config = files.config();
    if (mode == "distribution") {
        files.write(files.library / "src/uvm_pkg.sv", files.source);
        config.uvm.value()->entryFile = std::nullopt;
    }
    else if (mode == "missing")
        config.uvm.value()->entryFile = "missing.sv";
    else if (mode == "empty")
        config.uvm.value()->sourceDirectory = "";
    else if (mode == "ambiguous") {
        files.write(files.library / "uvm_pkg.sv", files.source);
        files.write(files.library / "src/uvm_pkg.sv", files.source);
        config.uvm.value()->entryFile = std::nullopt;
    }
    else if (mode == "conflict") {
        files.write(files.root / "other.sv", "package uvm_pkg; endpackage\n");
        files.write(files.root / "design.f", "other.sv\nconsumer.sv\n");
        config.compilationFilelist = "design.f";
    }
    else
        files.write(files.entry, "module not_uvm; endmodule\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    CHECK(bool(driver) == (mode == "distribution"));
    if (driver) {
        auto prefix = prepared(*driver);
        REQUIRE(prefix);
        CHECK(parameterValue(prefix) == 1);
    }
}

TEST_CASE("Failed UVM reconfiguration preserves the original unsaved context", "[uvm-library]") {
    LibraryWorkspace files;
    auto config = files.config();
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto uri = URI::fromFile(files.root / "consumer.sv");
    const std::string text = "module consumer; uvm_pkg::object obj; endmodule // unsaved\n";
    driver->openDocument(uri, text, 3);
    auto oldPrefix = prepared(*driver);
    config.uvm.value()->entryFile = "missing.sv";
    auto rejected = server::ServerDriver::createForExplore(indexer, client, config,
                                                           files.root.string(), driver.get(), true);
    CHECK_FALSE(rejected);
    CHECK(driver->getDocument(uri)->getText().starts_with(text));
    CHECK(prepared(*driver) == oldPrefix);
    CHECK(parameterValue(oldPrefix) == 1);
}

TEST_CASE("Explicit UVM preparation separates macro configurations and selected entries",
          "[uvm-library]") {
    LibraryWorkspace files;
    auto config = files.config();
    Indexer indexer;
    ClientHarness client;
    auto first = server::ServerDriver::createForExplore(indexer, client, config,
                                                        files.root.string(), nullptr, true);
    REQUIRE(first);
    auto original = prepared(*first);
    REQUIRE(original);
    config.flagsByFile.value()[0].flags = "--single-unit --threads 1 -DVALUE=9";
    auto second = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), first.get(), true);
    REQUIRE(second);
    auto differentMacros = prepared(*second);
    REQUIRE(differentMacros);
    CHECK(differentMacros != original);
    CHECK(parameterValue(differentMacros) == 9);
    files.write(files.library / "alternate.sv",
                "package uvm_pkg; localparam int X=3; endpackage\n");
    config.uvm.value()->entryFile = "alternate.sv";
    auto third = server::ServerDriver::createForExplore(indexer, client, config,
                                                        files.root.string(), second.get(), true);
    REQUIRE(third);
    auto differentEntry = prepared(*third);
    REQUIRE(differentEntry);
    CHECK(differentEntry != differentMacros);
    CHECK(parameterValue(differentEntry) == 3);
    CHECK(parameterValue(original) == 1);
}

TEST_CASE("UVM input watches repair missing entries and distribution directories",
          "[uvm-library]") {
    const bool missingDirectory = GENERATE(false, true);
    CAPTURE(missingDirectory);
    LibraryWorkspace files;
    auto config = files.config();
    config.flags = "--single-unit --threads 1 -DVALUE=1";
    fs::path target = files.library / "missing.sv";
    if (missingDirectory) {
        config.uvm.value()->sourceDirectory = "not-yet";
        config.uvm.value()->entryFile = std::nullopt;
        target = files.root / "not-yet/uvm_pkg.sv";
    }
    else
        config.uvm.value()->entryFile = "missing.sv";
    files.write(files.root / ".slang/server.json", rfl::json::write(config));
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {
            {lsp::WorkspaceFolder{.uri = URI::fromFile(files.root), .name = "test"}}}});
    server.expectError(missingDirectory
                           ? "UVM configuration: sourceDirectory is not a directory: " +
                                 target.parent_path().string()
                           : "UVM configuration: entry file is unavailable: " + target.string());
    REQUIRE(server.m_driver->configuredInputLoadFailed());
    auto paths = server.m_driver->getContextWatchPaths();
    CHECK(std::ranges::find(paths, target) != paths.end());
    files.write(target, files.source);
    files.write(target.parent_path() / "uvm_macros.svh", "`define PASS(a) a\n");
    server.onWorkspaceDidChangeWatchedFiles(
        {.changes = {{.uri = URI::fromFile(target), .type = lsp::FileChangeType::Created}}});
    CHECK_FALSE(server.m_driver->configuredInputLoadFailed());
    auto prefix = prepared(*server.m_driver);
    REQUIRE(prefix);
    CHECK(parameterValue(prefix) == 1);
    auto consumer = server.openFile("consumer.sv");
    REQUIRE(consumer.doc->getAnalysis()->getCompilation()->getPackage("uvm_pkg"));
}

TEST_CASE("UVM entry disk reload preserves unsaved user and library overlays", "[uvm-library]") {
    const bool libraryOpen = GENERATE(false, true);
    CAPTURE(libraryOpen);
    LibraryWorkspace files;
    auto config = files.config();
    config.flags = "--single-unit --threads 1 -DVALUE=1";
    files.write(files.root / ".slang/server.json", rfl::json::write(config));
    ServerHarness server(lsp::InitializeParams{
        .workspaceFolders = {
            {lsp::WorkspaceFolder{.uri = URI::fromFile(files.root), .name = "test"}}}});
    auto consumer = server.openFile("consumer.sv");
    consumer.append("// keep unsaved user text\n");
    consumer.publishChanges();
    auto entryUri = URI::fromFile(files.entry);
    if (libraryOpen) {
        auto library = server.openFile(files.entry.string());
        auto text = files.source;
        text.replace(text.find("`VALUE"), 6, "5");
        library.replaceAll(text);
        library.publishChanges();
    }
    auto disk = files.source;
    disk.replace(disk.find("`VALUE"), 6, "7");
    files.write(files.entry, disk);
    server.onWorkspaceDidChangeWatchedFiles(
        {.changes = {
             {.uri = URI::fromFile(files.entry.parent_path() / "." / files.entry.filename()),
              .type = lsp::FileChangeType::Changed}}});
    auto current = server.m_driver->getDocument(consumer.m_uri);
    CHECK(current->getText().find("// keep unsaved user text") != std::string::npos);
    auto* package = current->getAnalysis()->getCompilation()->getPackage("uvm_pkg");
    REQUIRE(package);
    auto* value = package->find("X");
    REQUIRE(value);
    CHECK(value->as<ast::ParameterSymbol>().getValue().integer().as<int>() ==
          (libraryOpen ? 5 : 7));
    if (libraryOpen) {
        auto entry = server.m_driver->getDocument(entryUri);
        CHECK(entry->getText().find("X=5") != std::string::npos);
    }
}

TEST_CASE("Bundled UVM is explicit and independently supports native and cached analysis",
          "[uvm-library][bundled-uvm]") {
    const bool cache = GENERATE(false, true);
    LibraryWorkspace files;
    files.write(files.root / "consumer.sv",
                "`include \"uvm_macros.svh\"\nimport uvm_pkg::*;\n"
                "class item extends uvm_sequence_item; `uvm_object_utils(item)\n"
                "function new(string name=\"item\"); super.new(name); endfunction endclass\n"
                "module consumer; item obj; initial begin obj=new(); obj.print(); end endmodule\n");
    files.write(files.root / "design.f", "consumer.sv\n");
    auto config = files.config(cache);
    config.uvm = Config::UvmConfig{.useBundled = true};
    config.compilationFilelist = "design.f";
    config.experimentalFrozenSources = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"uvm_pkg"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    CHECK_FALSE(driver->frozenInputWitnessFailure());
    REQUIRE(driver->driver.syntaxTrees.size() == 1);
    REQUIRE(driver->driver.precompiledUvm);
    CHECK_FALSE(driver->driver.precompiledUvm->getPreprocessorMetadata()
                    .macroAccessTrackingComplete);
    CHECK(driver->driver.precompiledUvm->getPreprocessorMetadata().macroAccessNames.empty());
    const auto root = driver->driver.precompiledUvmRoot;
    auto artifact = server::uvm_artifact::read(root.parent_path() / "preparsed/default.cst");
    parsing::PreprocessorOptions traceOptions;
    traceOptions.trackMacroAccesses = true;
    traceOptions.precompiledSourceRoot = root;
    SourceManager restoredSources;
    std::istringstream proofInput(std::move(artifact.syntax), std::ios::binary);
    auto withFacts = syntax::SyntaxTree::readParseArchive(proofInput, restoredSources, root,
                                                         Bag{traceOptions});
    CHECK(withFacts->getPreprocessorMetadata().macroAccessTrackingComplete);
    CHECK(withFacts->getPreprocessorMetadata().macroAccessEndedAtEof);
    CHECK(withFacts->getPreprocessorMetadata().macroAccessNames.contains("uvm_info"));
    // Indexing the installed library consumes its restored macro metadata.
    indexer.startIndexing(
        std::vector<std::string>{(driver->driver.precompiledUvmRoot / "**/*.svh").string()}, {});
    CHECK_FALSE(indexer.getFilesForMacro("uvm_object_utils").empty());
    ast::Compilation compilation(driver->options);
    compilation.addSyntaxTree(driver->driver.syntaxTrees.front());
    REQUIRE(compilation.getPackage("uvm_pkg"));
    CHECK(compilation.getRoot().lookupName("consumer.obj"));
    for (const auto& diagnostic : compilation.getAllDiagnostics())
        CHECK_FALSE(diagnostic.isError());
    auto paths = driver->driver.sourceLoader.getFilePaths();
    REQUIRE(paths.size() == 2);
    CHECK(paths.front().filename() == "uvm_pkg.sv");
    CHECK(paths.back() == files.root / "consumer.sv");
    CHECK(bool(prepared(*driver)) == cache);
}

TEST_CASE("Bundled UVM rejects conflicting input choices and project libraries",
          "[uvm-library][bundled-uvm]") {
    const auto mode = GENERATE("path", "entry", "project");
    CAPTURE(mode);
    LibraryWorkspace files;
    Config config;
    config.uvm = Config::UvmConfig{.useBundled = true};
    if (std::string_view(mode) == "path")
        config.uvm.value()->sourceDirectory = files.library.string();
    else if (std::string_view(mode) == "entry")
        config.uvm.value()->entryFile = "uvm_pkg.sv";
    else {
        files.write(files.root / "project.sv", "package uvm_pkg; endpackage\n");
        files.write(files.root / "design.f", "project.sv\n");
        config.compilationFilelist = "design.f";
    }
    Indexer indexer;
    ClientHarness client;
    CHECK_FALSE(server::ServerDriver::createForExplore(indexer, client, config, files.root.string(),
                                                       nullptr, true));
}

TEST_CASE("Bundled UVM does not activate with ordinary default project inputs",
          "[uvm-library][bundled-uvm]") {
    const bool explicitFalse = GENERATE(false, true);
    LibraryWorkspace files;
    files.write(files.root / "project.sv", "package uvm_pkg; localparam int USER=42; endpackage\n");
    files.write(files.root / "design.f", "project.sv\n");
    Config config;
    config.compilationFilelist = "design.f";
    if (explicitFalse)
        config.uvm = Config::UvmConfig{.sourceDirectory = files.root.string(),
                                       .entryFile = "project.sv",
                                       .useBundled = false};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    CHECK(driver->driver.sourceLoader.getFilePaths() ==
          std::vector<fs::path>{files.root / "project.sv"});
    ast::Compilation compilation;
    compilation.addSyntaxTree(driver->driver.syntaxTrees.front());
    auto* package = compilation.getPackage("uvm_pkg");
    REQUIRE(package);
    REQUIRE(package->find("USER"));
    CHECK_FALSE(package->find("uvm_object"));
    CHECK_FALSE(Config{}.experimentalUvmPrefixCache.value());
    CHECK_FALSE(Config{}.experimentalFrozenSources.value());
    CHECK_FALSE(Config::UvmConfig{}.useBundled.value());
}

TEST_CASE("UVM directory aliases remain part of exact entry resolution",
          "[uvm-library][bundled-uvm]") {
    LibraryWorkspace files;
    auto config = files.config(false);
    config.experimentalFrozenSources = true;
    files.write(files.library / "uvm_pkg.sv", files.source);
    auto other = files.root / "other-version";
    files.write(other / "uvm_pkg.sv", files.source);
    const auto alias = files.root / "selected";
    std::error_code error;
    fs::create_directory_symlink(files.library, alias, error);
    if (error)
        SKIP("Directory symlinks are unavailable on this host: " << error.message());
    config.uvm.value()->sourceDirectory = alias.string();
    config.uvm.value()->entryFile = std::nullopt;
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    CHECK_FALSE(driver->frozenInputWitnessFailure());
    fs::remove(alias);
    fs::create_directory_symlink(other, alias);
    auto reason = driver->frozenInputWitnessFailure();
    REQUIRE(reason);
    CHECK(reason->find("UVM entry resolution changed") != std::string::npos);
}

TEST_CASE("Project UVM parse caches survive restart and require explicit content rebuild",
          "[uvm-library][uvm-semantic][uvm-project-cache]") {
    LibraryWorkspace files;
    auto config = files.config(false);
    config.experimentalUvmSemanticCache = true;
    Indexer indexer;
    ClientHarness client;
    auto open = [&] {
        auto result = server::ServerDriver::createForExplore(indexer, client, config,
                                                             files.root.string(), nullptr, true);
        REQUIRE(result);
        REQUIRE(result->driver.precompiledUvm);
        return result;
    };
    auto first = open();
    CHECK(parameterValue(first->driver.precompiledUvm) == 1);
    CHECK(rfl::json::write(first->trustedUvmStatus()).find("\"projectCacheHit\":false") !=
          std::string::npos);
    first.reset();
    fs::path cachePath;
    for (auto& item : fs::directory_iterator(files.root / ".slang/cache/uvm"))
        if (item.path().extension() == ".cst")
            cachePath = item.path();
    REQUIRE_FALSE(cachePath.empty());
    auto artifact = server::uvm_artifact::read(cachePath);
    parsing::PreprocessorOptions traceOptions;
    traceOptions.trackMacroAccesses = true;
    traceOptions.precompiledSourceRoot = files.library;
    SourceManager restoredSources;
    std::istringstream proofInput(std::move(artifact.syntax), std::ios::binary);
    auto withFacts = syntax::SyntaxTree::readParseArchive(proofInput, restoredSources,
                                                         files.library, Bag{traceOptions}, true);
    CHECK(withFacts->getPreprocessorMetadata().macroAccessTrackingComplete);
    CHECK(withFacts->getPreprocessorMetadata().macroAccessEndedAtEof);
    CHECK(withFacts->getPreprocessorMetadata().macroAccessNames.contains("VALUE"));
    CHECK(parameterValue(withFacts) == 1);
    auto again = open();
    CHECK(rfl::json::write(again->trustedUvmStatus()).find("\"projectCacheHit\":true") !=
          std::string::npos);
    CHECK(parameterValue(again->driver.precompiledUvm) == 1);
    again.reset();
    files.write(cachePath, "damaged cache envelope");
    auto repaired = open();
    CHECK(parameterValue(repaired->driver.precompiledUvm) == 1);
    CHECK(rfl::json::write(repaired->trustedUvmStatus()).find("\"projectCacheHit\":false") !=
          std::string::npos);
    repaired.reset();
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 -DVALUE=2"}};
    auto changed = open();
    CHECK(parameterValue(changed->driver.precompiledUvm) == 2);
    CHECK(rfl::json::write(changed->trustedUvmStatus()).find("\"projectCacheHit\":false") !=
          std::string::npos);
    changed.reset();
    files.write(files.entry, "package uvm_pkg; localparam int X=7; class object; "
                             "int field; endclass endpackage\n");
    auto trusted = open();
    CHECK(parameterValue(trusted->driver.precompiledUvm) == 2);
    trusted->invalidateUvmParseCache();
    trusted.reset();
    auto rebuilt = open();
    CHECK(parameterValue(rebuilt->driver.precompiledUvm) == 7);
    CHECK(rfl::json::write(rebuilt->trustedUvmStatus()).find("\"projectCacheHit\":false") !=
          std::string::npos);
}

TEST_CASE("Project UVM rebuilds use unsaved entry or include text without persisting it",
          "[uvm-library][uvm-semantic][uvm-project-cache][uvm-editor-rebuild]") {
    const bool editHeader = GENERATE(false, true);
    LibraryWorkspace files;
    auto config = files.config(false);
    config.experimentalUvmSemanticCache = true;
    const std::string entry = "package uvm_pkg;\n`include \"width.svh\"\n"
                              "localparam int X=$bits(word_t); endpackage\n";
    const std::string header = "typedef logic [7:0] word_t;\n";
    const auto headerPath = files.library / "width.svh";
    files.write(files.entry, entry);
    files.write(headerPath, header);
    files.write(files.root / "consumer.sv", "module consumer; uvm_pkg::word_t value; endmodule\n");
    Indexer indexer;
    ClientHarness client;
    auto create = [&](const server::ServerDriver* previous = nullptr) {
        auto result = server::ServerDriver::createForExplore(indexer, client, config,
                                                              files.root.string(), previous, true);
        REQUIRE(result);
        REQUIRE(result->driver.precompiledUvm);
        REQUIRE(result->options.get<server::TrustedUvmImport>());
        return result;
    };
    auto driver = create();
    CHECK(parameterValue(driver->driver.precompiledUvm) == 8);
    const auto path = editHeader ? headerPath : files.entry;
    const auto uri = URI::fromFile(path);
    const auto& original = editHeader ? header : entry;
    auto changed = editHeader ? "typedef logic [15:0] word_t;\n"
                              : "package uvm_pkg; typedef logic [15:0] word_t; "
                                "localparam int X=$bits(word_t); endpackage\n";
    driver->openDocument(uri, original, 1);
    driver->onDocDidChange(
        {.textDocument = {.version = 2, .uri = uri},
         .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = changed}}});
    CHECK(driver->getDocument(uri)->textMatches(original));
    CHECK(parameterValue(driver->driver.precompiledUvm) == 8);
    CHECK_THROWS_AS(driver->requireFixedScopeQueryCoordinates(uri), lsp::RequestFailed);

    driver->invalidateUvmParseCache();
    auto rebuilt = create(driver.get());
    CHECK(parameterValue(rebuilt->driver.precompiledUvm) == 16);
    CHECK(rebuilt->getDocument(uri)->textMatches(changed));
    CHECK(rebuilt->editorVersion(uri) == 2);
    CHECK(fs::is_empty(files.root / ".slang/cache/uvm"));
    auto repeated = create(rebuilt.get());
    CHECK(parameterValue(repeated->driver.precompiledUvm) == 16);
    CHECK(fs::is_empty(files.root / ".slang/cache/uvm"));

    auto fromDisk = create();
    CHECK(parameterValue(fromDisk->driver.precompiledUvm) == 8);
    files.write(path, changed);
    repeated->invalidateUvmParseCache();
    auto afterSave = create(repeated.get());
    CHECK(parameterValue(afterSave->driver.precompiledUvm) == 16);
    auto fromCache = create();
    CHECK(parameterValue(fromCache->driver.precompiledUvm) == 16);
    CHECK(rfl::json::write(fromCache->trustedUvmStatus()).find("\"projectCacheHit\":true") !=
          std::string::npos);
}

TEST_CASE("Custom UVM wrappers with dependent package types retain native identities",
          "[uvm-library][uvm-semantic][uvm-project-cache]") {
    LibraryWorkspace files;
    files.write(files.entry, "package helper_pkg; class T; endclass endpackage\n"
                             "package uvm_pkg; function void consume(helper_pkg::T value); "
                             "endfunction endpackage\n");
    const std::string consumer = "module consumer; helper_pkg::T value; initial begin value=new(); "
                                 "uvm_pkg::consume(value); end endmodule\n";
    files.write(files.root / "consumer.sv", consumer);
    files.write(files.root / "design.f",
                "\"third party/uvm ?sources/vendor_entry.sv\"\nconsumer.sv\n");
    auto config = files.config(false);
    config.experimentalUvmSemanticCache = true;
    config.compilationFilelist = "design.f";
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->driver.precompiledUvm);
    CHECK_FALSE(driver->options.get<server::TrustedUvmImport>());
    CHECK(rfl::json::write(driver->trustedUvmStatus()).find("additional declarations") !=
          std::string::npos);
    auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, consumer, 1, true);
    auto compilation = driver->getDocument(uri)->getAnalysis()->getCompilation();
    for (const auto& diagnostic : compilation->getAllDiagnostics())
        CHECK_FALSE(diagnostic.isError());
}

TEST_CASE("Custom UVM fallback preserves macro overrides and repeatable headers",
          "[uvm-library][uvm-project-cache]") {
    LibraryWorkspace files;
    files.write(files.entry, "`include \"repeat.svh\"\npackage uvm_pkg; "
                             "localparam int X=`REPEAT; endpackage\n");
    files.write(files.library / "repeat.svh", "`define REPEAT 3\n");
    const std::string initial = "module consumer; localparam int Y=`REPEAT; endmodule\n";
    const std::string edited = "`undef REPEAT\n`define REPEAT 9\n"
                               "module consumer; localparam int Y=`REPEAT; endmodule\n";
    const std::string repeated = "`undef REPEAT\n`include \"repeat.svh\"\n"
                                 "module consumer; localparam int Y=`REPEAT; endmodule\n";
    files.write(files.root / "consumer.sv", initial);
    files.write(files.root / "design.f",
                "\"third party/uvm ?sources/vendor_entry.sv\"\nconsumer.sv\n");
    auto config = files.config(false);
    config.compilationFilelist = "design.f";
    const bool archive = GENERATE(false, true);
    const bool prefixCache = GENERATE(false, true);
    config.experimentalUvmSemanticCache = archive;
    config.experimentalUvmPrefixCache = prefixCache;
    config.uvm.value()->semanticMaxMiB = 0;
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    CHECK(bool(driver->driver.precompiledUvm) == archive);
    CHECK_FALSE(driver->options.get<server::TrustedUvmImport>());
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, initial, 1, true);
    const auto checkValue = [&](int expected) {
        auto compilation = driver->getDocument(uri)->getAnalysis()->getCompilation();
        auto* package = compilation->getPackage("uvm_pkg");
        REQUIRE(package);
        REQUIRE(package->find("X"));
        CHECK(package->find("X")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 3);
        const auto& tops = compilation->getRoot().topInstances;
        REQUIRE(tops.size() == 1);
        auto* value = tops.front()->body.find("Y");
        REQUIRE(value);
        CHECK(value->as<ast::ParameterSymbol>().getValue().integer().as<int>() == expected);
        CHECK(compilation->getAllDiagnostics().empty());
    };
    checkValue(3);
    const auto edit = [&](int version, const std::string& text) {
        driver->onDocDidChange(
            {.textDocument = {.version = version, .uri = uri},
             .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text}}});
        driver->runPendingDiagnostics();
        CHECK(driver->getDocument(uri)->textMatches(text));
        CHECK(client.diagnosticVersions.at(uri) == version);
    };
    edit(2, edited);
    checkValue(9);
    edit(3, repeated);
    checkValue(3);
}

TEST_CASE("Initial configured promotion reuses only matching fixed library inputs",
          "[scope-semantic][uvm-semantic][initial-library]") {
    LibraryWorkspace files;
    const int libraryMode = GENERATE(0, 1, 2);
    const bool withUvm = libraryMode != 0;
    const int change = GENERATE(0, 1, 2, 3, 4);
    const bool parallel = GENERATE(false, true);
    INFO("UVM " << withUvm << ", change " << change);
    Config config = withUvm ? files.config(false) : Config{};
    config.experimentalUvmSemanticCache = withUvm;
    config.experimentalParallelDiagnostics = parallel;
    config.parallelDiagnosticThreads = 2;
    config.experimentalScopeSemanticCache = libraryMode != 2;
    config.experimentalCooperativeAnalysis = change != 4;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable_pkg"}, .maxMiB = 64};
    config.compilationFilelist = "design.f";
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1"}};
    files.write(files.root / "stable.sv",
                "package stable_pkg;\n`ifdef SELECT_ALT\nlocalparam int X=2;\n"
                "`else\nlocalparam int X=`VALUE;\n`endif\nendpackage\n");
    files.write(files.root / "consumer.sv",
                "package user_pkg; localparam int Y=stable_pkg::X; endpackage\n");
    auto filelist = std::string("-DVALUE=1\n") +
                    (withUvm ? "\"third party/uvm ?sources/vendor_entry.sv\"\n" : "") +
                    "stable.sv\nconsumer.sv\n";
    files.write(files.root / "design.f", filelist);
    Indexer indexer;
    ClientHarness client;
    auto initial = server::ServerDriver::createForExplore(indexer, client, config,
                                                          files.root.string(), nullptr, true);
    REQUIRE(initial);
    REQUIRE_FALSE(initial->comp);
    auto setting = initial->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    // Consumer bytes are always reparsed, even when the fixed provider is reused.
    files.write(files.root / "consumer.sv",
                "package user_pkg; localparam int Y=stable_pkg::X+3; endpackage\n");
    if (change == 1)
        files.write(files.root / "design.f", "-DSELECT_ALT\n" + filelist);
    if (change == 2) {
        fs::create_directory(files.root / "other-includes");
        files.write(files.root / "design.f", "+incdir+other-includes\n" + filelist);
    }
    if (change == 3)
        files.write(files.root / "design.f", "--max-constexpr-steps 2048\n" + filelist);
    auto promoted = server::ServerDriver::createFromFileLists(indexer, client, config,
                                                              {(files.root / "design.f").string()},
                                                              files.root.string(), initial.get(),
                                                              true);
    REQUIRE(promoted);
    REQUIRE(promoted->comp);
    const auto* scheduling = promoted->options.get<server::ParallelDiagnosticOptions>();
    REQUIRE(scheduling);
    CHECK(scheduling->enabled == parallel);
    CHECK(scheduling->workers == 2);
    setting = promoted->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    CHECK((setting->library == library) == (change == 0));
    // The real server destroys the exploration driver immediately after the
    // factory returns. Reused syntax and semantic owners must survive that.
    initial.reset();
    CHECK(promoted->diagClient->publishesOnDestruction());
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    auto compilation = promoted->getDocument(uri)->getAnalysis()->getCompilation();
    auto user = compilation->getPackage("user_pkg");
    REQUIRE(user);
    CHECK(*user->find("Y")->as<ast::ParameterSymbol>().getValue().integer().as<int>() ==
          (change == 1 ? 5 : 4));
    for (const auto& diagnostic : compilation->getAllDiagnostics())
        CHECK_FALSE(diagnostic.isError());
    // A subsequent explicit rebuild must observe changed provider content.
    auto promotedLibrary = setting->library;
    files.write(files.root / "stable.sv", "package stable_pkg; localparam int X=43; endpackage\n");
    auto rebuilt = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                             files.root.string(), promoted.get(),
                                                             true);
    REQUIRE(rebuilt);
    setting = rebuilt->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    CHECK(setting->library != promotedLibrary);
    compilation = rebuilt->getDocument(uri)->getAnalysis()->getCompilation();
    user = compilation->getPackage("user_pkg");
    REQUIRE(user);
    CHECK(*user->find("Y")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 46);
}

TEST_CASE("Configured library filelists keep identical options across rebuild and retirement",
          "[scope-semantic][uvm-semantic][retained-filelist]") {
    LibraryWorkspace files;
    const int mode = GENERATE(0, 1, 2);
    CAPTURE(mode);
    auto config = mode ? files.config(false) : Config{};
    config.experimentalCooperativeAnalysis = true;
    config.experimentalUvmSemanticCache = mode != 0;
    config.experimentalScopeSemanticCache = mode != 2;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable_pkg"}, .maxMiB = 64};
    config.compilationFilelist = "design.f";
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1"}};
    fs::create_directories(files.root / "includes");
    const auto filelist = std::string("-DVALUE=1\n+incdir+includes\n") +
                          (mode ? "\"third party/uvm ?sources/vendor_entry.sv\"\n" : "") +
                          "stable.sv\nconsumer.sv\n";
    files.write(files.root / "design.f", filelist);
    files.write(files.root / "stable.sv",
                "package stable_pkg; localparam int X=`VALUE; endpackage\n");
    const std::string text = "package user_pkg; localparam int Y=stable_pkg::X+3; endpackage\n";
    files.write(files.root / "consumer.sv", text);
    Indexer indexer;
    ClientHarness client;
    auto initial = server::ServerDriver::createForExplore(indexer, client, config,
                                                          files.root.string(), nullptr, true);
    REQUIRE(initial);
    auto current = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                             files.root.string(), initial.get(),
                                                             true);
    REQUIRE(current);
    initial.reset();
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    const std::string incomplete =
        "package user_pkg; localparam int Y=stable_pkg::X+; endpackage\n";
    current->openDocument(uri, incomplete, 7, true);
    auto retire = [&] {
        auto setting = current->options.get<server::TrustedUvmImport>();
        REQUIRE(setting);
        auto library = setting->library;
        current->preserveTrustedUvmForRetirement();
        auto replacement = server::ServerDriver::createFromFileLists(
            indexer, client, config, {(files.root / "design.f").string()}, files.root.string(),
            current.get(), true);
        REQUIRE(replacement);
        REQUIRE(replacement->options.get<server::TrustedUvmImport>());
        CHECK(replacement->options.get<server::TrustedUvmImport>()->library == library);
        CHECK(replacement->getDocument(uri)->textMatches(incomplete));
        CHECK(replacement->getDocument(uri)->getVersion() == 7);
        current = std::move(replacement);
    };
    retire();
    auto library = current->options.get<server::TrustedUvmImport>()->library;
    current->preserveTrustedUvmForRetirement(false);
    files.write(files.root / "stable.sv", "package stable_pkg; localparam int X=43; endpackage\n");
    auto rebuilt = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                             files.root.string(), current.get(),
                                                             true);
    REQUIRE(rebuilt);
    REQUIRE(rebuilt->options.get<server::TrustedUvmImport>());
    CHECK(rebuilt->options.get<server::TrustedUvmImport>()->library != library);
    current = std::move(rebuilt);
    retire();
    current->openDocument(uri, text, 8, true);
    auto design = current->comp->createActiveDesignContext({});
    auto& compilation = design.getAnalysis().compilation;
    auto user = compilation.getPackage("user_pkg");
    REQUIRE(user);
    CHECK(*user->find("Y")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 46);
    for (const auto& diagnostic : compilation.getAllDiagnostics())
        CHECK_FALSE(diagnostic.isError());
    // Actual command-line changes still invalidate retained semantic inputs.
    files.write(files.root / "design.f", "-DCHANGED_CONFIGURATION\n" + filelist);
    current->preserveTrustedUvmForRetirement();
    auto rejected = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                              files.root.string(), current.get(),
                                                              true);
    CHECK_FALSE(rejected);
    CHECK(current->getDocument(uri)->textMatches(text));
}

TEST_CASE("A refused fixed package reports its first error and keeps native diagnostics",
          "[scope-semantic][scope-error-reason]") {
    const bool syntaxError = GENERATE(false, true);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv",
                syntaxError ? "package fixed_pkg; localparam int N=; endpackage\n"
                            : "package fixed_pkg; localparam int N=missing_fixed_value; endpackage\n");
    files.write(files.root / "consumer.sv",
                "module top; int value=fixed_pkg::N; endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"fixed_pkg"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    CHECK_FALSE(driver->options.get<server::TrustedUvmImport>());
    const auto status = rfl::json::write(driver->scopeLibraryStatus());
    CHECK(status.find("first error:") != std::string::npos);
    CHECK(status.find("fixed.sv:1:") != std::string::npos);
    CHECK(status.find(syntaxError ? "syntax errors" : "missing_fixed_value") != std::string::npos);
    config.experimentalScopeSemanticCache = false;
    auto native = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(native);
    auto& actual = driver->comp->getInstancesOfModule("top").front()->body.getCompilation();
    auto& expected = native->comp->getInstancesOfModule("top").front()->body.getCompilation();
    CHECK(DiagnosticEngine::reportAll(driver->sm, actual.getAllDiagnostics()) ==
          DiagnosticEngine::reportAll(native->sm, expected.getAllDiagnostics()));
}

TEST_CASE("Initial promotion separates RTL admission from borrowed exploration bodies",
          "[scope-semantic][initial-library]") {
    LibraryWorkspace files;
    const bool macroTypes = GENERATE(false, true);
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.compilationFilelist = "design.f";
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    files.write(files.root / "fixed.sv",
                "module stable #(parameter type T=logic)(input T a, output wire T y); "
                "assign y=~a; endmodule\n");
    auto source = [&](std::string_view expression) {
        return fmt::format("`define PAYLOAD(N) typedef struct packed {{logic [3:0] bits;}} N;\n"
                           "module top(input logic [3:0] a, output wire [3:0] y);\n"
                           "{} stable #(.T(payload_t)) u({},y); endmodule\n",
                           macroTypes ? "`PAYLOAD(payload_t)"
                                      : "typedef struct packed {logic [3:0] bits;} payload_t;",
                           expression);
    };
    files.write(files.root / "consumer.sv", source("a"));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto initial = server::ServerDriver::createForExplore(indexer, client, config,
                                                          files.root.string(), nullptr, true);
    REQUIRE(initial);
    REQUIRE_FALSE(initial->comp);
    auto setting = initial->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto exploration = setting->cache.lock();
    REQUIRE(exploration);
    std::unordered_map<std::string, std::shared_ptr<server::SlangDoc>> documents;
    for (const auto& [uri, doc] : initial->docs)
        documents.emplace(uri.getPath(), doc);
    auto borrowed = std::make_shared<server::ServerCompilationAnalysis>(
        documents, initial->options, initial->sm, lsp::RequestContext{}, false,
        initial->driver.getSourceOwner());
    borrowed->getAnalysisManager();
    INFO(DiagnosticEngine::reportAll(initial->sm, borrowed->compilation.getAllDiagnostics()));
    REQUIRE(exploration->status().publications > 0);
    CHECK(exploration->status().retainedRoots == std::vector<std::string>{"top.u"});
    auto provider = initial->options.get<server::TrustedUvmImport>()->library;
    auto promoted = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                              files.root.string(), initial.get(),
                                                              true);
    REQUIRE(promoted);
    REQUIRE(promoted->comp);
    CHECK(promoted->options.get<server::TrustedUvmImport>()->library == provider);
    setting = promoted->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto current = setting->cache.lock();
    REQUIRE(current);
    CHECK(current != exploration);
    CHECK(current->status().retainedRoots == std::vector<std::string>{"top.u"});
    initial.reset();
    documents.clear();
    // The old compilation owns its source lease independently of the driver.
    CHECK(borrowed->compilation.getRoot().topInstances.front()->body.find("u"));
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    promoted->openDocument(uri, source("a"), 1, true);
    promoted->onDocDidChange(
        {.textDocument = {.version = 2, .uri = uri},
         .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = source("~a")}}});
    promoted->runPendingDiagnostics();
    CHECK(current->status().hits > 0);
    CHECK(current->status().retainedRoots == std::vector<std::string>{"top.u"});
}

TEST_CASE("Fixed package semantic closure shares nominal types across consumer edits",
          "[scope-semantic]") {
    LibraryWorkspace files;
    const bool withUvm = GENERATE(false, true);
    Config config = withUvm ? files.config(false) : Config{};
    config.experimentalUvmSemanticCache = withUvm;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable_pkg"}, .maxMiB = 64};
    config.compilationFilelist = "design.f";
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 -DVALUE=1"}};
    files.write(files.root / "deps.sv", "package dep_pkg; class Base; int field; endclass "
                                        "typedef enum { A, B } Kind; endpackage\n");
    files.write(files.root / "stable.sv", "`undef VALUE\n`define VALUE 7\n"
                                          "package stable_pkg; class Object extends dep_pkg::Base; "
                                          "endclass class Holder #(type T=int); T value; endclass "
                                          "function int accept(dep_pkg::Base b); "
                                          "return b.field; endfunction endpackage\n");
    auto source = [](int value, bool error = false) {
        return fmt::format("package user_pkg; class Test extends stable_pkg::Object; "
                           "localparam int V={}; localparam int Macro=`VALUE; dep_pkg::Kind kind = "
                           "dep_pkg::A; stable_pkg::Holder#(Test) holder; "
                           "function int f(); return stable_pkg::accept(this){}; endfunction "
                           "endclass endpackage\n",
                           value, error ? "+missing" : "");
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "deps.sv\nstable.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    auto setting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    auto expectedPackages = std::vector<std::string>{"dep_pkg", "stable_pkg"};
    if (withUvm)
        expectedPackages.insert(expectedPackages.begin(), "uvm_pkg");
    REQUIRE(library->packages == expectedPackages);
    if (withUvm) {
        auto status = rfl::json::write(driver->trustedUvmStatus());
        CHECK(status.find("\"prepared\":true") != std::string::npos);
        CHECK(status.find("UVM shares the fixed scope semantic owner") != std::string::npos);
    }
    auto stable = library->compilation->getPackage("stable_pkg");
    auto dependency = library->compilation->getPackage("dep_pkg");
    auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, source(0), 1, true);
    auto verify = [&](server::ServerDriver& current, int value, bool error) {
        auto analysis = current.getDocument(uri)->getAnalysis();
        auto compilation = analysis->getCompilation();
        CHECK(compilation->getPackage("stable_pkg") == stable);
        CHECK(compilation->getPackage("dep_pkg") == dependency);
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        CHECK(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }) == error);
        auto cls = compilation->getPackage("user_pkg")->find("Test");
        REQUIRE(cls);
        auto& type = cls->as<ast::ClassType>();
        CHECK(type.getBaseClass() == stable->find("Object"));
        CHECK(*type.find("V")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == value);
        CHECK(*type.find("Macro")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 7);
    };
    verify(*driver, 0, false);
    const auto ownerBytes = library->compilation->getTotalBytesAllocated();
    for (int i = 1; i <= 6; ++i) {
        driver->onDocDidChange({.textDocument = {.version = i + 1, .uri = uri},
                                .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                                    .text = source(i, i % 2)}}});
        verify(*driver, i, i % 2);
        CHECK(library->compilation->getTotalBytesAllocated() == ownerBytes);
    }
    const auto generation = library->generation;
    std::weak_ptr<const void> originalOwner = library->sourceOwner;
    CHECK(library->consumers.load() >= 7);
    driver->preserveTrustedUvmForRetirement();
    auto replacement = server::ServerDriver::createForExplore(indexer, client, config,
                                                              files.root.string(), driver.get(),
                                                              true, true);
    REQUIRE(replacement);
    REQUIRE(replacement->options.get<server::TrustedUvmImport>());
    CHECK(replacement->options.get<server::TrustedUvmImport>()->library == library);
    if (withUvm) {
        REQUIRE(library->uvmParseTree);
        REQUIRE(replacement->driver.precompiledUvm);
        CHECK(&replacement->driver.precompiledUvm->root() == &library->uvmParseTree->root());
        CHECK(rfl::json::write(replacement->trustedUvmStatus()).find("\"archiveLoadMs\":0") !=
              std::string::npos);
    }
    driver.reset();
    verify(*replacement, 6, false);
    replacement->preserveTrustedUvmForRetirement(false);
    auto rebuilt = server::ServerDriver::createForExplore(indexer, client, config,
                                                          files.root.string(), replacement.get(),
                                                          true, true);
    REQUIRE(rebuilt);
    REQUIRE(rebuilt->options.get<server::TrustedUvmImport>());
    CHECK(rebuilt->options.get<server::TrustedUvmImport>()->library->generation != generation);
    replacement.reset();
    library.reset();
    CHECK(originalOwner.expired());
}

TEST_CASE("Fixed package semantic cache declines unsafe closures without hiding diagnostics",
          "[scope-semantic]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable_pkg"}, .maxMiB = 64};
    config.compilationFilelist = "design.f";
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1"}};
    files.write(files.root / "stable.sv",
                "package stable_pkg; class Object; endclass endpackage\n");
    files.write(files.root / "consumer.sv", "module user_top; MissingType value; endmodule\n");
    files.write(files.root / "design.f", "stable.sv\nconsumer.sv\n");
    SECTION("disabled") {
        config.experimentalScopeSemanticCache = false;
    }
    SECTION("budget") {
        config.frozenSources.value()->maxMiB = 0;
    }
    SECTION("missing") {
        config.frozenSources.value()->packages = {"missing_pkg"};
    }
    SECTION("ambiguous") {
        files.write(files.root / "stable.sv", "package stable_pkg; endpackage\n"
                                              "package stable_pkg; endpackage\n");
    }
    SECTION("unsupported checker declaration") {
        files.write(files.root / "stable.sv", "checker fixed_checker; endchecker\n"
                                              "package stable_pkg; endpackage\n");
    }
    SECTION("ambiguous dependency definition") {
        files.write(files.root / "stable.sv", "module duplicate; endmodule\n"
                                              "module duplicate; endmodule\n"
                                              "package stable_pkg; endpackage\n");
    }
    SECTION("missing RTL subtree") {
        config.frozenSources.value()->instances = std::vector<std::string>{"user_top.missing"};
    }
    SECTION("package is not an RTL instance") {
        config.frozenSources.value()->instances = std::vector<std::string>{"stable_pkg"};
    }
    SECTION("mutable dependency") {
        files.write(files.root / "stable.sv",
                    "package stable_pkg; "
                    "class Object extends user_pkg::Base; endclass endpackage\n");
        files.write(files.root / "consumer.sv",
                    "package user_pkg; class Base; endclass endpackage\n"
                    "module user_top; MissingType value; endmodule\n");
    }
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    CHECK_FALSE(driver->options.get<server::TrustedUvmImport>());
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, "module user_top; MissingType value; endmodule\n", 1, true);
    const auto& diagnostics =
        driver->getDocument(uri)->getAnalysis()->getCompilation()->getSemanticDiagnostics();
    CHECK(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
}

TEST_CASE("Fixed definitions preserve virtual interface identity and consumer overrides",
          "[scope-semantic][scope-definitions]") {
    const bool byInstance = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"stable_pkg"},
                                    .modules = std::vector<std::string>{"stable"},
                                    .maxMiB = 64};
    if (byInstance) {
        config.frozenSources.value()->modules = std::vector<std::string>{};
        config.frozenSources.value()->instances = std::vector<std::string>{"top.u"};
    }
    config.compilationFilelist = "design.f";
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
interface bus_if #(parameter int W=4); logic [W-1:0] data; endinterface
package stable_pkg;
  typedef virtual bus_if#(4) bus_t;
  function int read(bus_t b); return int'(b.data); endfunction
endpackage
module stable #(parameter int W=4)(input logic [W-1:0] a, output logic [W-1:0] y);
  assign y=a;
endmodule
module default_cell;
  (* fixed_attribute=1 *) parameter int W=4;
  logic [W-1:0] data;
endmodule
)");
    auto source = [](int width, bool bind, bool bad = false) {
        return fmt::format(R"(
module observer; wire seen=1'b1; endmodule
module top;
  bus_if#(4) bus();
  logic [{}:0] a,y;
  stable u(.a(a),.y(y));
  logic [2:0] wrong;
  stable v(.a(wrong),.y());
  defparam u.W={};
  stable_pkg::bus_t handle;
  initial begin handle=bus; $display(stable_pkg::read(bus)); end
  {}
endmodule
{}
)",
                           width - 1, width, bad ? "MissingType broken;" : "",
                           bind ? "bind stable observer obs();" : "");
    };
    files.write(files.root / "consumer.sv", source(4, false));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(driver);
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    auto setting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    REQUIRE(library->definitions == std::vector<std::string>{"bus_if", "stable", "default_cell"});
    auto def = library->compilation->tryGetDefinition("stable", library->compilation->getRoot())
                   .definition;
    REQUIRE(def);
    auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, source(4, false), 1, true);
    auto verify = [&](int width, bool bind, bool bad) {
        auto analysis = driver->getDocument(uri)->getAnalysis();
        auto compilation = analysis->getCompilation();
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
        CHECK(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }) == bad);
        const ast::InstanceSymbol* top = nullptr;
        for (const auto* candidate : compilation->getRoot().topInstances)
            if (candidate->name == "top")
                top = candidate;
        REQUIRE(top);
        const ast::InstanceSymbol* defaultCell = nullptr;
        for (const auto* candidate : compilation->getRoot().topInstances)
            if (candidate->name == "default_cell")
                defaultCell = candidate;
        REQUIRE(defaultCell);
        auto parameter = defaultCell->body.find("W");
        REQUIRE(parameter);
        CHECK(compilation->getAttributes(*parameter).size() == 1);
        auto instance = top->body.find("u");
        REQUIRE(instance);
        auto& inst = instance->as<ast::InstanceSymbol>();
        CHECK(&inst.getDefinition() == def);
        CHECK(inst.body.find("y")->as<ast::ValueSymbol>().getType().getBitWidth() ==
              unsigned(width));
        CHECK(bool(inst.body.find("obs")) == bind);
        CHECK(def->as<ast::DefinitionSymbol>().bindDirectives.empty());
        CHECK(def->as<ast::DefinitionSymbol>().getInstanceCount() == 0);
        auto nativeConfig = config;
        nativeConfig.experimentalScopeSemanticCache = false;
        Indexer nativeIndexer;
        ClientHarness nativeClient;
        auto native = server::ServerDriver::createForExplore(nativeIndexer, nativeClient,
                                                             nativeConfig, files.root.string(),
                                                             nullptr, true);
        REQUIRE(native);
        native->openDocument(uri, source(width, bind, bad), 1, true);
        const auto& expected =
            native->getDocument(uri)->getAnalysis()->getCompilation()->getSemanticDiagnostics();
        CHECK(DiagnosticEngine::reportAll(driver->sm, diagnostics) ==
              DiagnosticEngine::reportAll(native->sm, expected));
    };
    verify(4, false, false);
    const auto ownerBytes = library->compilation->getTotalBytesAllocated();
    for (int i = 1; i <= 6; ++i) {
        const auto width = i % 2 ? 5 : 4;
        driver->onDocDidChange({.textDocument = {.version = i + 1, .uri = uri},
                                .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                                    .text = source(width, i % 2, i % 3 == 1)}}});
        verify(width, i % 2, i % 3 == 1);
        CHECK(library->compilation->getTotalBytesAllocated() == ownerBytes);
    }
}

TEST_CASE("Fixed hierarchy queries follow current external port connections across edits",
          "[scope-semantic][scope-boundary]") {
    const bool byInstance = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{.maxMiB = 64};
    if (byInstance)
        config.frozenSources.value()->instances = std::vector<std::string>{"top.u"};
    else
        config.frozenSources.value()->modules = std::vector<std::string>{"stable"};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
module stable(input logic a, output logic y);
  wire internal_value = a;
  assign y = internal_value;
endmodule
)");
    auto source = [](bool alternate, bool renamed) {
        return fmt::format(R"(
module top(input logic first, second, output wire out_first, out_second);
  stable {}(.a({}), .y({}));
  stable other(.a(first), .y());
endmodule
)",
                           renamed ? "moved" : "u", alternate ? "second" : "first",
                           alternate ? "out_second" : "out_first");
    };
    files.write(files.root / "consumer.sv", source(false, false));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->comp);
    auto setting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, source(false, false), 1, true);
    // Preserve a fully analyzed old consumer while new consumers change the
    // boundary. Reuse may retain this owner, but must not mutate its connections.
    std::unordered_map<std::string, std::shared_ptr<server::SlangDoc>> oldDocuments;
    for (const auto& [documentUri, document] : driver->docs)
        oldDocuments.emplace(documentUri.getPath(), document);
    auto oldConsumer = std::make_shared<server::ServerCompilationAnalysis>(oldDocuments,
                                                                           driver->options,
                                                                           driver->sm);
    CHECK(server::ConeResult(oldConsumer->getDriverCone("top.u.a"), driver->sm).getPaths() ==
          std::vector<std::string>{"top.first"});
    const auto ownerBytes = library->compilation->getTotalBytesAllocated();
    auto cacheSetting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(cacheSetting);
    auto cache = cacheSetting->cache.lock();
    REQUIRE(cache);
    for (int i = 0; i < 8; ++i) {
        const auto hitsBeforeState = cache->status().hits;
        const bool alternate = i % 2;
        const bool renamed = i == 3 || i == 4;
        if (i)
            driver->onDocDidChange({.textDocument = {.version = i + 1, .uri = uri},
                                    .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                                        .text = source(alternate, renamed)}}});
        const std::string instance = renamed ? "top.moved" : "top.u";
        const std::string input = alternate ? "top.second" : "top.first";
        const std::string output = alternate ? "top.out_second" : "top.out_first";
        const std::string unusedOutput = alternate ? "top.out_first" : "top.out_second";
        INFO("edit=" << i << " instance=" << instance << " input=" << input);
        CHECK(driver->comp->getDriverCone(instance + ".a").getPaths() ==
              std::vector<std::string>{input});
        CHECK(driver->comp->getDriverCone("top.other.a").getPaths() ==
              std::vector<std::string>{"top.first"});
        CHECK(driver->comp->getDriverCone(output).getPaths() ==
              std::vector<std::string>{instance + ".y"});
        CHECK(driver->comp->getDriverCone(unusedOutput).getPaths().empty());
        // A renamed module-selected path becomes reusable on the next edit,
        // even while another instance already imports an older independent owner.
        if (!byInstance && i == 4)
            CHECK(cache->status().hits >= hitsBeforeState + 2);
        CHECK(server::ConeResult(oldConsumer->getDriverCone("top.u.a"), driver->sm).getPaths() ==
              std::vector<std::string>{"top.first"});
        CHECK(server::ConeResult(oldConsumer->getDriverCone("top.out_first"), driver->sm)
                  .getPaths() == std::vector<std::string>{"top.u.y"});
        auto nativeConfig = config;
        nativeConfig.experimentalScopeSemanticCache = false;
        Indexer nativeIndexer;
        ClientHarness nativeClient;
        auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                                nativeConfig, {"design.f"},
                                                                files.root.string(), nullptr, true);
        REQUIRE(native);
        native->openDocument(uri, source(alternate, renamed), i + 1, true);
        for (const auto& path : {instance + ".a", instance + ".internal_value", instance + ".y",
                                 std::string("top.other.a"), output, unusedOutput}) {
            const auto actual = driver->comp->getDriverCone(path).getLocations();
            const auto expected = native->comp->getDriverCone(path).getLocations();
            REQUIRE(actual.size() == expected.size());
            for (size_t j = 0; j < actual.size(); ++j) {
                CHECK(actual[j].path == expected[j].path);
                CHECK(rfl::json::write(actual[j].location) ==
                      rfl::json::write(expected[j].location));
            }
        }
        CHECK(library->compilation->getTotalBytesAllocated() == ownerBytes);
    }
    const auto cacheStatus = cache->status();
    CHECK(cacheStatus.publications > 0);
    CHECK(cacheStatus.hits > 0);
    CHECK(cacheStatus.baseBytes + cacheStatus.ownerBytes + cacheStatus.pinnedBytes <=
          cacheStatus.budgetBytes);
    // Context retirement preserves independent owners and current unsaved text.
    const auto hitsBeforeRetirement = cache->status().hits;
    driver->preserveTrustedUvmForRetirement();
    auto replacement = server::ServerDriver::createFromFileLists(indexer, client, config,
                                                                 {"design.f"}, files.root.string(),
                                                                 driver.get(), true);
    REQUIRE(replacement);
    REQUIRE(replacement->options.get<server::ScopeBodyImport>());
    CHECK(replacement->options.get<server::ScopeBodyImport>()->cache.lock() == cache);
    CHECK(replacement->comp->getDriverCone("top.u.a").getPaths() ==
          std::vector<std::string>{"top.second"});
    CHECK(cache->status().hits > hitsBeforeRetirement);
    const auto generation =
        replacement->options.get<server::TrustedUvmImport>()->library->generation;
    replacement->preserveTrustedUvmForRetirement(false);
    auto rebuilt = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                             files.root.string(), replacement.get(),
                                                             true);
    REQUIRE(rebuilt);
    REQUIRE(rebuilt->options.get<server::ScopeBodyImport>());
    CHECK(rebuilt->options.get<server::ScopeBodyImport>()->cache.lock() != cache);
    CHECK(rebuilt->options.get<server::TrustedUvmImport>()->library->generation != generation);
    CHECK(rebuilt->comp->getDriverCone("top.u.a").getPaths() ==
          std::vector<std::string>{"top.second"});
}

TEST_CASE("Whole retained subtrees preserve current boundaries and native instance counts",
          "[scope-semantic][scope-subtree]") {
    const bool byInstance = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{.maxMiB = 64};
    if (byInstance)
        config.frozenSources.value()->instances = std::vector<std::string>{"top.u"};
    else
        config.frozenSources.value()->modules = std::vector<std::string>{"stable"};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
module leaf #(parameter int W=2)(input logic [W-1:0] a, output wire [W-1:0] y);
  wire [W-1:0] internal_value = a;
  assign y = internal_value;
endmodule
module mid #(parameter int W=2)(input logic [W-1:0] a, output wire [W-1:0] y);
  wire [W-1:0] internal_value;
  leaf #(.W(W)) bottom(.a(a), .y(internal_value));
  assign y=internal_value;
endmodule
module stable #(parameter int W=2)(input logic [W-1:0] a, output wire [W-1:0] y);
  wire [W-1:0] internal_value;
  logic captured;
  always_ff @(posedge a[0]) captured <= a[1];
  wire narrow_value;
  wire [1:0] lane_values, array_values;
  mid #(.W(W)) child(.a(a), .y(internal_value));
  leaf #(.W(1)) narrow(.a(a[0]), .y(narrow_value));
  for (genvar i=0; i<2; i++) begin:g
    leaf #(.W(1)) lane(.a(a[i]), .y(lane_values[i]));
  end
  leaf #(.W(1)) arr[1:0](.a(a[1:0]), .y(array_values));
  assign y = internal_value;
endmodule
)");
    auto source = [byInstance](bool alternate, bool renamed, int width = 2) {
        const auto instanceWidth = byInstance && !renamed ? 2 : width;
        return fmt::format(R"(
module top(input logic [{}:0] first, second, output wire [{}:0] out_first, out_second);
  stable #(.W({})) {}(.a({}), .y({}));
  stable other(.a(first[1:0]), .y());
endmodule
)",
                           width - 1, width - 1, instanceWidth, renamed ? "moved" : "u",
                           alternate ? "second" : "first", alternate ? "out_second" : "out_first");
    };
    files.write(files.root / "consumer.sv", source(false, false));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->comp);
    auto setting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(uri, source(false, false), 1, true);
    // Preserve a fully analyzed old consumer while new consumers change the
    // boundary. Reuse may retain this owner, but must not mutate its connections.
    std::unordered_map<std::string, std::shared_ptr<server::SlangDoc>> oldDocuments;
    for (const auto& [documentUri, document] : driver->docs)
        oldDocuments.emplace(documentUri.getPath(), document);
    auto oldConsumer = std::make_shared<server::ServerCompilationAnalysis>(oldDocuments,
                                                                           driver->options,
                                                                           driver->sm);
    CHECK(server::ConeResult(oldConsumer->getDriverCone("top.u.a"), driver->sm).getPaths() ==
          std::vector<std::string>{"top.first"});
    const auto ownerBytes = library->compilation->getTotalBytesAllocated();
    auto cacheSetting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(cacheSetting);
    auto cache = cacheSetting->cache.lock();
    REQUIRE(cache);
    auto diagnosticText = [](SourceManager& sources, const auto& diagnostics) {
        // Independent source namespaces can register files in different orders.
        // Compare full per-diagnostic text, including notes and instance context.
        std::vector<std::string> result;
        for (const auto& diagnostic : diagnostics) {
            std::vector<Diagnostic> single{diagnostic};
            result.push_back(DiagnosticEngine::reportAll(sources, single));
        }
        std::ranges::sort(result);
        return result;
    };
    std::map<std::pair<std::string, int>, const ast::Symbol*> childIdentities;
    std::map<const ast::Compilation*, size_t> retainedAstBytes;
    for (int i = 0; i < 10; ++i) {
        const auto hitsBeforeState = cache->status().hits;
        const bool alternate = i % 2;
        const int width = (i == 1 || i == 2 || i >= 8) ? 4 : (i >= 6 ? 8 : 2);
        const bool renamed = i == 3 || i == 4;
        if (i)
            driver->onDocDidChange({.textDocument = {.version = i + 1, .uri = uri},
                                    .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                                        .text = source(alternate, renamed, width)}}});
        const std::string instance = renamed ? "top.moved" : "top.u";
        const std::string input = alternate ? "top.second" : "top.first";
        const std::string output = alternate ? "top.out_second" : "top.out_first";
        const std::string unusedOutput = alternate ? "top.out_first" : "top.out_second";
        INFO("edit=" << i << " instance=" << instance << " input=" << input);
        CHECK(driver->comp->getDriverCone(instance + ".a").getPaths() ==
              std::vector<std::string>{input});
        CHECK(driver->comp->getDriverCone("top.other.a").getPaths() ==
              std::vector<std::string>{"top.first"});
        CHECK(driver->comp->getDriverCone(output).getPaths() ==
              std::vector<std::string>{instance + ".y"});
        CHECK(driver->comp->getDriverCone(unusedOutput).getPaths().empty());
        const auto inputLoads = driver->comp->getLoadCone(instance + ".a").getPaths();
        CHECK(std::ranges::find(inputLoads, instance + ".a") == inputLoads.end());
        CHECK(std::ranges::find(inputLoads, instance + ".captured") != inputLoads.end());
        CHECK(driver->comp->getDriverCone(instance + ".child.a").getPaths() ==
              std::vector<std::string>{instance + ".a"});
        for (auto suffix : {".g[0].lane.a", ".g[1].lane.a", ".arr[0].a", ".arr[1].a"})
            CHECK(driver->comp->getDriverCone(instance + suffix).getPaths() ==
                  std::vector<std::string>{instance + ".a"});
        bool parentShared = false;
        for (auto candidate : driver->comp->getInstancesOfModule("stable")) {
            auto& compilation = candidate->body.getCompilation();
            INFO("semantic=" << DiagnosticEngine::reportAll(driver->sm,
                                                            compilation.getSemanticDiagnostics()));
            REQUIRE(
                std::ranges::none_of(compilation.getSemanticDiagnostics(),
                                     [](const auto& diagnostic) { return diagnostic.isError(); }));
            CHECK(compilation.getDefinitionInstanceCount(candidate->getDefinition()) == 2);
            auto child = candidate->body.find("child");
            REQUIRE(child);
            CHECK(compilation.getDefinitionInstanceCount(
                      child->as<ast::InstanceSymbol>().getDefinition()) == 2);
            auto bottom = child->as<ast::InstanceSymbol>().body.find("bottom");
            REQUIRE(bottom);
            CHECK(compilation.getDefinitionInstanceCount(
                      bottom->as<ast::InstanceSymbol>().getDefinition()) == 10);
            if (candidate->name == (renamed ? "moved" : "u")) {
                parentShared = compilation.isImportedInstanceBody(candidate->body);
                if (parentShared) {
                    CHECK(
                        compilation.isImportedInstanceBody(child->as<ast::InstanceSymbol>().body));
                    auto [identity, inserted] = childIdentities.emplace(std::pair{instance, width},
                                                                        child);
                    CHECK(identity->second == child);
                    CHECK_FALSE(child->as<ast::InstanceSymbol>().getCanonicalBody());
                    CHECK_FALSE(bottom->as<ast::InstanceSymbol>().getCanonicalBody());
                    CHECK(
                        compilation.isImportedInstanceBody(bottom->as<ast::InstanceSymbol>().body));
                    auto& owner = child->as<ast::InstanceSymbol>().body.getCompilation();
                    auto [bytes, firstOwnerUse] =
                        retainedAstBytes.emplace(&owner, owner.getTotalBytesAllocated());
                    CHECK(bytes->second == owner.getTotalBytesAllocated());
                }
            }
        }
        INFO("body cache=" << rfl::json::write(cache->status()));
        if ((i == 2 || i == 4 || i == 5 || i >= 7) && (!byInstance || !renamed))
            REQUIRE(parentShared);
        // A renamed module-selected path becomes reusable on the next edit,
        // even while another instance already imports an older independent owner.
        if (!byInstance && i == 4)
            CHECK(cache->status().hits >= hitsBeforeState + 2);
        CHECK(server::ConeResult(oldConsumer->getDriverCone("top.u.a"), driver->sm).getPaths() ==
              std::vector<std::string>{"top.first"});
        CHECK(server::ConeResult(oldConsumer->getDriverCone("top.out_first"), driver->sm)
                  .getPaths() == std::vector<std::string>{"top.u.y"});
        CHECK(server::ConeResult(oldConsumer->getDriverCone("top.u.child.bottom.a"), driver->sm)
                  .getPaths() == std::vector<std::string>{"top.u.child.a"});
        auto nativeConfig = config;
        nativeConfig.experimentalScopeSemanticCache = false;
        Indexer nativeIndexer;
        ClientHarness nativeClient;
        auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                                nativeConfig, {"design.f"},
                                                                files.root.string(), nullptr, true);
        REQUIRE(native);
        native->openDocument(uri, source(alternate, renamed, width), i + 1, true);
        for (const auto& path :
             {instance + ".a", instance + ".internal_value", instance + ".y", instance + ".child.a",
              instance + ".child.internal_value", instance + ".child.bottom.a",
              instance + ".child.bottom.internal_value", instance + ".g[0].lane.a",
              instance + ".g[1].lane.a", instance + ".arr[0].a", instance + ".arr[1].a",
              std::string("top.other.a"), output, unusedOutput}) {
            auto loadResult = [&](server::ServerCompilation& compilation) {
                std::pair<std::vector<std::string>, std::string> result;
                try {
                    for (const auto& entry : compilation.getLoadCone(path).getLocations())
                        result.first.push_back(rfl::json::write(entry));
                    // Cone leaves are ordered by symbol identity, which differs
                    // between independent owners; preserve complete endpoints.
                    std::ranges::sort(result.first);
                }
                catch (const std::runtime_error& error) {
                    result.second = error.what();
                }
                return result;
            };
            CHECK(loadResult(*driver->comp) == loadResult(*native->comp));
            const auto actual = driver->comp->getDriverCone(path).getLocations();
            const auto expected = native->comp->getDriverCone(path).getLocations();
            REQUIRE(actual.size() == expected.size());
            for (size_t j = 0; j < actual.size(); ++j) {
                CHECK(actual[j].path == expected[j].path);
                CHECK(rfl::json::write(actual[j].location) ==
                      rfl::json::write(expected[j].location));
            }
        }
        auto& actualCompilation =
            driver->comp->getInstancesOfModule("stable").front()->body.getCompilation();
        auto& nativeCompilation =
            native->comp->getInstancesOfModule("stable").front()->body.getCompilation();
        CHECK(diagnosticText(driver->sm, actualCompilation.getSemanticDiagnostics()) ==
              diagnosticText(native->sm, nativeCompilation.getSemanticDiagnostics()));
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                   analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualAnalysis(options), nativeAnalysis(options);
        actualCompilation.freeze();
        actualAnalysis.analyze(actualCompilation);
        actualCompilation.unfreeze();
        nativeCompilation.freeze();
        nativeAnalysis.analyze(nativeCompilation);
        nativeCompilation.unfreeze();
        const auto expected = diagnosticText(native->sm, nativeAnalysis.getDiagnostics());
        REQUIRE(std::ranges::any_of(expected, [](const auto& text) {
            return text.find("narrow_value") != std::string::npos;
        }));
        CHECK(diagnosticText(driver->sm, actualAnalysis.getDiagnostics()) == expected);
        CHECK(library->compilation->getTotalBytesAllocated() == ownerBytes);
    }
    const auto cacheStatus = cache->status();
    CHECK(cacheStatus.publications > 0);
    CHECK(cacheStatus.hits > 0);
    CHECK(cacheStatus.baseBytes + cacheStatus.ownerBytes + cacheStatus.pinnedBytes <=
          cacheStatus.budgetBytes);
    // Context retirement preserves independent owners and current unsaved text.
    const auto hitsBeforeRetirement = cache->status().hits;
    driver->preserveTrustedUvmForRetirement();
    auto replacement = server::ServerDriver::createFromFileLists(indexer, client, config,
                                                                 {"design.f"}, files.root.string(),
                                                                 driver.get(), true);
    REQUIRE(replacement);
    REQUIRE(replacement->options.get<server::ScopeBodyImport>());
    CHECK(replacement->options.get<server::ScopeBodyImport>()->cache.lock() == cache);
    CHECK(replacement->comp->getDriverCone("top.u.a").getPaths() ==
          std::vector<std::string>{"top.second"});
    CHECK(cache->status().hits > hitsBeforeRetirement);
    const auto generation =
        replacement->options.get<server::TrustedUvmImport>()->library->generation;
    replacement->preserveTrustedUvmForRetirement(false);
    auto rebuilt = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                             files.root.string(), replacement.get(),
                                                             true);
    REQUIRE(rebuilt);
    REQUIRE(rebuilt->options.get<server::ScopeBodyImport>());
    CHECK(rebuilt->options.get<server::ScopeBodyImport>()->cache.lock() != cache);
    CHECK(rebuilt->options.get<server::TrustedUvmImport>()->library->generation != generation);
    CHECK(rebuilt->comp->getDriverCone("top.u.a").getPaths() ==
          std::vector<std::string>{"top.second"});
}

TEST_CASE("Immutable instance body views retain symbols and bind current outside ports",
          "[scope-semantic][scope-body-view]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
package helpers;
  function logic ping; return 1'b1; endfunction
endpackage
module stable(input logic a, output wire y);
  (* keep=1 *) wire internal_value = a;
  assign y = internal_value;
endmodule
)");
    auto source = [](bool alternate, bool renamed) {
        return fmt::format(R"(
module top(input logic first, second, output wire out_first, out_second);
  stable {}(.a({}), .y({}));
endmodule
)",
                           renamed ? "moved" : "u", alternate ? "second" : "first",
                           alternate ? "out_second" : "out_first");
    };
    files.write(files.root / "consumer.sv", source(false, false));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->options.get<server::TrustedUvmImport>());
    auto makeConsumer = [&](bool alternate, bool renamed, bool oldUse = false) {
        auto text = source(alternate, renamed);
        if (oldUse)
            text.insert(text.rfind("endmodule"), "initial $display(helpers::ping());\n");
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            text, driver->sm, "consumer-edit.sv", "", driver->options));
        return compilation;
    };
    auto lookupInstance = [](ast::Compilation& compilation,
                             std::string_view name) -> const ast::InstanceSymbol& {
        const ast::InstanceSymbol* top = nullptr;
        for (auto candidate : compilation.getRoot().topInstances)
            if (candidate->name == "top")
                top = candidate;
        REQUIRE(top);
        auto symbol = top->body.find(name);
        REQUIRE(symbol);
        return symbol->as<ast::InstanceSymbol>();
    };
    auto original = makeConsumer(false, false, true);
    REQUIRE(original->getSemanticDiagnostics().empty());
    auto& retained = lookupInstance(*original, "u").body;
    auto retainedValue = retained.find("internal_value");
    REQUIRE(retainedValue);
    const auto ownerBytes = original->getTotalBytesAllocated();
    for (int i = 0; i < 8; ++i) {
        const bool alternate = i % 2;
        const bool renamed = i == 3 || i == 4;
        auto current = makeConsumer(alternate, renamed);
        auto& instance = lookupInstance(*current, renamed ? "moved" : "u");
        CHECK(current->tryImportInstanceBody(original, retained,
                                             const_cast<ast::InstanceBodySymbol&>(instance.body)) ==
              !renamed);
        CHECK(current->isImportedInstanceBody(instance.body) == !renamed);
        CHECK((instance.body.find("internal_value") == retainedValue) == !renamed);
        REQUIRE(current->getSemanticDiagnostics().empty());
        auto sharedValue = instance.body.find("internal_value");
        REQUIRE(sharedValue);
        CHECK(current->getAttributes(*sharedValue).size() == 1);
        struct CompletionProbe : server::completions::MemberCompletionQuery {
            using MemberCompletionQuery::addCompletions;
        };
        for(bool fromOutside:{false,true}) {
            std::vector<lsp::CompletionItem> items;
            CompletionProbe::addCompletions(items,&instance.body,
                server::CompletionContextKind::Expression,
                fromOutside ? instance.getParentScope() : &instance.body,
                "file:///consumer-edit.sv");
            auto item=std::ranges::find(items,"internal_value",&lsp::CompletionItem::label);
            REQUIRE(item!=items.end());
            REQUIRE(item->labelDetails);
            CHECK(item->labelDetails->description.has_value()==fromOutside);
        }
        analysis::AnalysisManager analysis(
            {.flags = analysis::AnalysisFlags::CheckUnused | analysis::AnalysisFlags::CheckShadow});
        current->freeze();
        analysis.analyze(*current);
        current->unfreeze();
        analysis::AnalysisQueries queries(*current, analysis);
        auto input = instance.body.find("a");
        REQUIRE(input);
        auto drivers = queries.getDrivers(input->as<ast::ValueSymbol>());
        REQUIRE(drivers.size() == 1);
        // The root port's driver must use the new frame even though its value
        // symbol and bound internal expressions are borrowed from the old body.
        CHECK(drivers.front()->containingSymbol == &instance.body);
        DriversTracer tracer(&input->as<ast::ValueSymbol>());
        instance.visit(tracer);
        CHECK(server::ConeResult(tracer.getLeaves(), driver->sm).getPaths() ==
              std::vector<std::string>{alternate ? "top.second" : "top.first"});
        CHECK(retained.parentInstance->getPortConnections()
                  .front()
                  ->getExpression()
                  ->getSymbolReference()
                  ->name == "first");
        // Compare all fresh flow / usage diagnostics. The retained consumer
        // calls helpers::ping, whereas this consumer does not: inheriting its
        // whole reference-status map would hide a current unused warning.
        auto native = makeConsumer(alternate, renamed);
        REQUIRE(native->getSemanticDiagnostics().empty());
        analysis::AnalysisManager nativeAnalysis(
            {.flags = analysis::AnalysisFlags::CheckUnused | analysis::AnalysisFlags::CheckShadow});
        native->freeze();
        nativeAnalysis.analyze(*native);
        native->unfreeze();
        const auto expectedDiagnostics =
            DiagnosticEngine::reportAll(driver->sm, nativeAnalysis.getDiagnostics());
        REQUIRE(expectedDiagnostics.find("ping") != std::string::npos);
        CHECK(DiagnosticEngine::reportAll(driver->sm, analysis.getDiagnostics()) ==
              expectedDiagnostics);
        CHECK(original->getTotalBytesAllocated() == ownerBytes);
    }
    // Once members have escaped, replacing a body would leave incompatible
    // identities in indexes and bound expressions. Decline without mutation.
    auto exposed = makeConsumer(false, false);
    auto& exposedBody = lookupInstance(*exposed, "u").body;
    auto nativeValue = exposedBody.find("internal_value");
    REQUIRE(nativeValue);
    CHECK_FALSE(exposed->tryImportInstanceBody(original, retained,
                                               const_cast<ast::InstanceBodySymbol&>(exposedBody)));
    CHECK(exposedBody.find("internal_value") == nativeValue);
    CHECK(original->getTotalBytesAllocated() == ownerBytes);
    std::weak_ptr<ast::Compilation> oldOwner = original;
    auto lease = makeConsumer(true, false);
    auto& leaseBody = lookupInstance(*lease, "u").body;
    REQUIRE(lease->tryImportInstanceBody(original, retained,
                                         const_cast<ast::InstanceBodySymbol&>(leaseBody)));
    original.reset();
    CHECK_FALSE(oldOwner.expired());
    lease.reset();
    CHECK(oldOwner.expired());
}

TEST_CASE("Query-only body lookup discovers a late compatible publication",
          "[scope-semantic][query-late-frozen-owner]") {
    LibraryWorkspace files;
    constexpr std::string_view consumer =
        "module top; stable left(); stable right(); endmodule\n";
    files.write(files.root / "fixed.sv", "module stable; localparam int VALUE=42; endmodule\n");
    files.write(files.root / "consumer.sv", consumer);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.left", "top.right"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto* provider = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(provider);
    REQUIRE(provider->library);
    auto cache = std::make_shared<server::ScopeBodyCache>(
        provider->library, std::numeric_limits<size_t>::max(), std::vector<std::string>{},
        std::vector<std::string>{"top.left", "top.right"});

    auto make = [&](bool queryOnly, bool incompatible = false) {
        auto opts = driver->options;
        opts.set(server::ScopeBodyImport{cache, {}, !queryOnly});
        auto compilerOpts = opts.getOrDefault<ast::CompilationOptions>();
        if (incompatible)
            ++compilerOpts.maxInstanceDepth;
        opts.set(compilerOpts);
        auto comp = std::make_shared<ast::Compilation>(opts);
        const auto mode = queryOnly ? server::ScopeBodyImportMode::LookupOnly
                                    : server::ScopeBodyImportMode::Publish;
        REQUIRE(server::importTrustedUvm(*comp, driver->sm, opts, {}, nullptr, mode));
        comp->addSyntaxTree(syntax::SyntaxTree::fromText(
            consumer, driver->sm, "late-publication-consumer.sv", "", opts), true);
        return comp;
    };
    auto body = [](ast::Compilation& comp, std::string_view name) -> const ast::InstanceBodySymbol& {
        const auto& root = comp.getRoot();
        REQUIRE(root.topInstances.size() == 1);
        const auto child = root.topInstances.front()->body.find(name);
        REQUIRE(child);
        return child->as<ast::InstanceSymbol>().body;
    };

    auto query = make(true);
    auto mismatch = make(true, true);
    const auto& early = body(*query, "left");
    REQUIRE(early.find("VALUE"));
    CHECK_FALSE(query->isImportedInstanceBody(early));
    CHECK(cache->status().publications == 0);

    auto publisher = make(false);
    publisher->enableInstanceBodyReferenceTracking(true);
    CHECK(std::ranges::none_of(publisher->getSemanticDiagnostics(),
                               [](const auto& diag) { return diag.isError(); }));
    publisher->offerInstanceBodies(publisher);
    REQUIRE(cache->status().publications == 1);
    REQUIRE(cache->status().retainedRoots.size() == 2);

    const auto& late = body(*query, "right");
    REQUIRE(late.find("VALUE"));
    CHECK_FALSE(query->isImportedInstanceBody(early));
    CHECK(query->isImportedInstanceBody(late));
    CHECK(query->getImportedInstanceBodyPaths() == std::vector<std::string>{"top.right"});
    const auto& other = body(*mismatch, "right");
    REQUIRE(other.find("VALUE"));
    CHECK_FALSE(mismatch->isImportedInstanceBody(other));
    (void)query->getSemanticDiagnostics();
    query->offerInstanceBodies(query);
    CHECK(cache->status().publications == 1);

    auto standaloneCache = std::make_shared<server::ScopeBodyCache>(
        provider->library, std::numeric_limits<size_t>::max(), std::vector<std::string>{},
        std::vector<std::string>{"top.left", "top.right"});
    auto standaloneOptions = driver->options;
    standaloneOptions.set(server::ScopeBodyImport{standaloneCache});
    auto tree = syntax::SyntaxTree::fromText(consumer, driver->sm, "standalone-consumer.sv", "",
                                             standaloneOptions);
    server::ShallowCompilation standalone(driver->sm, std::move(tree), standaloneOptions, {},
                                           nullptr, {});
    (void)standalone.getSemanticDiagnostics();
    CHECK(standaloneCache->status().publications > 0);
}

TEST_CASE("Automatic body variants match integral parameters and keep current argument references",
          "[scope-semantic][scope-body-parameters]") {
    const bool overrideMask = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
module stable #(parameter int W=4, parameter logic [W-1:0] MASK='1)
               (input logic [W-1:0] a, output wire [W-1:0] y);
  localparam int LG=$clog2(W);
  wire [W-1:0] q=a & MASK;
  assign y=q;
endmodule
)");
    auto source = [overrideMask](int width, int edit) {
        return fmt::format(R"(
// current edit {}
module top;
  localparam int WIDTH={};
  logic [WIDTH-1:0] a;
  wire [WIDTH-1:0] y;
  stable #(.W(WIDTH){}) u(.a(a), .y(y));
endmodule
)",
                           edit, width ? std::to_string(width) : "MissingWidth",
                           overrideMask ? ", .MASK('1)" : "");
    };
    files.write(files.root / "consumer.sv", source(4, 0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->options.get<server::ScopeBodyImport>());
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    REQUIRE(cache->status().publications > 0);
    auto make = [&](int width, int edit, bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(width, edit), driver->sm, "parameter-consumer.sv", "", driver->options));
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        REQUIRE(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
                    return diagnostic.isError();
                }) == (width == 0));
        return compilation;
    };
    auto instance = [](ast::Compilation& compilation) -> const ast::InstanceSymbol& {
        const ast::InstanceSymbol* top = nullptr;
        for (auto candidate : compilation.getRoot().topInstances)
            if (candidate->name == "top")
                top = candidate;
        REQUIRE(top);
        auto value = top->body.find("u");
        REQUIRE(value);
        return value->as<ast::InstanceSymbol>();
    };
    std::map<int, const ast::Symbol*> identities;
    std::vector<int> widths{4, 8, 8, 0, 8, 4, 16, 16, 4};
    for (size_t edit = 0; edit < widths.size(); ++edit) {
        const auto width = widths[edit];
        auto current = make(width, int(edit), false);
        if (!width) {
            auto native = make(width, int(edit), true);
            CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
                  DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
            current->offerInstanceBodies(current);
            continue;
        }
        auto& body = instance(*current).body;
        auto q = body.find("q");
        REQUIRE(q);
        CHECK(q->as<ast::ValueSymbol>().getType().getBitWidth() == unsigned(width));
        auto w = body.find("W");
        auto lg = body.find("LG");
        REQUIRE(w);
        REQUIRE(lg);
        CHECK(w->as<ast::ParameterSymbol>().getValue().integer().as<int>() == width);
        CHECK(lg->as<ast::ParameterSymbol>().getValue().integer().as<int>() == (width == 4   ? 2
                                                                                : width == 8 ? 3
                                                                                             : 4));
        if (current->isImportedInstanceBody(body)) {
            auto [it, inserted] = identities.emplace(width, q);
            CHECK(it->second == q);
            auto boundary = body.getBoundaryParameterInitializers();
            REQUIRE(boundary.size() == (overrideMask ? 2 : 1));
            auto reference = boundary.front()->getSymbolReference();
            REQUIRE(reference);
            CHECK(reference->name == "WIDTH");
            CHECK(&reference->getParentScope()->getCompilation() == current.get());
            auto text = driver->sm.getSourceText(boundary.front()->sourceRange.start().buffer());
            CHECK(text.find(fmt::format("current edit {}", edit)) != std::string_view::npos);
            CHECK(w->as<ast::ParameterSymbol>().getInitializer()->kind ==
                  ast::ExpressionKind::IntegerLiteral);
            CHECK_FALSE(w->as<ast::ParameterSymbol>().getDeclaredType()->getInitializerSyntax());
        }
        if (edit == 2 || edit == 4 || edit == 5 || edit == 7 || edit == 8)
            REQUIRE(current->isImportedInstanceBody(body));
        auto native = make(width, int(edit), true);
        analysis::AnalysisOptions analysisOptions{.flags = analysis::AnalysisFlags::CheckUnused |
                                                           analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualAnalysis(analysisOptions), nativeAnalysis(analysisOptions);
        current->freeze();
        actualAnalysis.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeAnalysis.analyze(*native);
        native->unfreeze();
        auto expected = DiagnosticEngine::reportAll(driver->sm, nativeAnalysis.getDiagnostics());
        REQUIRE(expected.find("LG") != std::string::npos);
        CHECK(DiagnosticEngine::reportAll(driver->sm, actualAnalysis.getDiagnostics()) == expected);
        current->offerInstanceBodies(current);
        CHECK(cache->status().baseBytes + cache->status().ownerBytes +
                  cache->status().pinnedBytes <=
              cache->status().budgetBytes);
    }
    CHECK(identities.size() == 3);
    CHECK(cache->status().publications >= 3);
}

TEST_CASE("Body signatures distinguish inferred parameter widths and signedness",
          "[scope-semantic][scope-body-parameters]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
module stable #(parameter W=8)(input logic [W-1:0] a, output wire [W-1:0] y);
  localparam int PW=$bits(W);
  assign y=a;
endmodule
)");
    auto source = [](std::string_view value) {
        return fmt::format("module top; localparam WIDTH={}; "
                           "logic [WIDTH-1:0] a; wire [WIDTH-1:0] y; "
                           "stable #(.W(WIDTH)) u(.a(a),.y(y)); endmodule\n",
                           value);
    };
    files.write(files.root / "consumer.sv", source("8"));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    const std::vector<std::string> values{"8", "8'd8", "8'd8", "8'sd8", "8'sd8", "8"};
    for (size_t i = 0; i < values.size(); ++i) {
        auto current = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*current, driver->sm, driver->options));
        current->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(values[i]), driver->sm, "inferred-parameter.sv", "", driver->options));
        REQUIRE(current->getSemanticDiagnostics().empty());
        const auto* top = current->getRoot().topInstances.front();
        REQUIRE(top->name == "top");
        auto symbol = top->body.find("u");
        REQUIRE(symbol);
        auto& body = symbol->as<ast::InstanceSymbol>().body;
        auto w = body.find("W");
        auto pw = body.find("PW");
        REQUIRE(w);
        REQUIRE(pw);
        const auto bits = values[i] == "8" ? 32 : 8;
        CHECK(w->as<ast::ValueSymbol>().getType().getBitWidth() == unsigned(bits));
        CHECK(w->as<ast::ValueSymbol>().getType().isSigned() == (values[i] != "8'd8"));
        CHECK(pw->as<ast::ParameterSymbol>().getValue().integer().as<int>() == bits);
        if (i == 2 || i == 4 || i == 5)
            CHECK(current->isImportedInstanceBody(body));
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().publications >= 3);
}

TEST_CASE("Frozen package imports preserve multidimensional packed types and constant usage",
          "[scope-semantic][scope-body-imports]") {
    const bool fixedPackage = GENERATE(false, true);
    const bool explicitImport = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    auto package = [](int mask) {
        return fmt::format("package constants_pkg; typedef logic bit_t; "
                           "localparam logic [1:0] MASK=2'd{}; "
                           "function automatic int width_for(input int x); return x; endfunction "
                           "function automatic int unused_helper(); return 1; endfunction "
                           "endpackage\n",
                           mask);
    };
    const auto fixed = fmt::format(R"(
module stable #(parameter int W=constants_pkg::width_for(2))
  (input constants_pkg::bit_t [1:0][W-1:0] a,
   output wire constants_pkg::bit_t [1:0][W-1:0] y);
  import constants_pkg::{};
  wire mask_bit = MASK[0];
  wire [1:0][W-1:0] q = a;
  assign y = mask_bit ? q : a;
endmodule
)",
                                   explicitImport ? "MASK" : "*");
    files.write(files.root / "fixed.sv", (fixedPackage ? package(3) : "") + fixed);
    auto source = [&](int width, int mask) {
        return (fixedPackage ? "" : package(mask)) + fmt::format(R"(
module top;
  localparam int WIDTH={};
  constants_pkg::bit_t [1:0][WIDTH-1:0] a;
  wire constants_pkg::bit_t [1:0][WIDTH-1:0] y;
  stable #(.W(WIDTH)) u(.a(a), .y(y));
endmodule
)",
                                                                 width);
    };
    auto initial = source(2, 3);
    initial.insert(initial.rfind("endmodule"),
                   "initial $display(constants_pkg::unused_helper());\n");
    files.write(files.root / "consumer.sv", initial);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    auto make = [&](int width, int mask, bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(width, mask), driver->sm, "package-import-consumer.sv", "", driver->options));
        INFO(DiagnosticEngine::reportAll(driver->sm, compilation->getSemanticDiagnostics()));
        REQUIRE(compilation->getSemanticDiagnostics().empty());
        return compilation;
    };
    std::map<int, const ast::Symbol*> identities;
    const std::vector<int> widths{2, 4, 4, 2, 4};
    for (size_t edit = 0; edit < widths.size(); ++edit) {
        auto current = make(widths[edit], int(edit % 4), false);
        auto native = make(widths[edit], int(edit % 4), true);
        const auto& top = *current->getRoot().topInstances.front();
        REQUIRE(top.name == "top");
        auto instance = top.body.find("u");
        REQUIRE(instance);
        const auto& body = instance->as<ast::InstanceSymbol>().body;
        auto q = body.find("q");
        REQUIRE(q);
        CHECK(q->as<ast::ValueSymbol>().getType().getBitWidth() == unsigned(2 * widths[edit]));
        if (fixedPackage && (edit == 2 || edit == 3 || edit == 4))
            REQUIRE(current->isImportedInstanceBody(body));
        if (!fixedPackage)
            CHECK_FALSE(current->isImportedInstanceBody(body));
        if (current->isImportedInstanceBody(body)) {
            auto [entry, inserted] = identities.emplace(widths[edit], q);
            CHECK(entry->second == q);
        }
        auto bit = body.find("mask_bit");
        REQUIRE(bit);
        auto initializer = bit->getDeclaredType()->getInitializer();
        REQUIRE(initializer);
        const ast::ParameterSymbol* mask = nullptr;
        initializer->visitSymbolReferences([&](const ast::Expression&, const ast::Symbol& symbol) {
            if (symbol.name == "MASK")
                mask = symbol.as_if<ast::ParameterSymbol>();
        });
        REQUIRE(mask);
        CHECK(mask->getValue().integer().as<int>() == (fixedPackage ? 3 : int(edit % 4)));
        CHECK((&mask->getParentScope()->getCompilation() != current.get()) == fixedPackage);
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                   analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualAnalysis(options), nativeAnalysis(options);
        current->freeze();
        actualAnalysis.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeAnalysis.analyze(*native);
        native->unfreeze();
        const auto expected = DiagnosticEngine::reportAll(driver->sm,
                                                          nativeAnalysis.getDiagnostics());
        CHECK(DiagnosticEngine::reportAll(driver->sm, actualAnalysis.getDiagnostics()) == expected);
        CHECK(current->isReferenced(*mask->getSyntax()).first);
        auto helper = current->getPackage("constants_pkg")->find("width_for");
        REQUIRE(helper);
        CHECK(current->isReferenced(*helper->getSyntax()).first);
        REQUIRE(expected.find("unused_helper") != std::string::npos);
        current->offerInstanceBodies(current);
    }
    CHECK((cache->status().publications > 0) == fixedPackage);
    CHECK((cache->status().hits > 0) == fixedPackage);
}

TEST_CASE("Frozen package enum and aggregate parameter variants retain nominal identity",
          "[scope-semantic][scope-body-package-types]") {
    const bool useUnion = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", fmt::format(R"(
package constants_pkg;
  typedef enum logic [1:0] {{ ADD=0, SUB=1 }} op_t;
  typedef {} packed {{ logic [3:0] data; logic [3:0] tag; }} packet_t;
endpackage
module stable #(parameter int data=0,
                parameter constants_pkg::op_t OP=constants_pkg::ADD,
                parameter constants_pkg::packet_t MASK={})
               (input constants_pkg::packet_t a, output wire constants_pkg::packet_t y);
  import constants_pkg::*;
  packet_t q;
  op_t operation = OP;
  assign q.data = a.data ^ MASK.data;
  {}
  assign y = operation == ADD ? q : a;
endmodule
)",
                                                     useUnion ? "union" : "struct",
                                                     useUnion ? "'{data:'0}" : "'{data:'0,tag:'0}",
                                                     useUnion ? "" : "assign q.tag = a.tag;"));
    auto source = [](bool subtract, int mask) {
        return fmt::format(R"(
module top;
  constants_pkg::packet_t a;
  wire constants_pkg::packet_t y;
  stable #(.OP(constants_pkg::{}), .MASK({})) u(.a(a),.y(y));
endmodule
)",
                           subtract ? "SUB" : "ADD", mask ? "'1" : "'0");
    };
    files.write(files.root / "consumer.sv", source(false, 0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    auto make = [&](bool subtract, int mask, bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(subtract, mask), driver->sm, "package-types-consumer.sv", "", driver->options));
        INFO(DiagnosticEngine::reportAll(driver->sm, compilation->getSemanticDiagnostics()));
        REQUIRE(compilation->getSemanticDiagnostics().empty());
        return compilation;
    };
    std::map<std::pair<bool, int>, const ast::Symbol*> identities;
    const std::vector<std::pair<bool, int>> values{{false, 0}, {true, 0}, {true, 0},
                                                   {true, 1},  {true, 1}, {false, 0}};
    for (size_t edit = 0; edit < values.size(); ++edit) {
        auto [subtract, mask] = values[edit];
        auto current = make(subtract, mask, false);
        auto native = make(subtract, mask, true);
        const auto& body =
            current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        auto q = body.find("q");
        REQUIRE(q);
        const auto& type = q->as<ast::ValueSymbol>().getType();
        CHECK(type.getBitWidth() == (useUnion ? 4 : 8));
        auto declared = current->getPackage("constants_pkg")->find("packet_t");
        REQUIRE(declared);
        CHECK(&type.getCanonicalType() == &declared->as<ast::Type>().getCanonicalType());
        auto op = body.find("OP");
        REQUIRE(op);
        CHECK(op->as<ast::ParameterSymbol>().getValue().integer().as<int>() == int(subtract));
        if (edit == 2 || edit == 4 || edit == 5)
            REQUIRE(current->isImportedInstanceBody(body));
        if (current->isImportedInstanceBody(body)) {
            auto [identity, inserted] = identities.emplace(values[edit], q);
            CHECK(identity->second == q);
        }
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                   analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualAnalysis(options), nativeAnalysis(options);
        current->freeze();
        actualAnalysis.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeAnalysis.analyze(*native);
        native->unfreeze();
        const auto expected = DiagnosticEngine::reportAll(driver->sm,
                                                          nativeAnalysis.getDiagnostics());
        REQUIRE(expected.find("unused parameter 'data'") != std::string::npos);
        CHECK(DiagnosticEngine::reportAll(driver->sm, actualAnalysis.getDiagnostics()) == expected);
        current->offerInstanceBodies(current);
    }
    std::shared_ptr<ast::Compilation> invalid, invalidNative;
    for (const bool nativeMode : {false, true}) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (nativeMode)
            compilation->setInstanceBodyReuseHooks({}, {});
        auto text = source(false, 0);
        auto position = text.find("constants_pkg::ADD");
        REQUIRE(position != std::string::npos);
        text.replace(position, std::string_view("constants_pkg::ADD").size(), "other_pkg::ADD");
        text = "package other_pkg; typedef enum logic [1:0] {ADD=0} op_t; endpackage\n" + text;
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            text, driver->sm, "foreign-enum-consumer.sv", "", driver->options));
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        REQUIRE(std::ranges::any_of(diagnostics,
                                    [](const auto& diagnostic) { return diagnostic.isError(); }));
        (nativeMode ? invalidNative : invalid) = compilation;
    }
    CHECK(DiagnosticEngine::reportAll(driver->sm, invalid->getSemanticDiagnostics()) ==
          DiagnosticEngine::reportAll(driver->sm, invalidNative->getSemanticDiagnostics()));
    auto repaired = make(false, 0, false);
    const auto& repairedBody =
        repaired->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
    CHECK(repaired->isImportedInstanceBody(repairedBody));
    CHECK(cache->status().publications >= 3);
}

TEST_CASE("Fixed module source views share the selected current design and driver analysis",
          "[scope-semantic][scope-source-view]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const std::string fixed = R"(
package shared_data; logic flag=1'b0; endpackage
module stable #(parameter int W=2)
  (input logic clk, input logic [W-1:0] a, output logic [W-1:0] y);
  always_ff @(posedge clk) y <= a;
endmodule
)";
    files.write(files.root / "fixed.sv", fixed);
    auto source = [](int width) {
        return fmt::format("module top; logic clk; logic [{}:0] a,y; "
                           "stable #(.W({})) u(.clk(clk),.a(a),.y(y)); endmodule\n",
                           width - 1, width);
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    REQUIRE(library);
    const auto bytes = library->compilation->getTotalBytesAllocated();
    const auto consumerUri = URI::fromFile(files.root / "consumer.sv");
    const auto fixedUri = URI::fromFile(files.root / "fixed.sv");
    driver->openDocument(consumerUri, source(4), 1, true);
    driver->openDocument(fixedUri, fixed, 1, true);
    std::shared_ptr<ast::Compilation> oldView;
    for (int edit = 0; edit < 3; ++edit) {
        const int width = edit == 1 ? 8 : 4;
        if (edit)
            driver->onDocDidChange({.textDocument = {.version = edit + 1, .uri = consumerUri},
                                    .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                                        .text = source(width)}}});
        REQUIRE(driver->comp->setActiveInstance("top.u"));
        const auto& instances = driver->comp->getInstancesOfModule("stable");
        REQUIRE(instances.size() == 1);
        auto current = instances.front();
        auto analysis = driver->getDocument(fixedUri)->getAnalysis();
        // Repeated queries of the same immutable provider must validate against
        // the selected provider tree, just as analysis construction does.
        CHECK(driver->getDocument(fixedUri)->getAnalysis() == analysis);
        CHECK(driver->getDocument(fixedUri)->getAnalysisAndInputs({}).second == analysis);
        const auto& projected = analysis->getShallowCompilation()->getSourceInstances();
        REQUIRE(projected.size() == 1);
        CHECK(projected.front() == current);
        CHECK(analysis->getCompilation().get() == &current->body.getCompilation());
        auto y = current->body.find("y");
        REQUIRE(y);
        CHECK(y->as<ast::ValueSymbol>().getType().getBitWidth() == unsigned(width));
        CHECK_FALSE(analysis->getDrivers(y->as<ast::ValueSymbol>()).empty());
        auto flag = analysis->getCompilation()->getPackage("shared_data")->find("flag");
        REQUIRE(flag);
        auto fullContext = driver->comp->createActiveDesignContext({});
        CHECK(analysis->getDrivers(flag->as<ast::ValueSymbol>()) ==
              fullContext.getAnalysis().getDrivers(flag->as<ast::ValueSymbol>()));
        CHECK(library->compilation->getTotalBytesAllocated() == bytes);
        if (edit == 0)
            oldView = analysis->getCompilation();
    }
    REQUIRE(oldView);
    auto oldY = oldView->getRoot()
                    .topInstances.front()
                    ->body.find("u")
                    ->as<ast::InstanceSymbol>()
                    .body.find("y");
    REQUIRE(oldY);
    CHECK(oldY->as<ast::ValueSymbol>().getType().getBitWidth() == 4);
    driver.reset();
    CHECK(oldY->as<ast::ValueSymbol>().getType().getBitWidth() == 4);
}

TEST_CASE("Parameter-only probing reuses certified local type queries but rejects mutable aliases",
          "[scope-semantic][scope-body-parameters]") {
    const bool deferredQuery = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const auto fixed = deferredQuery ? "module stable(output wire y); logic [3:0] q; "
                                       "localparam int N=$bits(q); assign y=q[0]; endmodule\n"
                                     : "module stable(output wire y); consumer_types::data_t q; "
                                       "assign y=q[0]; endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    auto source = [](int bits) {
        return fmt::format("package consumer_types; typedef logic [{}:0] data_t; endpackage\n"
                           "module top; wire y; stable u(.y(y)); endmodule\n",
                           bits - 1);
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->options.get<server::TrustedUvmImport>());
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int bits : {4, 8, 4}) {
        auto current = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*current, driver->sm, driver->options));
        current->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(bits), driver->sm, "deferred-parameter.sv", "", driver->options));
        REQUIRE(current->getSemanticDiagnostics().empty());
        const auto* top = current->getRoot().topInstances.front();
        REQUIRE(top->name == "top");
        auto instance = top->body.find("u");
        REQUIRE(instance);
        auto& body = instance->as<ast::InstanceSymbol>().body;
        auto q = body.find("q");
        REQUIRE(q);
        CHECK(q->as<ast::ValueSymbol>().getType().getBitWidth() ==
              unsigned(deferredQuery ? 4 : bits));
        if (deferredQuery) {
            auto n = body.find("N");
            REQUIRE(n);
            CHECK(n->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 4);
        }
        if (deferredQuery && bits == 8)
            CHECK(current->isImportedInstanceBody(body));
        if (!deferredQuery)
            CHECK_FALSE(current->isImportedInstanceBody(body));
        current->offerInstanceBodies(current);
        CHECK((cache->status().publications > 0) == deferredQuery);
    }
}

TEST_CASE("Closed local signal type queries preserve widths values and diagnostics across variants",
          "[scope-semantic][scope-body-type-queries]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
package provider;
  typedef struct packed {logic[3:0] payload; logic tag;} packet_t;
endpackage
module stable #(parameter int W=4, DIM=1)(input logic[W-1:0] a, output wire[31:0] y);
  provider::packet_t packet;
  logic[W-1:0] table_data [1:0];
  localparam int N=$bits(a)+$bits(packet.payload)+$size(table_data,DIM);
  localparam int SHAPE=$left(a)+$right(a)+$low(a)+$high(a)+$increment(a)+
                      $dimensions(table_data)+$unpacked_dimensions(table_data);
  assign packet.payload=4'(a);
  assign packet.tag=1'b0;
  assign y=32'(N+SHAPE);
endmodule
)");
    auto source = [](int width) {
        return fmt::format("module top; logic[{}:0] a; wire[31:0] y; "
                           "stable #(.W({})) u(a,y); endmodule\n", width - 1, width);
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    int previous = 0;
    for (int width : {4, 4, 8, 8, 4, 4}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(width), driver->sm, "type-query-consumer.sv", "", driver->options));
            return compilation;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getAllDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        REQUIRE_FALSE(current->hasIssuedErrors());
        const auto& actual = current->getRoot().topInstances.front()->body.find("u")
                                 ->as<ast::InstanceSymbol>().body;
        CHECK(actual.find("N")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == width+6);
        if (width == previous)
            CHECK(current->isImportedInstanceBody(actual));
        current->offerInstanceBodies(current);
        previous = width;
    }
    CHECK(cache->status().hits >= 3);
}

TEST_CASE("Type-query certification still refuses runtime values dynamic shapes and public defaults",
          "[scope-semantic][scope-body-type-queries]") {
    const auto mode = GENERATE("runtime", "dynamic", "dimension", "public-default", "public-local-type");
    CAPTURE(mode);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const std::string kind = mode;
    std::string fixed = "module stable(input logic[3:0] a, input int dim, output wire[31:0] y); ";
    if (kind == "runtime")
        fixed += "localparam int N=$countones(a);";
    else if (kind == "dynamic")
        fixed += "int dynamic_data[]; localparam int N=$size(dynamic_data);";
    else if (kind == "dimension")
        fixed += "logic[3:0] fixed_data[2]; localparam int N=$size(fixed_data,dim);";
    else if (kind == "public-default")
        fixed = "module stable #(parameter int N=$bits(q)) "
                "(input logic[3:0] a, input int dim, output wire[31:0] y); logic[3:0] q;";
    else
        fixed = "module stable #(parameter int N=$bits(word_t)) "
                "(input logic[3:0] a, input int dim, output wire[31:0] y); typedef logic [3:0] word_t;";
    fixed += "assign y=32'(N); endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    const std::string source = "module top; wire[31:0] y; stable u(4'b1,1,y); endmodule\n";
    files.write(files.root / "consumer.sv", source);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    for (int repeat = 0; repeat < 2; ++repeat) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source, driver->sm, "unsafe-query-consumer.sv", "", driver->options));
            return compilation;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getAllDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        current->offerInstanceBodies(current);
        CHECK(cache->status().publications == 0);
    }
}

TEST_CASE("Runtime randomize and plusargs retain local binding and audit mutable dependencies",
          "[scope-semantic][scope-body-randomize]") {
    const auto mode = GENERATE("plain", "inline", "outside", "class", "constant",
                               "plusargs", "outside-plusargs", "distribution",
                               "distribution-external-weight", "distribution-external-item",
                               "distribution-default", "distribution-default-external");
    const std::string kind = mode;
    const bool reusable = kind == "plain" || kind == "inline" || kind == "plusargs" ||
                          kind == "distribution" || kind == "distribution-default";
    CAPTURE(mode);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), std::string("--single-unit --threads 1 --top top")+
            (kind.starts_with("distribution-default") ? " --std 1800-2023" : "")}};
    std::string fixed = "module stable #(parameter int W=4)(output wire[W-1:0] y); ";
    if (kind == "class") {
        fixed += "class C; rand bit[3:0] data; endclass C item=new; "
                 "initial if(!item.randomize()) $error(\"randomize failed\"); assign y=W'(0);";
    }
    else if (kind == "plusargs" || kind == "outside-plusargs") {
        fixed += "bit[W-1:0] data; initial begin void'($value$plusargs(\"data=%h\",";
        fixed += kind == "plusargs" ? "data" : "mutable_limits::target";
        fixed += ")); if($test$plusargs(\"override_data\")) data='1; end assign y=data;";
    }
    else if (kind == "constant") {
        fixed += "bit[W-1:0] data; localparam int R=std::randomize(data); assign y=W'(R);";
    }
    else {
        fixed += "function automatic bit[W-1:0] choose(); bit[W-1:0] data; "
                 "if(!std::randomize(data)";
        if (kind == "inline")
            fixed += " with {data inside {[1:(1<<W)-1]};}";
        else if (kind == "outside")
            fixed += " with {data < mutable_limits::LIMIT;}";
        else if (kind == "distribution")
            fixed += " with {data dist {[1:(1<<W)-1] :/ W, 0 := 1};}";
        else if (kind == "distribution-external-weight")
            fixed += " with {data dist {[1:(1<<W)-1] :/ mutable_limits::LIMIT, 0 := 1};}";
        else if (kind == "distribution-external-item")
            fixed += " with {data dist {mutable_limits::target := W, 0 := 1};}";
        else if (kind == "distribution-default" || kind == "distribution-default-external")
            fixed += std::string(" with {data dist {0 := 1, default :/ ")+
                     (kind=="distribution-default" ? "W" : "mutable_limits::LIMIT")+"};}";
        fixed += ") $error(\"randomize failed\"); return data; endfunction assign y=choose();";
    }
    fixed += " endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    auto source = [](int width) {
        return fmt::format("package mutable_limits; parameter int LIMIT={}; int target; endpackage\n"
                           "module top; wire[{}:0] y; stable #(.W({})) u(y); endmodule\n",
                           width - 1, width - 1, width);
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    int previous = 0;
    for (int width : {4, 4, 8, 8}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(width), driver->sm, "randomize-consumer.sv", "", driver->options));
            return compilation;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getAllDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        CHECK(current->hasIssuedErrors() == (kind == "constant"));
        const auto& actual = current->getRoot().topInstances.front()->body.find("u")
                                 ->as<ast::InstanceSymbol>().body;
        if (width == previous)
            CHECK(current->isImportedInstanceBody(actual) == reusable);
        current->offerInstanceBodies(current);
        CHECK((cache->status().publications > 0) == reusable);
        previous = width;
    }
}

TEST_CASE("Named assertion declarations close expanded bodies and folded repetition dependencies",
          "[scope-semantic][scope-body-named-assertions]") {
    const bool full = GENERATE(false, true);
    const auto mode = GENERATE("sequence", "property", "unused-external", "delay-external",
                               "formal", "local-variable", "local-variable-external", "default-clock", "disable-external",
                               "clocking-vars", "unbounded-delay", "unbounded-repetition",
                               "unbounded-external", "inline-local", "inline-fixed", "inline-delay-external",
                               "inline-range-external", "inline-unbounded-external",
                               "inline-repetition-external", "inline-repetition-range-external");
    const std::string kind = mode;
    const bool reusable = kind == "sequence" || kind == "property" || kind == "default-clock" ||
                          kind == "local-variable" || kind == "unbounded-delay" ||
                          kind == "unbounded-repetition" || kind == "inline-local" || kind == "inline-fixed";
    CAPTURE(mode, full);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = kind == "inline-fixed" ? std::vector<std::string>{"fixed_limits"}
                                            : std::vector<std::string>{},
        .modules = std::vector<std::string>{"stable"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --top top") +
             (full ? " --top zz_full_context -G Q=2" : "")}};
    std::string fixed = (kind == "inline-fixed"
                             ? "package fixed_limits; localparam int DELAY=2; endpackage\n" : "") +
                        std::string("module stable #(parameter int W=2)"
                        "(input logic clk, input logic rst_ni, input logic[W-1:0] a, "
                        "output wire[W-1:0] y); ");
    if (kind == "inline-local")
        fixed += "assert property(@(posedge clk) a[0] ##W a[0] [*1:W]); ";
    else if (kind == "inline-fixed")
        fixed += "assert property(@(posedge clk) a[0] ##[fixed_limits::DELAY:$] "
                 "a[0] [*1:fixed_limits::DELAY]); ";
    else if (kind == "inline-delay-external")
        fixed += "assert property(@(posedge clk) a[0] ##mutable_limits::DELAY a[0]); ";
    else if (kind == "inline-range-external")
        fixed += "assert property(@(posedge clk) a[0] ##[0:mutable_limits::DELAY] a[0]); ";
    else if (kind == "inline-unbounded-external")
        fixed += "assert property(@(posedge clk) a[0] ##[mutable_limits::DELAY:$] a[0]); ";
    else if (kind == "inline-repetition-external")
        fixed += "assert property(@(posedge clk) a[0] [*mutable_limits::DELAY]); ";
    else if (kind == "inline-repetition-range-external")
        fixed += "assert property(@(posedge clk) a[0] [*1:mutable_limits::DELAY]); ";
    else if (kind == "unused-external")
        fixed += "sequence unused_s; mutable_limits::flag; endsequence ";
    else if (kind == "delay-external")
        fixed += "sequence s; a[0] ##mutable_limits::DELAY a[0]; endsequence "
                 "assert property(@(posedge clk) s); ";
    else if (kind == "unbounded-delay" || kind == "unbounded-external")
        fixed += "sequence s; a[0] ##[" +
                 std::string(kind == "unbounded-external" ? "mutable_limits::DELAY" : "W") +
                 ":$] a[0]; endsequence assert property(@(posedge clk) s); ";
    else if (kind == "unbounded-repetition")
        fixed += "sequence s; a[0] [*W:$]; endsequence assert property(@(posedge clk) s); ";
    else if (kind == "formal")
        fixed += "sequence s(logic b); b; endsequence "
                 "assert property(@(posedge clk) s(a[0])); ";
    else if (kind == "local-variable")
        fixed += "sequence s; int v; (1,v=1) ##1 (v==1); endsequence "
                 "assert property(@(posedge clk) s); ";
    else if (kind == "local-variable-external")
        fixed += "sequence s; int v; (1,v=mutable_limits::flag) ##1 (v==1); endsequence "
                 "assert property(@(posedge clk) s); ";
    else if (kind == "default-clock")
        fixed += "default disable iff !rst_ni; default clocking @(posedge clk); endclocking "
                 "sequence s; a[0] [*W]; endsequence property p; s |-> ##1 a[0]; endproperty "
                 "assert property(p); ";
    else if (kind == "disable-external")
        fixed += "default disable iff mutable_limits::flag; "
                 "sequence unused_s; a[0]; endsequence ";
    else if (kind == "clocking-vars")
        fixed += "default clocking @(posedge clk); input a; endclocking "
                 "sequence s; a[0]; endsequence assert property(s); ";
    else {
        fixed += "sequence s; a[0] [*W]; endsequence ";
        if (kind == "property")
            fixed += "property p; @(posedge clk) s |-> ##1 a[0]; endproperty assert property(p); ";
        else
            fixed += "assert property(@(posedge clk) s); ";
    }
    fixed += "assign y=a; endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    auto source = [&](int width, int delay) {
        return fmt::format("package mutable_limits; parameter int DELAY={}; bit flag; endpackage\n"
                           "module top #(parameter Q=1); logic clk; logic[{}:0] a; wire[{}:0] y; "
                           "stable #(.W({})) u(clk,1'b1,a,y); endmodule\n",
                           delay, width - 1, width - 1, width) +
               (full ? "module zz_full_context; endmodule\n" : "");
    };
    files.write(files.root / "consumer.sv", source(2,2));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    int previous = 0;
    for (const auto [width, delay] :
         std::vector<std::pair<int,int>>{{2,2},{2,3},{4,4},{4,5}}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(width,delay), driver->sm, "assertion-consumer.sv", "", driver->options));
            return compilation;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getAllDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        REQUIRE_FALSE(current->hasIssuedErrors());
        const auto& actual = current->getRoot().topInstances.front()->body.find("u")
                                 ->as<ast::InstanceSymbol>().body;
        if (width == previous)
            CHECK(current->isImportedInstanceBody(actual) == reusable);
        if (kind == "default-clock") {
            const auto& expected = native->getRoot().topInstances.front()->body.find("u")
                                       ->as<ast::InstanceSymbol>().body;
            auto clock = current->getDefaultClocking(actual);
            auto expectedClock = native->getDefaultClocking(expected);
            REQUIRE(clock);
            REQUIRE(expectedClock);
            CHECK(clock->getSyntax() == expectedClock->getSyntax());
            auto disable = current->getDefaultDisable(actual);
            auto expectedDisable = native->getDefaultDisable(expected);
            REQUIRE(disable);
            REQUIRE(expectedDisable);
            CHECK(disable->syntax == expectedDisable->syntax);
        }
        current->offerInstanceBodies(current);
        CHECK((cache->status().publications > 0) == reusable);
        previous = width;
    }
    if (full) CHECK(cache->status().compactPublications == 0);
}

TEST_CASE("Frozen macro invocation diagnostics retain header expansion notes and outside guards",
          "[scope-semantic][scope-body-macro-diagnostics]") {
    const bool outside = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "checks.svh", "`define CHECK(T) if(probe(T)) y=1;\n");
    files.write(files.root / "fixed.sv",
                std::string("`include \"checks.svh\"\nmodule stable(input int a,output int y); "
                            "function automatic int probe(input int x); return x; endfunction "
                            "always_comb begin y=0; `CHECK(") +
                    (outside ? "$root.top.mutable_result" : "a") + ") end endmodule\n");
    auto source = [](int version) {
        return fmt::format("module top; int a,y,mutable_result={}; stable u(a,y); endmodule\n",version);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    for (int version : {0,1,2}) {
        auto make = [&](bool native) {
            auto result = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*result,driver->sm,driver->options));
            if (native)
                result->setInstanceBodyReuseHooks({},{});
            result->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(version),driver->sm,"macro-consumer.sv","",driver->options));
            return result;
        };
        auto actual = make(false),native = make(true);
        const auto text = DiagnosticEngine::reportAll(driver->sm,actual->getAllDiagnostics());
        CHECK(text == DiagnosticEngine::reportAll(driver->sm,native->getAllDiagnostics()));
        REQUIRE_FALSE(native->hasIssuedErrors());
        CHECK(text.find("int-bool-conv") != std::string::npos);
        CHECK(text.find("expanded from macro") != std::string::npos);
        const auto& body = actual->getRoot().topInstances.front()->body.find("u")
                               ->as<ast::InstanceSymbol>().body;
        if(version)
            CHECK(actual->isImportedInstanceBody(body) == !outside);
        actual->offerInstanceBodies(actual);
    }
}

TEST_CASE("Closed coverage retains samples bins crosses events and options with native dependencies",
          "[scope-semantic][scope-body-coverage]") {
    const auto mode = GENERATE(std::string("local"), std::string("event"),
                               std::string("bin"), std::string("option"),
                               std::string("sample"), std::string("cross"));
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const auto target = mode == "sample" ? "top.x" : "a";
    files.write(files.root / "fixed.sv",
        std::string("module stable(input logic clk, input int a); ") +
        "class Proxy; covergroup cg(string name) with function sample(int x); "
        "option.name=name; option.per_instance=1; " +
        (mode == "option" ? "option.weight=top.K; " : "option.weight=2; ") +
        "cp: coverpoint x { bins hit={" +
        (mode == "bin" ? "top.K" : "1") + "}; bins trans=(1 => 2); } "
        "other: coverpoint x; cr: cross cp,other { " +
        (mode == "cross" ? "bins select=binsof(cp) intersect {top.K}; "
                          : "bins select=binsof(cp) intersect {1}; ") +
        "} endgroup function new(); cg=new(\"monitor\"); endfunction "
        "function void sample(int x); cg.sample(x); endfunction endclass "
        "Proxy proxy; initial proxy=new(); initial proxy.sample(" + target + "); "
        "covergroup edge_cg @(posedge " + (mode == "event" ? "top.clk" : "clk") +
        "); cp: coverpoint a; endgroup edge_cg edges=new; endmodule\n");
    auto source = [](int version) {
        return fmt::format("module top; localparam int K={}; logic clk; int x; "
                           "stable u(clk,x); endmodule\n", version + 1);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    for (int version : {0, 1, 2}) {
        auto make = [&](bool native) {
            auto result = std::make_shared<ast::Compilation>(driver->options);
            if (native) {
                auto tree = syntax::SyntaxTree::fromFile(
                    (files.root / "fixed.sv").string(), driver->sm, driver->options);
                REQUIRE(tree);
                result->addSyntaxTree(*tree);
            }
            else
                REQUIRE(server::importTrustedUvm(*result, driver->sm, driver->options));
            result->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(version), driver->sm, "coverage-consumer.sv", "", driver->options));
            return result;
        };
        auto actual = make(false), native = make(true);
        const auto actualText = DiagnosticEngine::reportAll(driver->sm, actual->getAllDiagnostics());
        const auto expectedText = DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics());
        INFO(mode);
        INFO(actualText);
        INFO(expectedText);
        CHECK(actualText == expectedText);
        REQUIRE_FALSE(native->hasIssuedErrors());
        const auto& body = actual->getRoot().topInstances.front()->body.find("u")
                               ->as<ast::InstanceSymbol>().body;
        if (version)
            CHECK(actual->isImportedInstanceBody(body) == (mode == "local"));
        actual->offerInstanceBodies(actual);
    }
}

TEST_CASE("Fixed foreign runtime calls audit actual outputs and preserve native constant errors",
          "[scope-semantic][scope-body-foreign-calls]") {
    const auto mode = GENERATE(std::string("local"), std::string("external"), std::string("constant"),
                               std::string("generic-external"));
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "package foreign_api; int enabled=1,count,outside; int queue_values[$]; "
                "virtual class Base; int field; function new(); endfunction "
                "pure virtual function int get_root(); "
                "task wait_modified(input int cycles); #cycles; endtask endclass "
                "class Box#(type T=bit); T item; function new(); endfunction endclass "
                "class Registry#(type T=bit,type K=string); static event modified; "
                "static task wait_modified(input T x, "
                "output T y); process p=process::self(); string state,text; int chars; "
                "state=p.get_randstate(); p.set_randstate(state); text.itoa(42); "
                "text=text.tolower(); chars=text.len(); $swrite(text,\"%0d\",chars); "
                "y=x; ->modified; endtask endclass "
                "import \"DPI-C\" context function int read_value("
                "input string path, output int value); "
                "import \"DPI-C\" function int get_value(input int value); endpackage\n"
                "module stable; int value,status; bit copied; "
                "initial foreign_api::Registry#(bit)::wait_modified(1'b1," +
                    std::string(mode == "generic-external" ? "top.flag" : "copied") + "); "
                "foreign_api::Box#(bit) box,box_copy; "
                "initial foreign_api::Registry#(foreign_api::Box#(bit))::wait_modified(box,box_copy); "
                "class Proxy extends foreign_api::Base; function new(); super.new(); "
                "endfunction virtual function int get_root(); return field; endfunction "
                "endclass Proxy proxy; foreign_api::Base base_view; "
                "initial begin proxy=new(); proxy.field=value; status=proxy.field; "
                "base_view=proxy; status=base_view.get_root(); proxy.wait_modified(1); end "
                "typedef enum {Idle,Busy} state_t; state_t state; string state_name; "
                "initial state_name=state.name(); "
                "initial begin status=foreign_api::enabled; foreign_api::count=status; "
                "foreign_api::queue_values.push_back(status); end " +
                    (mode == "constant" ? std::string("localparam int V=foreign_api::get_value(4); ")
                                        : std::string("initial status=foreign_api::read_value(\"path\",") +
                                              (mode == "external" ? "top.x" : "value") + "); ") +
                    "endmodule\n");
    auto source = [](int version) {
        return fmt::format("module top; bit flag; int x={}; stable u(); {} endmodule\n", version,
                           version % 2 ? "initial $display(foreign_api::outside);" : "");
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    for (int version : {0, 1, 2}) {
        auto make = [&](bool native) {
            auto result = std::make_shared<ast::Compilation>(driver->options);
            const bool imported = !native &&
                                  server::importTrustedUvm(*result, driver->sm, driver->options);
            if (!native && mode != "constant")
                REQUIRE(imported);
            if (!imported) {
                auto fixed = syntax::SyntaxTree::fromFile(
                    (files.root / "fixed.sv").string(), driver->sm, driver->options);
                REQUIRE(fixed);
                result->addSyntaxTree(*fixed);
            }
            result->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(version), driver->sm, "foreign-consumer.sv", "", driver->options));
            return result;
        };
        auto actual = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, actual->getAllDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        CHECK(native->hasIssuedErrors() == (mode == "constant"));
        const auto& body = actual->getRoot().topInstances.front()->body.find("u")
                               ->as<ast::InstanceSymbol>().body;
        if (version)
            CHECK(actual->isImportedInstanceBody(body) == (mode == "local"));
        actual->offerInstanceBodies(actual);
    }
}

TEST_CASE("Imported definition identities retain binds and defparams absent from consumer CST",
          "[scope-semantic][scope-provider-directives]") {
    const bool defparam = GENERATE(false, true);
    const bool externalBinding = GENERATE(false, true);
    const bool localProxy = GENERATE(false, true);
    const bool externalConstructor = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         "--single-unit --threads 1 --top top --top directives"}};
    const std::string fixed =
        "module stable #(parameter int W=4)(input logic[W-1:0] a, output wire[W-1:0] y); "
        "assign y=a; endmodule\n"
        "module monitor(input logic[3:0] a); wire[3:0] probe=a; " +
        (localProxy ? std::string("class ProxyBase; int value; extern virtual function int read(); "
                                 "function new(int n); value=n; endfunction "
                                 "endclass function int ProxyBase::read(); return value; "
                                 "endfunction class Proxy extends ProxyBase; "
                                 "function new(); super.new(") +
                          (externalConstructor ? "top.a" : "4") +
                          "); endfunction endclass Proxy proxy; int sample; "
                          "initial begin proxy=new(); sample=proxy.read(); end "
                    : std::string()) +
        "endmodule\nmodule directives; " +
        std::string(defparam ? "defparam top.u.W=8;"
                              : externalBinding ? "bind stable monitor observe(.a(top.a));"
                                                : "bind stable monitor observe(.a(a));") +
        " endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    auto source = [](int version) {
        return fmt::format("module top; logic[3:0] a; wire[7:0] y; "
                           "stable #(.W(4)) u(a,y); localparam int TAG={}; endmodule\n", version);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    for (int version : {0, 1, 2}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            if (native) {
                auto tree = syntax::SyntaxTree::fromFile(
                    (files.root / "fixed.sv").string(), driver->sm, driver->options);
                REQUIRE(tree);
                compilation->addSyntaxTree(*tree);
            }
            else
                REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            // Deliberately omit provider syntax from imported consumers. The
            // fixed directives exist only in the imported definition identities.
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(version), driver->sm, "directive-consumer.sv", "", driver->options));
            return compilation;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getAllDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        REQUIRE_FALSE(current->hasIssuedErrors());
        const auto tops = current->getRoot().topInstances;
        const auto top = std::ranges::find_if(tops, [](auto instance) { return instance->name == "top"; });
        REQUIRE(top != tops.end());
        const auto& body = (*top)->body.find("u")->as<ast::InstanceSymbol>().body;
        CHECK(body.find("W")->as<ast::ParameterSymbol>().getValue().integer().as<int>() ==
              (defparam ? 8 : 4));
        CHECK(bool(body.find("observe")) == !defparam);
        if (version && !defparam)
            CHECK(current->isImportedInstanceBody(body) ==
                  (!externalBinding && (!localProxy || !externalConstructor)));
        current->offerInstanceBodies(current);
    }
}

TEST_CASE("Automatic body budget counts evicted owners pinned by old consumers",
          "[scope-semantic][scope-body-budget]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "module stable #(parameter bit MODE=0)(input logic a, "
                "output wire y); wire [63:0] q; for(genvar i=0;i<64;i++) begin:g "
                "assign q[i]=a^MODE; end assign y=^q; endmodule\n");
    auto source = [](std::string_view name) {
        return fmt::format("module top(input logic a, output wire y); "
                           "stable #(.MODE({})) {}(.a(a),.y(y)); endmodule\n",
                           name == "v" ? 1 : 0, name);
    };
    files.write(files.root / "consumer.sv", source("u"));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto librarySetting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(librarySetting);
    auto library = librarySetting->library;
    auto newCache = [&](size_t limit) {
        return std::make_shared<server::ScopeBodyCache>(library, limit,
                                                        std::vector<std::string>{"stable"},
                                                        std::vector<std::string>{});
    };
    auto make = [&](const std::shared_ptr<server::ScopeBodyCache>& cache, std::string_view name) {
        auto options = driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto compilation = std::make_shared<ast::Compilation>(options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, options));
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(source(name), driver->sm,
                                                                "budget-consumer.sv", "", options));
        REQUIRE(compilation->getSemanticDiagnostics().empty());
        return compilation;
    };
    auto probe = newCache(512 * 1024 * 1024);
    auto reference = make(probe, "u");
    reference->offerInstanceBodies(reference);
    REQUIRE(probe->status().publications == 1);
    CHECK(probe->status().sourceCapacityChecks > 0);
    const auto oneOwner = probe->status().ownerBytes;
    REQUIRE(oneOwner > 0);
    probe.reset();
    const auto limit = library->semanticBytes + oneOwner + oneOwner / 2;
    auto cache = newCache(limit);
    auto first = make(cache, "u");
    first->offerInstanceBodies(first);
    REQUIRE(cache->status().publications == 1);
    auto pinnedConsumer = make(cache, "u");
    REQUIRE(pinnedConsumer->hasImportedInstanceBodies());
    CHECK(cache->status().hits > 0);
    auto second = make(cache, "v");
    second->offerInstanceBodies(second);
    const auto pinned = cache->status();
    CHECK(pinned.evictions == 1);
    CHECK(pinned.owners == 0);
    CHECK(pinned.pinnedBytes > 0);
    CHECK(pinned.publications == 1);
    CHECK(pinned.declines > 0);
    CHECK(pinned.baseBytes + pinned.ownerBytes + pinned.pinnedBytes <= limit);
    // The old consumer remains valid even after its registry entry is evicted.
    CHECK(pinnedConsumer->getSemanticDiagnostics().empty());
    pinnedConsumer.reset();
    CHECK(cache->status().pinnedBytes == 0);
    auto retry = make(cache, "v");
    retry->offerInstanceBodies(retry);
    CHECK(cache->status().publications == 2);
    CHECK(cache->status().owners == 1);
    auto tiny = newCache(library->semanticBytes + 1);
    auto fallback = make(tiny, "u");
    fallback->offerInstanceBodies(fallback);
    CHECK(tiny->status().declines == 1);
    CHECK(tiny->status().owners == 0);
    CHECK_FALSE(fallback->hasImportedInstanceBodies());
    CHECK(fallback->getSemanticDiagnostics().empty());
}

TEST_CASE("Fixed library navigation uses retained syntax and explicit rebuild accepts overlays",
          "[scope-semantic][scope-navigation]") {
    const bool fullDesign = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable_pkg"}, .maxMiB = 64};
    config.compilationFilelist = "design.f";
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1"}};
    files.write(files.root / "fixed.sv",
                "package stable_pkg; `include \"fixed.svh\"\nendpackage\n");
    const std::string original = "class C; int old_field; endclass\n";
    const std::string changed = "class C; int new_field; endclass\n";
    files.write(files.root / "fixed.svh", original);
    const std::string consumer = "module user_top; stable_pkg::C handle; endmodule\n";
    files.write(files.root / "consumer.sv", consumer);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto create = [&](const server::ServerDriver* previous) {
        if (!fullDesign)
            return server::ServerDriver::createForExplore(indexer, client, config,
                                                          files.root.string(), previous, true,
                                                          true);
        auto buildConfig = config;
        buildConfig.compilationFilelist = std::nullopt;
        return server::ServerDriver::createFromFileLists(indexer, client, buildConfig, {"design.f"},
                                                         files.root.string(), previous, true);
    };
    auto driver = create(nullptr);
    REQUIRE(driver);
    auto setting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    const auto generation = setting->library->generation;
    const auto libraryUri = URI::fromFile(files.root / "fixed.svh");
    const auto consumerUri = URI::fromFile(files.root / "consumer.sv");
    driver->openDocument(libraryUri, original, 1, true);
    driver->openDocument(consumerUri, consumer, 1, true);
    auto libraryAnalysis = driver->getDocument(libraryUri)->getAnalysis();
    CHECK(libraryAnalysis->getCompilation() == setting->library->compilation);
    CHECK(libraryAnalysis->getSyntaxTree() ==
          setting->library->compilation->getSyntaxTrees().front());
    REQUIRE(driver->getDocument(consumerUri)->getAnalysis());
    driver->onDocDidChange(
        {.textDocument = {.version = 2, .uri = libraryUri},
         .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = changed}}});
    CHECK_THROWS_AS(driver->requireFixedScopeQueryCoordinates(libraryUri), lsp::RequestFailed);
    CHECK(driver->getDocument(libraryUri)->getAnalysis()->getCompilation() ==
          setting->library->compilation);
    REQUIRE(driver->getDocument(consumerUri)->getAnalysis());
    if (fullDesign) {
        REQUIRE(driver->comp);
        CHECK_FALSE(driver->comp->getScope("user_top").empty());
    }
    auto rebuilt = create(driver.get());
    REQUIRE(rebuilt);
    auto next = rebuilt->options.get<server::TrustedUvmImport>();
    REQUIRE(next);
    CHECK(next->library->generation != generation);
    auto type = next->library->compilation->getPackage("stable_pkg")->find("C");
    REQUIRE(type);
    CHECK(type->as<ast::ClassType>().find("new_field"));
    CHECK_FALSE(type->as<ast::ClassType>().find("old_field"));
    CHECK(rebuilt->getDocument(libraryUri)->getVersion() == 2);
    REQUIRE(rebuilt->getDocument(consumerUri)->getAnalysis());
}

TEST_CASE("Retained subtree warnings are coalesced against current occurrences",
          "[scope-semantic][scope-body-diagnostics]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
module leaf #(parameter int W=2)(input logic [W-1:0] a, output logic y,
                                 input logic enabled=1'b1);
  always_comb begin
    unique case(a)
      0: y=0;
      1: y=1;
      default: y=0;
    endcase
  end
  if (W==2) begin:g
    wire [3:0] widened=a;
  end
endmodule
module stable #(parameter int W=2)(input logic [W-1:0] a, output wire y);
  leaf #(.W(W)) child(.a(a), .y(y), .enabled());
endmodule
)");
    auto source = [](int width, int count) {
        auto text = std::string("module top; logic [7:0] a; wire y;\n");
        text += fmt::format("stable #(.W({})) u(.a(a[{}:0]), .y(y));\n", width, width - 1);
        for (int i = 0; i < count; ++i)
            text += fmt::format("stable #(.W({})) v{}(.a(a[{}:0]), .y());\n", i % 2 ? 4 : 2, i,
                                i % 2 ? 3 : 1);
        return text + "endmodule\n";
    };
    files.write(files.root / "consumer.sv", source(2, 1));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    auto make = [&](int width, int count, bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(width, count), driver->sm, "warning-consumer.sv", "", driver->options));
        (void)compilation->getSemanticDiagnostics();
        REQUIRE_FALSE(compilation->hasIssuedErrors());
        return compilation;
    };
    const std::vector<std::pair<int, int>> edits{{2, 1}, {2, 3}, {4, 2}, {4, 0}, {2, 0}, {2, 4}};
    for (size_t edit = 0; edit < edits.size(); ++edit) {
        auto [width, count] = edits[edit];
        auto current = make(width, count, false);
        auto native = make(width, count, true);
        const auto& actual = current->getSemanticDiagnostics();
        const auto& expected = native->getSemanticDiagnostics();
        REQUIRE_FALSE(expected.empty());
        REQUIRE(std::ranges::any_of(expected, [](const auto& diagnostic) {
            return !diagnostic.notes.empty();
        }));
        CHECK(DiagnosticEngine::reportAll(driver->sm, actual) ==
              DiagnosticEngine::reportAll(driver->sm, expected));
        // The same raw cache must obey current policy, including formerly
        // disabled diagnostics promoted to errors, without rebuilding its owner.
        for (auto severity : {DiagnosticSeverity::Ignored, DiagnosticSeverity::Warning,
                              DiagnosticSeverity::Error}) {
            auto report = [&](const Diagnostics& diagnostics) {
                DiagnosticEngine engine(driver->sm);
                auto client = std::make_shared<TextDiagnosticClient>();
                engine.addClient(client);
                for (const auto& diagnostic : expected)
                    engine.setSeverity(diagnostic.code, severity);
                engine.issue(diagnostics);
                if (severity == DiagnosticSeverity::Ignored) {
                    CHECK(engine.getNumWarnings() == 0);
                    CHECK(engine.getNumErrors() == 0);
                }
                if (severity == DiagnosticSeverity::Error)
                    CHECK(engine.getNumErrors() > 0);
                return client->getString();
            };
            CHECK(report(actual) == report(expected));
        }
        REQUIRE(actual.size() == expected.size());
        for (size_t i = 0; i < actual.size(); ++i) {
            CHECK(actual[i].code == expected[i].code);
            CHECK(actual[i].coalesceCount == expected[i].coalesceCount);
            CHECK(actual[i].notes.size() == expected[i].notes.size());
        }
        const auto& top = *current->getRoot().topInstances.front();
        auto instance = top.body.find("u");
        REQUIRE(instance);
        if (edit == 1 || edit == 3 || edit >= 4)
            CHECK(current->isImportedInstanceBody(instance->as<ast::InstanceSymbol>().body));
        current->offerInstanceBodies(current);
    }
    REQUIRE(cache->status().hits > 0);
}

TEST_CASE("Local packed nominal types and pure system calls retain current semantics",
          "[scope-semantic][scope-local-types-calls]") {
    const bool unsupportedContext = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    auto fixed = std::string(R"(
module stable #(parameter int W=2)(input logic [W-1:0] a, output wire [W-1:0] y);
  typedef logic [W-1:0] bits_t;
  typedef enum logic [1:0] { IDLE=0, ACTIVE=1 } state_t;
  typedef struct packed { bits_t data; logic tag; } packet_t;
  typedef union packed { packet_t packet; logic [W:0] flat; } cell_t;
  typedef logic unused_alias_t;
  state_t state=ACTIVE;
  cell_t q;
  wire [31:0] shape=$bits(packet_t)+$size(a)+$low(a)+$high(a)+$left(a)+$right(a)+
                         $increment(a)+$dimensions(a)+$unpacked_dimensions(a);
  wire [31:0] count=$countones(a)+$countbits(a,1'b1)+$clog2(W);
  assign q.packet.data=$unsigned($signed(a));
  assign q.packet.tag=$onehot(a)|$onehot0(a)|$isunknown(a)|(a inside {[0:W-1]});
  assign y=(state==ACTIVE) ? q.packet.data + bits_t'(count) : bits_t'(shape);
)");
    if (unsupportedContext)
        fixed += "initial $printtimescale;\n";
    fixed += "endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    auto source = [](int width, bool invalid) {
        return fmt::format(R"(
package other_pkg; typedef enum logic [1:0] {{ BAD=1 }} other_t; endpackage
module top;
  logic [{}:0] a;
  wire [{}:0] y, z;
  stable #(.W({})) u(.a(a), .y(y));
  stable #(.W({})) v(.a(a), .y(z));
  {}
endmodule
)",
                           width - 1, width - 1, width, width,
                           invalid ? "initial u.state=other_pkg::BAD;" : "");
    };
    files.write(files.root / "consumer.sv", source(2, false));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    auto make = [&](int width, bool invalid, bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(width, invalid), driver->sm, "local-type-consumer.sv", "", driver->options));
        (void)compilation->getSemanticDiagnostics();
        CHECK(compilation->hasIssuedErrors() == invalid);
        return compilation;
    };
    std::map<int, const ast::Symbol*> identities;
    const std::vector<int> widths{2, 4, 4, 2, 2, 2};
    for (size_t edit = 0; edit < widths.size(); ++edit) {
        const bool invalid = edit == 4;
        auto current = make(widths[edit], invalid, false);
        auto native = make(widths[edit], invalid, true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        const auto& top = *current->getRoot().topInstances.front();
        const auto& nativeTop = *native->getRoot().topInstances.front();
        const auto& body = top.body.find("u")->as<ast::InstanceSymbol>().body;
        const auto& sibling = top.body.find("v")->as<ast::InstanceSymbol>().body;
        auto q = body.find("q");
        REQUIRE(q);
        CHECK(q->as<ast::ValueSymbol>().getType().getBitWidth() == unsigned(widths[edit] + 1));
        const auto& type = body.find("state")->as<ast::ValueSymbol>().getType();
        const auto& siblingType = sibling.find("state")->as<ast::ValueSymbol>().getType();
        const auto& nativeType = nativeTop.body.find("u")
                                     ->as<ast::InstanceSymbol>()
                                     .body.find("state")
                                     ->as<ast::ValueSymbol>()
                                     .getType();
        const auto& nativeSiblingType = nativeTop.body.find("v")
                                            ->as<ast::InstanceSymbol>()
                                            .body.find("state")
                                            ->as<ast::ValueSymbol>()
                                            .getType();
        CHECK(type.isMatching(siblingType) == nativeType.isMatching(nativeSiblingType));
        if (!unsupportedContext && edit >= 2) {
            REQUIRE(current->isImportedInstanceBody(body));
            auto [it, inserted] = identities.emplace(widths[edit], q);
            CHECK(it->second == q);
        }
        if (unsupportedContext)
            CHECK_FALSE(current->isImportedInstanceBody(body));
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                   analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualAnalysis(options), nativeAnalysis(options);
        current->freeze();
        actualAnalysis.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeAnalysis.analyze(*native);
        native->unfreeze();
        const auto expected = DiagnosticEngine::reportAll(driver->sm,
                                                          nativeAnalysis.getDiagnostics());
        CHECK(DiagnosticEngine::reportAll(driver->sm, actualAnalysis.getDiagnostics()) == expected);
        REQUIRE(expected.find("unused_alias_t") != std::string::npos);
        if (!invalid)
            current->offerInstanceBodies(current);
    }
    CHECK((cache->status().hits > 0) == !unsupportedContext);
}

TEST_CASE("Local type dimensions cannot capture mutable package constants",
          "[scope-semantic][scope-local-type-dependencies]") {
    const bool fixedPackage = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    auto package = [](int width) {
        return fmt::format("package dims; localparam int WIDTH={}; endpackage\n", width);
    };
    files.write(files.root / "fixed.sv", (fixedPackage ? package(3) : "") + R"(
module stable(input logic [7:0] a, output wire y);
  typedef logic [dims::WIDTH-1:0] bits_t;
  bits_t q;
  assign q=a;
  assign y=q[0];
endmodule
)");
    auto source = [&](int width) {
        return (fixedPackage ? "" : package(width)) +
               "module top; logic [7:0] a; wire y; stable u(.a(a), .y(y)); endmodule\n";
    };
    files.write(files.root / "consumer.sv", source(3));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int width : {3, 5, 3, 5}) {
        auto make = [&](bool native) {
            auto c = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*c, driver->sm, driver->options));
            if (native)
                c->setInstanceBodyReuseHooks({}, {});
            c->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(width), driver->sm, "dimension-consumer.sv", "", driver->options));
            (void)c->getSemanticDiagnostics();
            REQUIRE_FALSE(c->hasIssuedErrors());
            return c;
        };
        auto current = make(false), native = make(true);
        auto& body =
            current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        CHECK(body.find("q")->as<ast::ValueSymbol>().getType().getBitWidth() ==
              unsigned(fixedPackage ? 3 : width));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        if (!fixedPackage)
            CHECK_FALSE(current->isImportedInstanceBody(body));
        current->offerInstanceBodies(current);
    }
    CHECK((cache->status().hits > 0) == fixedPackage);
}

TEST_CASE("Frozen subtree reference profiles exclude mutable caller reads and writes",
          "[scope-semantic][scope-reference-origins]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
module leaf(input logic a, output wire y); assign y=a; endmodule
module stable(input logic a, output wire y);
  wire unused_inside=a;
  logic orphan;
  wire used=orphan;
  leaf child(.a(a|used), .y(y));
endmodule
)");
    auto source = [](bool outside) {
        return std::string("module top; logic a; wire y; stable u(.a(a), .y(y));\n") +
               (outside ? "initial begin $display(u.unused_inside); u.orphan=1'b1; end\n" : "") +
               "endmodule\n";
    };
    files.write(files.root / "consumer.sv", source(true));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    auto make = [&](bool outside, bool native) {
        auto c = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*c, driver->sm, driver->options));
        if (native)
            c->setInstanceBodyReuseHooks({}, {});
        c->addSyntaxTree(syntax::SyntaxTree::fromText(source(outside), driver->sm,
                                                      "origin-consumer.sv", "", driver->options));
        REQUIRE(c->getSemanticDiagnostics().empty());
        return c;
    };
    for (bool outside : {true, false, true, false}) {
        auto current = make(outside, false), native = make(outside, true);
        auto& body =
            current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        auto& nativeBody =
            native->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        // Publication must work even when the initial producer has external
        // hierarchical accesses; later edits must retain the complete parent.
        REQUIRE(current->isImportedInstanceBody(body));
        for (const auto& name : {"unused_inside", "orphan", "a", "y"}) {
            auto value = body.find(name), expected = nativeBody.find(name);
            REQUIRE(value);
            REQUIRE(expected);
            CHECK(current->isReferenced(*value->getSyntax()) ==
                  native->isReferenced(*expected->getSyntax()));
        }
        CHECK(current->isReferenced(*body.find("unused_inside")->getSyntax()).first == outside);
        auto orphan = current->isReferenced(*body.find("orphan")->getSyntax());
        CHECK(orphan.first);
        CHECK(orphan.second == outside);
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                   analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualAnalysis(options), nativeAnalysis(options);
        current->freeze();
        actualAnalysis.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeAnalysis.analyze(*native);
        native->unfreeze();
        const auto actual = DiagnosticEngine::reportAll(driver->sm,
                                                        actualAnalysis.getDiagnostics());
        const auto expected = DiagnosticEngine::reportAll(driver->sm,
                                                          nativeAnalysis.getDiagnostics());
        CHECK(actual == expected);
        if (!outside) {
            REQUIRE(expected.find("unused_inside") != std::string::npos);
            REQUIRE(expected.find("orphan") != std::string::npos);
            REQUIRE(expected.find("unassigned-variable") != std::string::npos);
        }
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().publications == 1);
}

TEST_CASE("Module lexical completion respects native compilation-unit import lookup positions",
          "[scope-semantic][scope-completion-import-order]") {
    struct CompletionProbe : server::completions::MemberCompletionQuery {
        using MemberCompletionQuery::addCompletions;
    };
    SourceManager sources;
    ast::Compilation compilation;
    compilation.addSyntaxTree(syntax::SyntaxTree::fromText(R"(
package early_pkg; localparam int Early=1; endpackage
package late_pkg; localparam int Late=2; localparam int ExplicitLate=3; endpackage
import early_pkg::*;
module before_import; logic marker; endmodule
localparam int BetweenDeclarations=0;
import late_pkg::*;
import late_pkg::ExplicitLate;
module after_import; logic marker; endmodule
)",
                                                           sources));
    REQUIRE(compilation.getSemanticDiagnostics().empty());
    for (const auto* instance : compilation.getRoot().topInstances) {
        std::vector<lsp::CompletionItem> items;
        CompletionProbe::addCompletions(items, &instance->body,
                                        server::CompletionContextKind::Expression, &instance->body,
                                        "file:///import-order.sv");
        auto has = [&](std::string_view label) {
            return std::ranges::any_of(items,
                                       [&](const auto& item) { return item.label == label; });
        };
        CHECK(has("Early"));
        CHECK(has("Late") == (instance->name == "after_import"));
        CHECK(has("ExplicitLate") == (instance->name == "after_import"));
    }
}

TEST_CASE("Independent compact owners preserve disjoint generated paths and enum variants",
          "[scope-semantic][scope-body-compact-branches]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.dut"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
package stable_types;
  typedef enum logic [1:0] {Zero=0, One=1} mode_t;
endpackage
module stable #(parameter int W=4, parameter stable_types::mode_t MODE=stable_types::Zero)
  (input wire [W-1:0] a, output wire [W-1:0] y);
  wire [W-1:0] value = a ^ (MODE == stable_types::One ? '1 : '0);
  logic unused_inside;
  always_comb unused_inside = a[0];
  assign y = value;
endmodule
module parent #(parameter int W=4, parameter type T=logic)
  (input wire [W-1:0] a, output wire [2*W-1:0] y);
  for (genvar i=-1; i<=1; i+=2) begin: g
    if (1) begin: inner
      stable #(.W(W), .MODE(i<0 ? stable_types::Zero : stable_types::One))
        u(.a(a), .y(y[((i+1)/2)*W +: W]));
    end
  end
endmodule
)");
    auto source = [](int width) {
        return fmt::format("module top(input wire [{}:0] a, output wire [{}:0] y); "
                           "parent #(.W({})) dut(.*); endmodule\n",
                           width - 1, 2 * width - 1, width);
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    auto cache = std::make_shared<server::ScopeBodyCache>(library, 64 * 1024 * 1024,
                                                          std::vector<std::string>{"stable"},
                                                          std::vector<std::string>{});
    auto make = [&](int width, bool native) {
        auto options = driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto compilation = std::make_shared<ast::Compilation>(options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(
            syntax::SyntaxTree::fromText(source(width), driver->sm, "branch-user.sv", "", options));
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        REQUIRE_FALSE(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
        return compilation;
    };
    auto first = make(4, false);
    std::weak_ptr<syntax::SyntaxTree> oldSyntax = first->getSyntaxTrees().front();
    first->offerInstanceBodies(first);
    REQUIRE(cache->status().publications == 2);
    REQUIRE(cache->status().compactPublications == 2);
    first.reset();
    CHECK(oldSyntax.expired());
    for (int width : {4, 8, 4}) {
        auto current = make(width, false);
        auto native = make(width, true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions analysisOptions{.flags = analysis::AnalysisFlags::CheckUnused |
                                                           analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager currentManager(analysisOptions), nativeManager(analysisOptions);
        current->freeze();
        currentManager.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeManager.analyze(*native);
        native->unfreeze();
        const auto expected = DiagnosticEngine::reportAll(driver->sm,
                                                          nativeManager.getDiagnostics());
        REQUIRE(expected.find("unused_inside") != std::string::npos);
        CHECK(DiagnosticEngine::reportAll(driver->sm, currentManager.getDiagnostics()) == expected);
        auto& parent = current->getRoot()
                           .topInstances.front()
                           ->body.find("dut")
                           ->as<ast::InstanceSymbol>()
                           .body;
        const auto& entries = parent.find("g")->as<ast::GenerateBlockArraySymbol>().entries;
        REQUIRE(entries.size() == 2);
        for (const auto* entry : entries) {
            auto& child = entry->find("inner")
                              ->as<ast::GenerateBlockSymbol>()
                              .find("u")
                              ->as<ast::InstanceSymbol>()
                              .body;
            CHECK(child.find("value")->as<ast::ValueSymbol>().getType().getBitWidth() ==
                  unsigned(width));
            CHECK(current->isImportedInstanceBody(child) == (width == 4));
        }
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().publications == 4);
    CHECK(cache->status().compactPublications == 4);
}

TEST_CASE("Compact body owners release mutable syntax and preserve nested resolved variants",
          "[scope-semantic][scope-body-compact]") {
    const bool arrayAncestor = GENERATE(false, true);
    const auto cliOptions = GENERATE("", " -GTOP_UNUSED=1",
                                     " --top zz_full_context -GTOP_UNUSED=1");
    const bool multipleTops = std::string_view(cliOptions).starts_with(" --top ");
    const bool compact = !arrayAncestor && !multipleTops;
    CAPTURE(arrayAncestor, cliOptions);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{arrayAncestor ? "top.wrap[0].u" : "top.wrap.u"},
        .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --top top") + cliOptions}};
    files.write(files.root / "fixed.sv", R"(
module stable #(parameter int W=4, parameter N=2,
                parameter logic [7:0] MASK=0, parameter signed [39:0] BIAS=-1)
  (input wire [W-1:0] a, output wire [W-1:0] y);
  wire [W-1:0] value = a ^ MASK[W-1:0];
  logic unused_inside;
  always_comb unused_inside = a[0];
  assign y = value + N + BIAS;
endmodule
)");
    auto source = [&](int width) {
        return fmt::format(
            "module wrapper #(parameter int W=4)(input wire [W-1:0] a, output wire [W-1:0] y); "
            "stable #(.W(W),.N(4'hf),.MASK(8'b10xz0110),.BIAS(-40'sd3)) u(.a(a),.y(y)); "
            "endmodule\nmodule top #(parameter TOP_UNUSED=0)(input wire [{}:0] a, output wire "
            "[{}:0] y); "
            "wrapper #(.W({})) wrap{}(.a(a),.y(y)); endmodule\n",
            width - 1, width - 1, width, arrayAncestor ? "[0:0]" : "") +
               (multipleTops ? "module zz_full_context; endmodule\n" : "");
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    auto cache = std::make_shared<server::ScopeBodyCache>(library, 64 * 1024 * 1024,
                                                          std::vector<std::string>{"stable"},
                                                          std::vector<std::string>{});
    auto make = [&](int width, bool native) {
        auto options = driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto compilation = std::make_shared<ast::Compilation>(options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(source(width), driver->sm,
                                                                "compact-user.sv", "", options));
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        REQUIRE_FALSE(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
        return compilation;
    };
    auto first = make(4, false);
    std::weak_ptr<syntax::SyntaxTree> oldSyntax = first->getSyntaxTrees().front();
    first->offerInstanceBodies(first);
    REQUIRE(cache->status().publications == 1);
    CHECK(cache->status().compactPublications == (compact ? 1 : 0));
    first.reset();
    // Unsupported array / CLI contexts retain the ordinary independent syntax.
    CHECK(oldSyntax.expired() == compact);
    for (const int width : {4, 8, 4}) {
        auto current = make(width, false);
        auto native = make(width, true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions analysisOptions{.flags = analysis::AnalysisFlags::CheckUnused |
                                                           analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager currentManager(analysisOptions), nativeManager(analysisOptions);
        current->freeze();
        currentManager.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeManager.analyze(*native);
        native->unfreeze();
        const auto expected = DiagnosticEngine::reportAll(driver->sm,
                                                          nativeManager.getDiagnostics());
        REQUIRE(expected.find("unused_inside") != std::string::npos);
        CHECK(DiagnosticEngine::reportAll(driver->sm, currentManager.getDiagnostics()) == expected);
        auto& top = current->getRoot().topInstances.front()->body;
        auto instance = top.find("wrap");
        REQUIRE(instance);
        if (arrayAncestor)
            instance = instance->as<ast::InstanceArraySymbol>().elements.front();
        auto& body =
            instance->as<ast::InstanceSymbol>().body.find("u")->as<ast::InstanceSymbol>().body;
        CHECK(body.find("value")->as<ast::ValueSymbol>().getType().getBitWidth() ==
              unsigned(width));
        if (width == 4)
            CHECK(current->isImportedInstanceBody(body));
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().publications == 2);
    CHECK(cache->status().compactPublications == (compact ? 2 : 0));
}

TEST_CASE(
    "Package dependency closure excludes local class shadows and permits unrelated root edits",
    "[scope-semantic][scope-package-closure]") {
    const bool lateDependency = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    auto unrelated = [](int value, bool error) {
        return fmt::format("package Shadow; {} endpackage\n"
                           "package mutable; localparam int WIDTH={}; endpackage\n",
                           error ? "missing_type broken;" : "int repaired;", value);
    };
    files.write(files.root / "unrelated.sv", unrelated(4, true));
    files.write(files.root / "deps.sv", R"(
package leaf; typedef enum logic [1:0] {Ready=1, Busy=2} state_t; endpackage
package middle; import leaf::*; typedef state_t state_alias_t; endpackage
)");
    files.write(files.root / "stable.sv", R"(
package stable;
  import middle::*;
  typedef state_alias_t state_t;
  class Shadow; localparam int VALUE=7; endclass
  localparam int N=Shadow::VALUE;
endpackage
)");
    files.write(files.root / "consumer.sv",
                "module top; stable::state_t state; "
                "localparam int V=mutable::WIDTH+stable::N; endmodule\n");
    files.write(files.root / "design.f", lateDependency
                                             ? "unrelated.sv\nstable.sv\ndeps.sv\nconsumer.sv\n"
                                             : "unrelated.sv\ndeps.sv\nstable.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    REQUIRE(driver->options.get<server::TrustedUvmImport>());
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    REQUIRE(library);
    CHECK(std::set<std::string>(library->packages.begin(), library->packages.end()) ==
          std::set<std::string>{"leaf", "middle", "stable"});
    CHECK(library->definitions.empty());
    CHECK(library->files.size() == 2);
    CHECK_FALSE(library->files.contains((files.root / "unrelated.sv").generic_string()));
    auto enumType = &library->compilation->getPackage("leaf")
                         ->find("state_t")
                         ->as<ast::Type>()
                         .getCanonicalType();
    const auto generation = library->generation;
    const auto astBytes = library->compilation->getTotalBytesAllocated();
    auto uri = URI::fromFile(files.root / "unrelated.sv");
    driver->openDocument(uri, unrelated(4, true), 1, true);
    auto check = [&](server::ServerDriver& actual, int value, bool error) {
        const auto& instances = actual.comp->getInstancesOfModule("top");
        REQUIRE(instances.size() == 1);
        auto& body = instances.front()->body;
        CHECK(body.find("V")->as<ast::ParameterSymbol>().getValue().integer().as<int>() ==
              value + 7);
        CHECK(&body.find("state")->as<ast::ValueSymbol>().getType().getCanonicalType() == enumType);
        Config nativeConfig = config;
        nativeConfig.experimentalScopeSemanticCache = false;
        Indexer nativeIndexer;
        ClientHarness nativeClient;
        auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                                nativeConfig, {"design.f"},
                                                                files.root.string(), nullptr, true);
        REQUIRE(native);
        native->openDocument(uri, unrelated(value, error), 1, true);
        auto& nativeCompilation =
            native->comp->getInstancesOfModule("top").front()->body.getCompilation();
        CHECK(DiagnosticEngine::reportAll(actual.sm,
                                          body.getCompilation().getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(native->sm, nativeCompilation.getSemanticDiagnostics()));
        CHECK(actual.options.get<server::TrustedUvmImport>()->library == library);
        CHECK(library->generation == generation);
        CHECK(library->compilation->getTotalBytesAllocated() == astBytes);
    };
    check(*driver, 4, true);
    for (int edit = 1; edit < 4; ++edit) {
        const auto text = unrelated(edit == 1 ? 8 : 4, edit == 2);
        driver->onDocDidChange(
            {.textDocument = {.version = edit + 1, .uri = uri},
             .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text}}});
        check(*driver, edit == 1 ? 8 : 4, edit == 2);
    }
    CHECK(rfl::json::write(driver->scopeLibraryStatus()).find("\"syntaxResumes\":0") !=
          std::string::npos);
    driver->preserveTrustedUvmForRetirement();
    auto replacement = server::ServerDriver::createFromFileLists(indexer, client, config,
                                                                 {"design.f"}, files.root.string(),
                                                                 driver.get(), true);
    REQUIRE(replacement);
    check(*replacement, 4, false);
    const auto depsUri = URI::fromFile(files.root / "deps.sv");
    std::ifstream depsInput(files.root / "deps.sv");
    std::string depsText((std::istreambuf_iterator<char>(depsInput)), {});
    replacement->openDocument(depsUri, depsText, 1, false);
    depsText.replace(depsText.find("logic [1:0]"), std::string_view("logic [1:0]").size(),
                     "logic [2:0]");
    replacement->onDocDidChange(
        {.textDocument = {.version = 2, .uri = depsUri},
         .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = depsText}}});
    check(*replacement, 4, false);
    CHECK_THROWS_AS(replacement->requireFixedScopeQueryCoordinates(depsUri),
                    lsp::RequestFailed);
    replacement->preserveTrustedUvmForRetirement(false);
    auto rebuilt = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                             files.root.string(), replacement.get(),
                                                             true);
    REQUIRE(rebuilt);
    auto next = rebuilt->options.get<server::TrustedUvmImport>()->library;
    CHECK(next->generation != generation);
    auto& nextBody = rebuilt->comp->getInstancesOfModule("top").front()->body;
    CHECK(nextBody.find("state")->as<ast::ValueSymbol>().getType().getBitWidth() == 3);
    CHECK(nextBody.find("V")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 11);
    CHECK(enumType->getBitWidth() == 2);
}

TEST_CASE("Package closure observes qualified dependencies in uninstantiated generic classes",
          "[scope-semantic][scope-package-closure]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "unrelated.sv",
                "package unrelated; missing_type broken; endpackage\n");
    files.write(files.root / "leaf.sv",
                "package leaf; typedef enum {Ready, Busy} state_t; endpackage\n");
    files.write(files.root / "stable.sv", "package stable; class Deferred #(type T); "
                                          "leaf::state_t state; endclass endpackage\n");
    files.write(files.root / "consumer.sv",
                "module top; stable::Deferred#(int) handle; endmodule\n");
    files.write(files.root / "design.f", "unrelated.sv\nleaf.sv\nstable.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    REQUIRE(driver->options.get<server::TrustedUvmImport>());
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    CHECK(library->packages == std::vector<std::string>{"leaf", "stable"});
    CHECK_FALSE(library->files.contains((files.root / "unrelated.sv").generic_string()));
    auto& body = driver->comp->getInstancesOfModule("top").front()->body;
    auto& type = body.find("handle")->as<ast::ValueSymbol>().getType().getCanonicalType();
    auto field = type.as<ast::ClassType>().find("state");
    REQUIRE(field);
    CHECK(&field->as<ast::ValueSymbol>().getType().getCanonicalType() ==
          &library->compilation->getPackage("leaf")
               ->find("state_t")
               ->as<ast::Type>()
               .getCanonicalType());
}

TEST_CASE("Independent package reference analyses preserve header and macro declaration provenance",
          "[scope-semantic][scope-package-references]") {
    const bool cached = GENERATE(false, true);
    const bool macro = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = cached;
    config.frozenSources =
        Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"A", "B"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "body.svh",
                macro ? "`define FIELD(name) int name;\nclass Item; `FIELD(state) endclass\n"
                      : "class Item; int state; endclass\n");
    files.write(files.root / "provider.sv", "package A;\n`include \"body.svh\"\nendpackage\n"
                                            "package B;\n`include \"body.svh\"\nendpackage\n");
    const std::string consumer = "module top; A::Item a; B::Item b; initial begin "
                                 "if(a!=null) $display(a.state); if(b!=null) $display(b.state); "
                                 "end endmodule\n";
    files.write(files.root / "consumer.sv", consumer);
    files.write(files.root / "design.f", "provider.sv\nconsumer.sv\n");
    Indexer indexer;
    indexer.setNumThreads(1);
    indexer.startIndexing({}, files.root.string());
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto consumerUri = URI::fromFile(files.root / "consumer.sv");
    const auto headerUri = URI::fromFile(files.root / "body.svh");
    driver->openDocument(consumerUri, consumer, 1, true);
    const auto header =
        macro ? std::string("`define FIELD(name) int name;\nclass Item; `FIELD(state) endclass\n")
              : std::string("class Item; int state; endclass\n");
    driver->openDocument(headerUri, header, 1, false);
    auto offset = header.find("state");
    const auto prefix = std::string_view(header).substr(0, offset);
    lsp::Position position{.line = uint32_t(std::ranges::count(prefix, '\n')),
                           .character = uint32_t(prefix.size() -
                                                 (prefix.rfind('\n') == std::string_view::npos
                                                      ? 0
                                                      : prefix.rfind('\n') + 1))};
    const auto refs = driver->getDocReferences(headerUri, position, true);
    REQUIRE(refs);
    INFO(rfl::json::write(*refs));
    auto a = consumer.find("a.state") + 2, b = consumer.find("b.state") + 2;
    CHECK(std::ranges::any_of(*refs, [&](const auto& r) {
        return r.uri == consumerUri && r.range.start.character == a;
    }));
    CHECK_FALSE(std::ranges::any_of(*refs, [&](const auto& r) {
        return r.uri == consumerUri && r.range.start.character == b;
    }));
}

TEST_CASE("Body type parameters preserve fixed nominal identity and resolved builtin variants",
          "[scope-semantic][scope-body-type-parameters]") {
    const bool useDefault = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
package stable_types;
  typedef struct packed { logic [3:0] value; } packet_t;
  typedef struct packed { logic [3:0] value; } other_t;
  typedef enum logic [3:0] {Zero=0, One=1} mode_t;
  typedef logic [3:0] nibble_t;
endpackage
module stable #(parameter type T=stable_types::packet_t, parameter type U=T,
                parameter int N=$bits(U))
  (input T a, output var T y);
  U q;
  assign q = a;
  assign y = q;
  localparam int UNUSED=$bits(T);
  localparam U ZERO=U'('0);
endmodule
)");
    auto source = [&](std::string_view type, int edit) {
        return fmt::format(R"(
// edit {}
module top;
  localparam int WIDTH=4;
  typedef logic [WIDTH-1:0] mutable_alias_t;
  {} a;
  {} y;
  stable {} u(.a(a), .y(y));
endmodule
)",
                           edit, type, type, useDefault ? "" : fmt::format("#(.T({}))", type));
    };
    files.write(files.root / "consumer.sv", source("stable_types::packet_t", 0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    std::vector<std::string> types = useDefault ? std::vector<std::string>{"stable_types::packet_t",
                                                                           "stable_types::packet_t"}
                                                : std::vector<std::string>{"stable_types::packet_t",
                                                                           "stable_types::other_t",
                                                                           "stable_types::mode_t",
                                                                           "logic [WIDTH-1:0]",
                                                                           "logic signed [3:0]",
                                                                           "bit [3:0]",
                                                                           "logic [0:3]",
                                                                           "logic [7:0]",
                                                                           "mutable_alias_t",
                                                                           "stable_types::packet_t",
                                                                           "logic [WIDTH-1:0]",
                                                                           "reg [3:0]",
                                                                           "logic [3:0]",
                                                                           "stable_types::nibble_t",
                                                                           "logic [3:0]"};
    std::map<std::string, const ast::Symbol*> identities;
    for (size_t edit = 0; edit < types.size(); ++edit) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(
                syntax::SyntaxTree::fromText(source(types[edit], int(edit)), driver->sm,
                                             "type-argument-user.sv", "", driver->options));
            INFO(DiagnosticEngine::reportAll(driver->sm, compilation->getSemanticDiagnostics()));
            REQUIRE_FALSE(
                std::ranges::any_of(compilation->getSemanticDiagnostics(),
                                    [](const auto& diagnostic) { return diagnostic.isError(); }));
            return compilation;
        };
        auto current = make(false);
        auto native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        auto bodyOf = [](auto& compilation) -> const ast::InstanceBodySymbol& {
            return compilation.getRoot()
                .topInstances.front()
                ->body.find("u")
                ->template as<ast::InstanceSymbol>()
                .body;
        };
        const auto& body = bodyOf(*current);
        const auto& type = body.find("q")->as<ast::ValueSymbol>().getType();
        const auto& expectedType = bodyOf(*native).find("q")->as<ast::ValueSymbol>().getType();
        CHECK(type.isMatching(expectedType));
        CHECK(body.find("T")->as<ast::TypeParameterSymbol>().targetType.getType().toString() ==
              bodyOf(*native)
                  .find("T")
                  ->as<ast::TypeParameterSymbol>()
                  .targetType.getType()
                  .toString());
        const bool mutableAlias = types[edit] == "mutable_alias_t";
        CHECK_FALSE((mutableAlias && current->isImportedInstanceBody(body)));
        if (edit == 0 || edit == 9 || edit == 10 || (useDefault && edit == 1))
            CHECK(current->isImportedInstanceBody(body));
        if (current->isImportedInstanceBody(body)) {
            auto [it, inserted] = identities.emplace(types[edit], body.find("q"));
            CHECK(it->second == body.find("q"));
        }
        analysis::AnalysisOptions analysisOptions{.flags = analysis::AnalysisFlags::CheckUnused |
                                                           analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualAnalysis(analysisOptions), nativeAnalysis(analysisOptions);
        current->freeze();
        actualAnalysis.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeAnalysis.analyze(*native);
        native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, actualAnalysis.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nativeAnalysis.getDiagnostics()));
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().publications > 0);
}

TEST_CASE("Type argument defaults audit mutable dependencies and preserve native errors",
          "[scope-semantic][scope-body-type-dependencies]") {
    const auto defaultType = GENERATE(std::string("consumer_types::data_t"),
                                      std::string("struct packed { logic [3:0] data; }"),
                                      std::string("type(q)"));
    const bool overridden = GENERATE(false, true);
    const bool invalid = !overridden && defaultType == "type(q)";
    const bool reusable = defaultType.starts_with("struct");
    INFO(defaultType);
    INFO(overridden);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", fmt::format(R"(
module stable #(parameter type T={})(output wire y);
  logic [3:0] q;
  T value;
  assign y=q[0] ^ value[0];
endmodule
)",
                                                     defaultType));
    auto source = [&](int width) {
        return fmt::format("package consumer_types; typedef logic [{}:0] data_t; endpackage\n"
                           "module top; wire y; stable {} u(.y(y)); endmodule\n",
                           width - 1, overridden ? "#(.T(logic [3:0]))" : "");
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int width : {4, 8, 4}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(width), driver->sm, "type-default-user.sv", "", driver->options));
            INFO(DiagnosticEngine::reportAll(driver->sm, compilation->getSemanticDiagnostics()));
            CHECK(std::ranges::any_of(compilation->getSemanticDiagnostics(),
                                      [](const auto& diagnostic) {
                                          return diagnostic.isError();
                                      }) == invalid);
            return compilation;
        };
        auto current = make(false);
        auto native = make(true);
        const auto& body =
            current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        CHECK(current->isImportedInstanceBody(body) == reusable);
        if (!invalid)
            CHECK(body.find("value")->as<ast::ValueSymbol>().getType().getBitWidth() ==
                  unsigned(!overridden && defaultType == "consumer_types::data_t" ? width : 4));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        current->offerInstanceBodies(current);
        CHECK(cache->status().publications == (reusable ? 1 : 0));
    }
}

TEST_CASE(
    "Local nominal defaults preserve declaration origin and instance identity across variants",
    "[scope-semantic][scope-body-local-nominal]") {
    const bool nested = GENERATE(false, true);
    CAPTURE(nested);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    std::string fixed = R"(
module stable #(parameter int W=4,
  parameter type T=struct packed { logic [W-1:0] payload; },
  parameter type V=struct packed { logic [W-1:0] payload; },
  parameter type U=T,
  parameter type E=enum logic [1:0] {Idle=0, Busy=1},
  parameter U MASK=U'('0))
  (input logic [W-1:0] a, output wire [W-1:0] y);
  U q;
  V twin;
  E state=Idle;
  localparam int N=$bits(U);
  assign q=a ^ MASK;
  assign twin=a;
  assign y=q.payload ^ twin.payload ^ (state==Busy ? '1 : '0);
endmodule
)";
    if (nested) {
        const std::string direct = "parameter type V=struct packed { logic [W-1:0] payload; }";
        const auto offset = fixed.find(direct);
        REQUIRE(offset != std::string::npos);
        fixed.replace(offset, direct.size(), "parameter type V=struct packed { T payload; }");
        const auto member = fixed.find("  U q;");
        REQUIRE(member != std::string::npos);
        fixed.insert(member, "  localparam type LOCAL=struct packed { T item; };\n");
    }
    files.write(files.root / "fixed.sv", fixed);
    auto source = [](int width) {
        return fmt::format("module top; localparam int WIDTH={}; logic [WIDTH-1:0] a; "
                           "wire [WIDTH-1:0] y, z; stable #(.W(WIDTH)) u(.a(a),.y(y)); "
                           "stable #(.W(WIDTH)) other(.a(a),.y(z)); endmodule\n",
                           width);
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    auto body = [](auto& comp, std::string_view name) -> const ast::InstanceBodySymbol& {
        return comp.getRoot()
            .topInstances.front()
            ->body.find(name)
            ->template as<ast::InstanceSymbol>()
            .body;
    };
    std::map<std::pair<int, std::string>, const ast::Symbol*> identities;
    for (int width : {4, 8, 8, 4}) {
        auto make = [&](bool native) {
            auto comp = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*comp, driver->sm, driver->options));
            if (native)
                comp->setInstanceBodyReuseHooks({}, {});
            comp->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(width), driver->sm, "local-nominal-user.sv", "", driver->options));
            INFO(DiagnosticEngine::reportAll(driver->sm, comp->getSemanticDiagnostics()));
            REQUIRE_FALSE(std::ranges::any_of(comp->getSemanticDiagnostics(),
                                              [](const auto& d) { return d.isError(); }));
            return comp;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        for (const auto name : {"u", "other"}) {
            const auto& actual = body(*current, name);
            const auto& expected = body(*native, name);
            const auto& at = actual.find("q")->as<ast::ValueSymbol>().getType();
            const auto& et = expected.find("q")->as<ast::ValueSymbol>().getType();
            CHECK(at.getBitWidth() == unsigned(width));
            CHECK(at.isMatching(actual.find("twin")->as<ast::ValueSymbol>().getType()) ==
                  et.isMatching(expected.find("twin")->as<ast::ValueSymbol>().getType()));
            CHECK_FALSE(at.isMatching(actual.find("twin")->as<ast::ValueSymbol>().getType()));
            if (current->isImportedInstanceBody(actual)) {
                auto [it, inserted] = identities.emplace(std::pair{width, std::string(name)},
                                                         actual.find("q"));
                CHECK(it->second == actual.find("q"));
            }
        }
        CHECK(
            body(*current, "u")
                .find("q")
                ->as<ast::ValueSymbol>()
                .getType()
                .isMatching(body(*current, "other").find("q")->as<ast::ValueSymbol>().getType()) ==
            body(*native, "u")
                .find("q")
                ->as<ast::ValueSymbol>()
                .getType()
                .isMatching(body(*native, "other").find("q")->as<ast::ValueSymbol>().getType()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze();
        am.analyze(*current);
        current->unfreeze();
        native->freeze();
        nm.analyze(*native);
        native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        current->offerInstanceBodies(current);
    }
    // One original model plus two distinct later parameter contexts.
    CHECK(cache->status().publications == 3);
    CHECK(cache->status().compactPublications == 2);
    CHECK(identities.size() >= 2);
}

TEST_CASE("Fixed array parameter overrides match deep values across independent body owners",
          "[scope-semantic][scope-body-array-parameters]") {
    const bool nested = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "package policy; typedef logic[3:0] word_t; endpackage\n"
                "module stable #(parameter policy::word_t P[1:0]" +
                    std::string(nested ? "[0:1]" : "") + "=" +
                    (nested ? "'{'{4'b0,4'b1},'{4'b10,4'b11}}"
                            : "'{4'b0,4'b1}") +
                    ")(output wire[3:0] y); assign y=" +
                    (nested ? "P[0][1]" : "P[0]") + "; endmodule\n");
    auto source = [&](int variant) {
        const std::string element = variant == 0 ? "4'b0011"
                                    : variant == 1 ? "4'b0101" : "4'bxz01";
        const auto pattern = nested ? "'{'{4'b0,4'b1},'{4'b10," + element + "}}"
                                    : "'{4'b0," + element + "}";
        return "module top; wire[3:0] y; stable #(.P(" + pattern + ")) u(y); endmodule\n";
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    int previous = -1;
    for (int variant : {0, 0, 1, 1, 2, 2, 0, 0}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(variant), driver->sm, "array-consumer.sv", "", driver->options));
            return compilation;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getAllDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        REQUIRE_FALSE(current->hasIssuedErrors());
        const auto& actual = current->getRoot().topInstances.front()->body.find("u")
                                 ->as<ast::InstanceSymbol>().body;
        const auto& expected = native->getRoot().topInstances.front()->body.find("u")
                                   ->as<ast::InstanceSymbol>().body;
        CHECK(actual.find("P")->as<ast::ParameterSymbol>().getValue() ==
              expected.find("P")->as<ast::ParameterSymbol>().getValue());
        if (variant == previous)
            CHECK(current->isImportedInstanceBody(actual));
        current->offerInstanceBodies(current);
        previous = variant;
    }
    CHECK(cache->status().hits >= 4);
}

TEST_CASE("Closed fixed arrays retain nominal elements and native indexed drivers across edits",
          "[scope-semantic][scope-body-fixed-arrays]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
package array_provider;
 localparam int DEPTH=2, DISABLED_INDEX=0;
 typedef logic [7:0] disabled_t;
 function automatic int depth_value(input int n); return n; endfunction
 function automatic void check_width(input int width);
   if(width<1) $error("invalid width");
 endfunction
 function automatic logic [3:0] offset(input int n);
   return 4'(n);
 endfunction
endpackage
module array_depth #(parameter int DEPTH=1) (output wire [31:0] y);
 assign y=32'(DEPTH);
endmodule
module array_leaf #(parameter type dtype=logic, parameter int W=4)
 (input dtype words[2][2], output wire [W-1:0] y);
 logic probe, spare;
 assign probe=words[0][1].payload[0];
 assign spare=words[1][0].payload[0];
 assign y=words[0][0].payload ^ words[1][1].payload;
endmodule
module stable #(parameter int W=4,
 parameter type T=struct packed {logic [W-1:0] payload;})
 (input logic clk, input logic [W-1:0] a, output wire [W-1:0] y);
 localparam int SLICE=2;
 localparam T TABLE[2][2]='{'{T'(W),T'(W+1)},'{T'(W+2),T'(W+3)}};
 localparam logic [W-1:0] MASKS[4:5]='{W'(W),W'(W+1)};
 T words[2][2];
 logic [W-1:0] random_value;
 initial random_value=W'({2{$urandom()}});
 typedef string filename_t;
 filename_t fn;
 int fd;
 function automatic filename_t trace_name(input string suffix);
   return {"scope-cache-no-runtime-io-",suffix};
 endfunction
 initial begin
   $sformat(fn,"%s",trace_name("test"));
   fd=$fopen(fn,"w");
   $fwrite(fd,"%s %0h",fn,a);
   $fclose(fd);
 end
 function automatic void check_value(input logic [W-1:0] x);
   if(W<1) $fatal(1,"invalid value %0h",x);
 endfunction
 initial check_value(a);
 initial begin
   array_provider::check_width(W);
   if(W<=0) $fatal(1,"invalid width %0d",W);
   if(W<0) $error("negative %0d",W);
   if(W==0) $warning("zero width");
   if(W>0) $info("configured %0d %m",W);
   if(W<0) $stop(1);
   if(W<0) $finish(2);
 end
 function automatic T make_word(input logic [W-1:0] value, input int offset);
   int offsets[2];
   logic [W-1:0] mixed;
   foreach (offsets[k]) offsets[k]=offset;
   mixed = value + TABLE[0][0].payload + MASKS[5] + W'(array_provider::offset(offsets[0])) + {{0{1'b1}}, {W{1'b0}}};
   make_word.payload={<<SLICE{mixed}};
 endfunction
 for(genvar i=0;i<2;i++) begin:g
   for(genvar j=0;j<2;j++) begin:h
     always_ff @(posedge clk) words[i][j] <= make_word(a, i+j);
   end
 end
 for(genvar unused_iteration=0;unused_iteration<0;unused_iteration++) begin:empty_loop
   wire never_used;
 end
 if(W<0) begin:disabled
   localparam int BITS=$bits(array_provider::disabled_t);
   wire unused_bit=a[array_provider::DISABLED_INDEX];
 end
 wire [31:0] depth_y;
 array_depth #(.DEPTH(array_provider::depth_value(array_provider::DEPTH))) depth(.y(depth_y));
 typedef T local_t;
 wire [W-1:0] leaf_y;
 array_leaf #(.dtype(local_t), .W(W)) leaf(.words(words),.y(leaf_y));
 assign y={>>{leaf_y ^ leaf.words[0][1].payload ^ W'(leaf.probe) ^ random_value ^ W'(depth_y)}};
endmodule
)");
    auto source = [](int width, bool read, bool write) {
        return fmt::format("module top; logic clk; logic [{}:0] a; wire [{}:0] y; "
                           "stable #(.W({})) u(.*); {} {} endmodule\n",
                           width - 1, width - 1, width,
                           read ? "initial $display(u.words[0][1].payload, u.leaf.spare);" : "",
                           write ? "initial u.words[1][1].payload = '0;" : "");
    };
    files.write(files.root / "consumer.sv", source(4, false, false));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    std::vector<int> preparedWidths{4}; // initial build publishes the selected root
    for (const auto [width, read, write] :
         std::vector<std::tuple<int, bool, bool>>{{4, false, false},
                                                  {4, true, false},
                                                  {4, true, true},
                                                  {8, false, false},
                                                  {8, true, false},
                                                  {4, false, false}}) {
        auto make = [&](bool native) {
            auto comp = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*comp, driver->sm, driver->options));
            if (native)
                comp->setInstanceBodyReuseHooks({}, {});
            comp->addSyntaxTree(syntax::SyntaxTree::fromText(source(width, read, write), driver->sm,
                                                             "array-user.sv", "", driver->options));
            (void)comp->getSemanticDiagnostics();
            return comp;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        auto words = [](auto& comp) -> const ast::ValueSymbol& {
            return comp.getRoot()
                .topInstances.front()
                ->body.find("u")
                ->template as<ast::InstanceSymbol>()
                .body.find("words")
                ->template as<ast::ValueSymbol>();
        };
        const auto& selectedBody =
            current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        CHECK(current->isImportedInstanceBody(selectedBody) ==
              (std::ranges::find(preparedWidths, width) != preparedWidths.end()));
        const auto& nativeBody =
            native->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        for (auto name : {"TABLE", "MASKS"}) {
            const auto& table = selectedBody.find(name)->as<ast::ParameterSymbol>();
            CHECK(table.getValue() == nativeBody.find(name)->as<ast::ParameterSymbol>().getValue());
            CHECK(table.getType().toString() ==
                  nativeBody.find(name)->as<ast::ParameterSymbol>().getType().toString());
        }
        const auto& at = words(*current).getType();
        REQUIRE(at.getCanonicalType().kind == ast::SymbolKind::FixedSizeUnpackedArrayType);
        REQUIRE(at.getArrayElementType()->getCanonicalType().kind ==
                ast::SymbolKind::FixedSizeUnpackedArrayType);
        CHECK(at.getArrayElementType()->getArrayElementType()->getBitWidth() == unsigned(width));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze();
        am.analyze(*current);
        current->unfreeze();
        native->freeze();
        nm.analyze(*native);
        native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        CHECK(am.getDrivers(words(*current)).size() == nm.getDrivers(words(*native)).size());
        current->offerInstanceBodies(current);
        preparedWidths.push_back(width);
    }
    CHECK(cache->status().hits > 0);
    CHECK(cache->status().publications == 2);
}

TEST_CASE("Closed body extensions reject mutable function and array dependencies",
          "[scope-semantic][scope-body-closed-dependencies]") {
    const auto implementation = GENERATE(
        std::string("function automatic int f(input int a); return a+consumer_pkg::N; "
                    "endfunction always_comb y=f(a);"),
        std::string("function automatic int f(input int a); return consumer_pkg::f(a); "
                    "endfunction always_comb y=f(a);"),
        std::string("function automatic int f(input int a, output int q); q=a; return a; "
                    "endfunction always_comb y=f(a,$root.top.mutable_result);"),
        std::string("function automatic void f(input int x); y=x+consumer_pkg::N; "
                    "endfunction always_comb f(a);"),
        std::string("always_comb y=$urandom($root.top.mutable_result);"),
        std::string("always_comb y=$urandom_range($root.top.mutable_result,0);"),
        std::string("initial $readmemh(\"unused.hex\",$root.top.mutable_mem); always_comb y=a;"),
        std::string("initial $writememh($root.top.mutable_name,local_mem); always_comb y=a;"),
        std::string("always_comb y=$rtoi($sqrt($root.top.mutable_real));"),
        std::string("initial disable $root.top.mutable_work; always_comb y=a;"),
        std::string("int words[]; initial words='{consumer_pkg::N{1}}; always_comb y=a+words.size();"),
        std::string("for(genvar i=0;i<2;i++) begin:g initial begin:work #1; end end "
                    "initial disable g[consumer_pkg::N%2].work; always_comb y=a;"),
        std::string("for(genvar i=0;i<2;i++) begin:g localparam int V=i; end "
                    "always_comb y=a+g[consumer_pkg::N%2].V;"),
        std::string("initial $sformat($root.top.mutable_name,\"%0d\",a); assign y=a;"),
        std::string("int fd; initial fd=$fopen($root.top.mutable_name,\"w\"); assign y=a;"),
        std::string("localparam string NAME=consumer_pkg::NAME; initial $info(NAME); assign y=a;"),
        std::string("always_comb y={<<consumer_pkg::N{a}};"),
        std::string("localparam int TABLE[2]='{consumer_pkg::N,0}; "
                    "always_comb y=TABLE[a[0]];"),
        std::string("localparam int TABLE[consumer_pkg::N]='{default:1}; "
                    "always_comb y=TABLE[0];"),
        std::string("if(consumer_pkg::N==4) begin:g wire q=a[0]; end always_comb y=a;"),
        std::string("if(consumer_pkg::N==4) if(1) begin:g wire q=a[0]; end always_comb y=a;"),
        std::string("case(1) consumer_pkg::N: begin:g wire q=a[0]; end "
                    "default: begin:h wire q=a[1]; end endcase always_comb y=a;"),
        std::string("for(genvar i=0;i<consumer_pkg::N;i++) begin:g wire q=a[0]; end "
                    "always_comb y=a;"),
        std::string("initial $info(\"random %0d\",$urandom($root.top.mutable_result)); always_comb y=a;"),
        std::string("logic words[consumer_pkg::N]; always_comb begin words[0]=a[0]; "
                    "y=32'(words[0]); end"));
    INFO(implementation);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "module stable(input int a, output int y); logic [7:0] local_mem[4]; " + implementation + " endmodule\n");
    auto source = [](int n) {
        return fmt::format("package consumer_pkg; parameter int N={}; "
                           "parameter string NAME=$sformatf(\"%0d\",N); "
                           "function automatic int f(input int a); return a+N; endfunction "
                           "endpackage module top; string mutable_name=\"consumer\"; int a,y,mutable_result; "
                           "logic [7:0] mutable_mem[4]; real mutable_real; "
                           "initial begin: mutable_work #1; end stable u(.*); endmodule\n",
                           n);
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int n : {4, 8, 4}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(n), driver->sm, "closed-dependency-user.sv", "", driver->options));
            const auto& diagnostics = compilation->getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
            REQUIRE_FALSE(
                std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
            return compilation;
        };
        auto current = make(false), native = make(true);
        const auto& body =
            current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        CHECK_FALSE(current->isImportedInstanceBody(body));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze();
        am.analyze(*current);
        current->unfreeze();
        native->freeze();
        nm.analyze(*native);
        native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        current->offerInstanceBodies(current);
        CHECK(cache->status().publications == 0);
    }
}

TEST_CASE("Runtime random call reuse preserves native constant-context errors",
          "[scope-semantic][scope-body-runtime-constant-errors]") {
    const auto implementation = GENERATE(
        std::string("localparam int R=$urandom_range(7,0); assign y=R;"),
        std::string("localparam int R=$urandom(); assign y=R;"),
        std::string("function automatic int f(); return $urandom(); endfunction "
                    "localparam int R=f(); assign y=R;"),
        std::string("if($urandom()) begin:g assign y=1; end else begin:h assign y=0; end"),
        std::string("localparam int FD=$fopen(\"scope-cache-must-not-open\",\"w\"); assign y=FD;"),
        std::string(
            "function automatic int f(); return $fopen(\"scope-cache-must-not-open\",\"w\"); "
            "endfunction localparam int FD=f(); assign y=FD;"));
    INFO(implementation);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "module stable(output wire [31:0] y); " + implementation + " endmodule\n");
    auto source = [](int edit) {
        return fmt::format("module top; wire [31:0] y; localparam int EDIT={}; "
                           "stable u(.*); endmodule\n",
                           edit);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int edit : {0, 1, 0}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(edit), driver->sm, "random-user.sv", "", driver->options));
            const auto& diagnostics = compilation->getSemanticDiagnostics();
            CHECK(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
            auto report = DiagnosticEngine::reportAll(driver->sm, diagnostics);
            CHECK((report.find("$urandom") != std::string::npos ||
                   report.find("$fopen") != std::string::npos));
            return compilation;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        const auto& body =
            current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        CHECK_FALSE(current->isImportedInstanceBody(body));
        current->offerInstanceBodies(current);
        CHECK(cache->status().publications == 0);
    }
}

TEST_CASE("Mutable caller ref and symbol arguments do not survive in retained body usage profiles",
          "[scope-semantic][scope-body-caller-ref-origin]") {
    // Multiple tops now use compact proofs too. A real CLI override keeps
    // the full-context route covered independently of the top count.
    const bool fullContext = GENERATE(false, true);
    INFO(fullContext);
    const bool constantCaller = GENERATE(false, true);
    INFO(constantCaller);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --top top") + (fullContext ? " --top other -GFORCE_FULL=0" : "") +
             (constantCaller ? " --allow-hierarchical-const" : "")}};
    files.write(files.root / "fixed.sv", R"(
module stable(output wire [31:0] y);
 logic [31:0] q, spare;
 assign y=q;
 function automatic logic [31:0] query(); return 32'h456; endfunction
endmodule
)");
    auto source = [&](bool write) {
        return std::string("module top #(parameter FORCE_FULL=0); wire [31:0] y; stable u(.*); "
                           "task automatic drive(ref logic [31:0] v); v=32'h123; endtask ") +
               (constantCaller && write ? "localparam logic [31:0] MAGIC=u.query(); " : "") +
               (write ? "initial begin logic [31:0] r; drive(u.q); $dumpvars(0,u.spare); "
                        "r=u.query(); end "
                      : "") +
               "endmodule module other #(parameter FORCE_FULL=0); endmodule\n";
    };
    files.write(files.root / "consumer.sv", source(true));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    REQUIRE(cache->status().publications == 1);
    CHECK(cache->status().compactPublications == 0);
    CHECK(cache->status().ownerBuilds == 0);
    auto bodyOf = [](auto& comp) -> const ast::InstanceBodySymbol& {
        auto tops = comp.getRoot().topInstances;
        auto it = std::ranges::find(tops, "top", [](auto* top) { return top->name; });
        REQUIRE(it != tops.end());
        return (*it)->body.find("u")->template as<ast::InstanceSymbol>().body;
    };
    for (bool write : {true, false, true, false}) {
        INFO(write);
        auto make = [&](bool native) {
            auto comp = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*comp, driver->sm, driver->options));
            if (native)
                comp->setInstanceBodyReuseHooks({}, {});
            comp->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(write), driver->sm, "ref-origin-user.sv", "", driver->options));
            const auto& diagnostics = comp->getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
            REQUIRE_FALSE(
                std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
            return comp;
        };
        auto current = make(false), native = make(true);
        // Constructor-time constant lookups may expose native members before
        // import; removal must still exercise the retained full-context owner.
        if (!constantCaller || !write)
            REQUIRE(current->isImportedInstanceBody(bodyOf(*current)));
        const auto& cq = bodyOf(*current).find("q")->template as<ast::ValueSymbol>();
        const auto& nq = bodyOf(*native).find("q")->template as<ast::ValueSymbol>();
        CHECK(current->isReferenced(*cq.getSyntax()) == native->isReferenced(*nq.getSyntax()));
        CHECK(native->isReferenced(*nq.getSyntax()).second == write);
        const auto& cs = bodyOf(*current).find("spare")->template as<ast::ValueSymbol>();
        const auto& ns = bodyOf(*native).find("spare")->template as<ast::ValueSymbol>();
        CHECK(current->isReferenced(*cs.getSyntax()) == native->isReferenced(*ns.getSyntax()));
        CHECK(native->isReferenced(*ns.getSyntax()).first == write);
        const auto* cf = bodyOf(*current).find("query");
        const auto* nf = bodyOf(*native).find("query");
        CHECK(current->isReferenced(*cf->getSyntax()) == native->isReferenced(*nf->getSyntax()));
        CHECK(native->isReferenced(*nf->getSyntax()).first == write);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                   analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(options), nm(options);
        current->freeze();
        am.analyze(*current);
        current->unfreeze();
        native->freeze();
        nm.analyze(*native);
        native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        CHECK(am.getDrivers(cq).size() == nm.getDrivers(nq).size());
        current->offerInstanceBodies(current);
    }
}

TEST_CASE("Mutable roots introducing a fixed package name preserve native declaration order",
          "[scope-semantic][scope-package-namespace]") {
    const bool lateCollision = GENERATE(false, true);
    const bool macroCollision = GENERATE(false, true);
    const std::string collisionName = GENERATE(std::string("stable"), std::string("dependency"));
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const std::string original = "package unrelated; int x; endpackage\n";
    const auto declaration = fmt::format("package {}; localparam int N=77; endpackage",
                                         collisionName);
    const std::string collision = macroCollision ? "`define COLLIDING_PACKAGE " + declaration +
                                                       "\n`COLLIDING_PACKAGE\n"
                                                 : declaration + "\n";
    files.write(files.root / "mutable.sv", original);
    files.write(files.root / "fixed.sv",
                "package dependency; localparam int N=7; endpackage\n"
                "package stable; localparam int N=dependency::N; endpackage\n");
    files.write(files.root / "consumer.sv", "module top; localparam int V=stable::N; endmodule\n");
    files.write(files.root / "design.f", lateCollision ? "fixed.sv\nmutable.sv\nconsumer.sv\n"
                                                       : "mutable.sv\nfixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto cached = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(cached);
    REQUIRE(cached->options.get<server::TrustedUvmImport>());
    const auto library = cached->options.get<server::TrustedUvmImport>()->library;
    CHECK_FALSE(library->files.contains((files.root / "mutable.sv").generic_string()));
    auto nativeConfig = config;
    nativeConfig.experimentalScopeSemanticCache = false;
    Indexer nativeIndexer;
    ClientHarness nativeClient;
    auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                            nativeConfig, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(native);
    auto uri = URI::fromFile(files.root / "mutable.sv");
    cached->openDocument(uri, original, 0, true);
    native->openDocument(uri, original, 0, true);
    for (int version = 0; version < 3; ++version) {
        if (version) {
            const auto previousImport=cached->comp->lastModelLibraryImport();
            const auto previousRoots=cached->comp->lastModelSharedRoots();
            lsp::DidChangeTextDocumentParams change{
                .textDocument = {.version = version, .uri = uri},
                .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                    .text = version == 1 ? collision : original}}};
            cached->onDocDidChange(change);
            native->onDocDidChange(change);
            // Import refusal / recovery is private until the new model commits.
            // Cancel after import and root binding, at the publication boundary.
            lsp::RequestContext cancel("test/model-library-status",lsp::ID_t{11});
            bool reached=false;
            cancel.setCheckpointObserverForTesting([&](std::string_view where) {
                if (where=="before full-model publication") { reached=true;cancel.cancel(); }
            });
            CHECK_THROWS_AS(cached->comp->refresh(cancel),lsp::RequestCancelled);
            REQUIRE(reached);
            CHECK(cached->comp->lastModelLibraryImport().status==previousImport.status);
            CHECK(cached->comp->lastModelLibraryImport().generation==previousImport.generation);
            CHECK(cached->comp->lastModelLibraryImport().failureCategory==previousImport.failureCategory);
            CHECK(cached->comp->lastModelLibraryImport().witnessFailure==previousImport.witnessFailure);
            CHECK(cached->comp->lastModelSharedRoots()==previousRoots);
            CHECK_FALSE(cached->comp->hasCurrentModel());
        }
        const auto& actual = cached->comp->getInstancesOfModule("top").front()->body;
        const auto& expected = native->comp->getInstancesOfModule("top").front()->body;
        auto value = [](const auto& body) {
            return body.find("V")
                ->template as<ast::ParameterSymbol>()
                .getValue()
                .integer()
                .template as<int>();
        };
        CHECK(value(expected) == (version == 1 && !lateCollision ? 77 : 7));
        CHECK((actual.getCompilation().getPackage("stable") ==
               library->compilation->getPackage("stable")) == (version != 1));
        CHECK(value(actual) == value(expected));
        const auto modelImport=cached->comp->lastModelLibraryImport();
        CHECK(cached->comp->hasCurrentModel());
        CHECK(modelImport.status==(version==1 ? "declined" : "imported"));
        CHECK(modelImport.generation==library->generation);
        CHECK(modelImport.failureCategory==(version==1 ? "namespace-witness" : ""));
        CHECK(modelImport.witnessFailure==(version==1 ? "provider-path-conflict" : ""));
        CHECK(native->comp->lastModelLibraryImport().status=="not-configured");
        const auto publicStatus=rfl::json::write(cached->scopeLibraryStatus());
        CHECK(publicStatus.find("\"lastModelLibraryImport\":{\"status\":\""+modelImport.status+"\"")!=std::string::npos);
        CHECK(DiagnosticEngine::reportAll(cached->sm,
                                          actual.getCompilation().getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(native->sm,
                                          expected.getCompilation().getSemanticDiagnostics()));
        // The unchanged provider also needs a private native view during a
        // collision, then its shared owner must become usable again on repair.
        const auto fixedUri = URI::fromFile(files.root / "fixed.sv");
        auto sourceActual = cached->getDocument(fixedUri)->getAnalysis()->getCompilation();
        auto sourceExpected = native->getDocument(fixedUri)->getAnalysis()->getCompilation();
        auto constant = [](const auto& compilation) {
            return compilation->getPackage("stable")
                ->find("N")
                ->template as<ast::ParameterSymbol>()
                .getValue();
        };
        CHECK(constant(sourceActual) == constant(sourceExpected));
        CHECK((sourceActual->getPackage("stable") == library->compilation->getPackage("stable")) ==
              (version != 1));
        CHECK(DiagnosticEngine::reportAll(cached->sm, sourceActual->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(native->sm, sourceExpected->getSemanticDiagnostics()));
        CHECK(cached->options.get<server::TrustedUvmImport>()->library == library);
        CHECK((library->namespaceDeclines.load() > 0) == (version > 0));
        // A private analysis of the same generation cannot replace the last
        // full-model outcome, even when it takes a different import route.
        auto privateOptions=cached->options;
        auto imports=*privateOptions.get<server::TrustedUvmImport>();
        imports.enabled=false;privateOptions.set(imports);
        server::ServerCompilationAnalysis privateAnalysis({},privateOptions,cached->sm);
        CHECK(privateAnalysis.libraryImportStatus().status=="disabled");
        CHECK(cached->comp->lastModelLibraryImport().status==modelImport.status);
        CHECK(cached->comp->lastModelLibraryImport().failureCategory==modelImport.failureCategory);
        CHECK(cached->comp->lastModelLibraryImport().witnessFailure==modelImport.witnessFailure);
    }
}

TEST_CASE("Mutable duplicate module declarations suspend and restore frozen body imports",
          "[scope-semantic][scope-module-namespace]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "module stable(input int a, output int y); assign y=a; endmodule\n");
    auto source = [](bool duplicate) {
        return std::string(
                   duplicate
                       ? "module stable(input int a, output int y); assign y=a+77; endmodule\n"
                       : "") +
               "module top; int a,y; stable u(.*); endmodule\n";
    };
    files.write(files.root / "consumer.sv", source(false));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto cached = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(cached);
    auto library = cached->options.get<server::TrustedUvmImport>()->library;
    REQUIRE(library);
    auto cache = cached->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    CHECK_FALSE(library->files.contains((files.root / "consumer.sv").generic_string()));
    auto nativeConfig = config;
    nativeConfig.experimentalScopeSemanticCache = false;
    Indexer nativeIndexer;
    ClientHarness nativeClient;
    auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                            nativeConfig, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(native);
    auto uri = URI::fromFile(files.root / "consumer.sv");
    cached->openDocument(uri, source(false), 0, true);
    native->openDocument(uri, source(false), 0, true);
    for (int version = 1; version <= 3; ++version) {
        const bool duplicate = version == 2;
        lsp::DidChangeTextDocumentParams change{
            .textDocument = {.version = version, .uri = uri},
            .contentChanges = {
                lsp::TextDocumentContentChangeWholeDocument{.text = source(duplicate)}}};
        cached->onDocDidChange(change);
        native->onDocDidChange(change);
        // Both a cached acceptance and a cached rejection must be replaced when
        // the mutable unit changes, without retaining that unit's old tree.
        CHECK(cached->hasCompatibleTrustedNamespace() == !duplicate);
        CHECK(cached->hasCompatibleTrustedNamespace() == !duplicate);
        const auto beforeHits = cache->status().hits;
        const auto& actual = cached->comp->getInstancesOfModule("top").front()->body;
        const auto& expected = native->comp->getInstancesOfModule("top").front()->body;
        const auto& child = actual.find("u")->as<ast::InstanceSymbol>().body;
        CHECK(actual.getCompilation().isImportedInstanceBody(child) == !duplicate);
        CHECK((cache->status().hits > beforeHits) == !duplicate);
        CHECK(DiagnosticEngine::reportAll(cached->sm,
                                          actual.getCompilation().getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(native->sm,
                                          expected.getCompilation().getSemanticDiagnostics()));
        CHECK(cached->options.get<server::TrustedUvmImport>()->library == library);
    }
    CHECK(library->namespaceDeclines.load() > 0);
}

TEST_CASE("Exploration fixed-source views recover from mutable namespace ambiguity",
          "[scope-semantic][scope-namespace-explore]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.compilationFilelist = "design.f";
    config.frozenSources =
        Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1"}};
    const std::string original = "package unrelated; int x; endpackage\n";
    const std::string collision = "package dependency; localparam int N=77; endpackage\n";
    files.write(files.root / "mutable.sv", original);
    files.write(files.root / "fixed.sv",
                "package dependency; localparam int N=7; endpackage\n"
                "package stable; localparam int N=dependency::N; endpackage\n");
    files.write(files.root / "consumer.sv", "module top; localparam int V=stable::N; endmodule\n");
    files.write(files.root / "design.f", "mutable.sv\nfixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto cached = server::ServerDriver::createForExplore(indexer, client, config,
                                                         files.root.string(), nullptr, true);
    REQUIRE(cached);
    const auto library = cached->options.get<server::TrustedUvmImport>()->library;
    REQUIRE(library);
    auto nativeConfig = config;
    nativeConfig.experimentalScopeSemanticCache = false;
    Indexer nativeIndexer;
    ClientHarness nativeClient;
    auto native = server::ServerDriver::createForExplore(nativeIndexer, nativeClient, nativeConfig,
                                                         files.root.string(), nullptr, true);
    REQUIRE(native);
    auto uri = URI::fromFile(files.root / "mutable.sv");
    auto provider = URI::fromFile(files.root / "fixed.sv");
    cached->openDocument(uri, original, 0, true);
    native->openDocument(uri, original, 0, true);
    for (int version = 0; version < 3; ++version) {
        if (version) {
            lsp::DidChangeTextDocumentParams change{
                .textDocument = {.version = version, .uri = uri},
                .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                    .text = version == 1 ? collision : original}}};
            cached->onDocDidChange(change);
            native->onDocDidChange(change);
        }
        if (version == 1) {
            CHECK_THROWS_AS(cached->getDocument(provider)->getAnalysis(), lsp::RequestFailed);
            CHECK_THROWS_AS(native->getDocument(provider)->getAnalysis(), lsp::RequestFailed);
        }
        else {
            auto actual = cached->getDocument(provider)->getAnalysis()->getCompilation();
            auto expected = native->getDocument(provider)->getAnalysis()->getCompilation();
            CHECK(actual->getPackage("stable") == library->compilation->getPackage("stable"));
            CHECK(actual->getPackage("stable")->find("N")->as<ast::ParameterSymbol>().getValue() ==
                  expected->getPackage("stable")->find("N")->as<ast::ParameterSymbol>().getValue());
            CHECK_FALSE(cached->hasExplicitContextError(provider));
        }
    }
}

TEST_CASE("Oversized body admission remembers failures without retaining editing generations",
          "[scope-semantic][scope-admission-budget]") {
    const bool children = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "module leaf(input int a, output int y); assign y=a; endmodule\n"
                "module stable #(parameter int N=256)(input int a, output int y);\n"
                "wire [N-1:0] q;\n" +
                    std::string(
                        children ? "for(genvar i=0;i<N;i++) begin:g wire [31:0] v; leaf "
                                   "child(.a(a),.y(v)); assign q[i]=v[i%32]; end\n"
                                 : "for(genvar i=0;i<N;i++) begin:g assign q[i]=a[i%32]; end\n") +
                    "assign y=32'(q); endmodule\n");
    auto source = [](int n, int edit) {
        return fmt::format("module top(input int a, output int y); localparam int EDIT={}; "
                           "stable #(.N({})) u(.*); endmodule\n",
                           edit, n);
    };
    files.write(files.root / "consumer.sv", source(1, 0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    auto newCache = [&](size_t budget) {
        return std::make_shared<server::ScopeBodyCache>(library, budget, std::vector<std::string>{},
                                                        std::vector<std::string>{"top.u"});
    };
    auto make = [&](const auto& cache, int n, int edit, bool native = false) {
        auto options = driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto compilation = std::make_shared<ast::Compilation>(options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(n, edit), driver->sm, "admission-consumer.sv", "", options));
        (void)compilation->getSemanticDiagnostics();
        return compilation;
    };
    auto probe = newCache(512 * 1024 * 1024);
    auto small = make(probe, 1, 0);
    small->offerInstanceBodies(small);
    REQUIRE(probe->status().publications == 1);
    const auto limit = library->semanticBytes + 2 * probe->status().ownerBytes;
    auto cache = newCache(limit);
    uint64_t firstBuilds = 0;
    for (int edit = 0; edit < 3; ++edit) {
        auto current = make(cache, 256, edit), native = make(cache, 256, edit, true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        std::weak_ptr<ast::Compilation> oldCompilation = current;
        std::weak_ptr<syntax::SyntaxTree> oldSyntax = current->getSyntaxTrees().front();
        current->offerInstanceBodies(current);
        if (edit == 0)
            firstBuilds = cache->status().ownerBuilds;
        else
            CHECK(cache->status().ownerBuilds == firstBuilds);
        if (children)
            CHECK(cache->status().publications > 0);
        else
            CHECK(cache->status().owners == 0);
        current.reset();
        native.reset();
        CHECK(oldCompilation.expired());
        CHECK(oldSyntax.expired());
        const auto status = cache->status();
        CHECK(status.baseBytes + status.ownerBytes + status.pinnedBytes + status.admissionBytes <=
              limit);
    }
    CHECK(cache->status().admissionHits > 0);
    const auto beforeChanged = cache->status().ownerBuilds;
    auto changed = make(cache, 1, 4);
    changed->offerInstanceBodies(changed);
    CHECK(cache->status().publications > 0);
    // Admission advice must allow a distinct smaller variant to be built.
    // Complete source accounting can still reject publication at this tight
    // budget when the changed consumer pins previously imported descendants.
    CHECK(cache->status().ownerBuilds > beforeChanged);
    changed.reset();
    // After the consumer releases those pins, the same registry must admit and
    // reuse the smaller variant without increasing its budget or clearing advice.
    auto retry = make(cache, 1, 5);
    retry->offerInstanceBodies(retry);
    retry.reset();
    auto repeated = make(cache, 1, 6);
    CHECK(repeated->hasImportedInstanceBodies());
    auto repeatedNative = make(cache, 1, 6, true);
    CHECK(DiagnosticEngine::reportAll(driver->sm, repeated->getSemanticDiagnostics()) ==
          DiagnosticEngine::reportAll(driver->sm, repeatedNative->getSemanticDiagnostics()));
    const auto finalStatus = cache->status();
    CHECK(finalStatus.baseBytes + finalStatus.ownerBytes + finalStatus.pinnedBytes +
              finalStatus.admissionBytes <=
          limit);
    if (!children) {
        // A new registry (budget change / explicit rebuild) does not inherit
        // admission advice from the previous one.
        auto rebuilt = newCache(512 * 1024 * 1024);
        CHECK(rebuilt->status().admissionRecords == 0);
        auto large = make(rebuilt, 256, 6);
        large->offerInstanceBodies(large);
        CHECK(rebuilt->status().publications == 1);
        CHECK(rebuilt->status().admissionRecords == 0);
        // Many genuine rejected parameter variants remain bounded and charged.
        auto bounded = newCache(library->semanticBytes + 1024 * 1024);
        for (int variant = 0; variant < 40; ++variant) {
            auto candidate = make(bounded, 8192 + variant, variant);
            candidate->offerInstanceBodies(candidate);
            const auto status = bounded->status();
            CHECK(status.owners == 0);
            CHECK(status.admissionRecords <= 32);
            CHECK(status.admissionBytes <= 64 * 1024);
            CHECK(status.baseBytes + status.ownerBytes + status.pinnedBytes +
                      status.admissionBytes <=
                  status.budgetBytes);
        }
        CHECK(bounded->status().admissionRecords == 32);
    }
}

TEST_CASE("Fixed module source completion keeps the native physical source import context",
          "[scope-semantic][scope-source-import-context]") {
    struct CompletionProbe : server::completions::MemberCompletionQuery {
        using MemberCompletionQuery::addCompletions;
    };
    const bool includedImport = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "package.sv", "package p; localparam int EarlierFile=7; endpackage\n");
    files.write(files.root / "imports.svh", "import p::*;\n");
    files.write(files.root / "imports.sv", "import p::*;\n");
    files.write(files.root / "fixed.sv",
                std::string(includedImport ? "`include \"imports.svh\"\n" : "") +
                    "module stable; logic marker; endmodule\n");
    files.write(files.root / "consumer.sv", "module top; stable u(); endmodule\n");
    files.write(files.root / "design.f", includedImport
                                             ? "package.sv\nfixed.sv\nconsumer.sv\n"
                                             : "package.sv\nimports.sv\nfixed.sv\nconsumer.sv\n");
    Indexer indexer;
    indexer.addDocuments({files.root / "package.sv"});
    ClientHarness client;
    auto cached = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(cached);
    REQUIRE(cached->options.get<server::TrustedUvmImport>());
    auto nativeConfig = config;
    nativeConfig.experimentalScopeSemanticCache = false;
    Indexer nativeIndexer;
    nativeIndexer.addDocuments({files.root / "package.sv"});
    ClientHarness nativeClient;
    auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                            nativeConfig, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(native);
    auto labels = [&](server::ServerDriver& driver) {
        const auto uri = URI::fromFile(files.root / "fixed.sv");
        auto compilation = driver.getDocument(uri)->getAnalysis()->getCompilation();
        const ast::InstanceBodySymbol* body = nullptr;
        for (auto instance : compilation->getRoot().topInstances) {
            if (instance->name == "stable")
                body = &instance->body;
            if (instance->name == "top")
                body = &instance->body.find("u")->as<ast::InstanceSymbol>().body;
        }
        REQUIRE(body);
        std::vector<lsp::CompletionItem> items;
        CompletionProbe::addCompletions(items, body, server::CompletionContextKind::Expression,
                                        body, uri.str());
        std::vector<std::string> result;
        for (const auto& item : items)
            result.push_back(item.label);
        return result;
    };
    const auto expected = labels(*native), actual = labels(*cached);
    CHECK(std::ranges::find(expected, "marker") != expected.end());
    CHECK((std::ranges::find(expected, "EarlierFile") != expected.end()) == includedImport);
    CHECK(actual == expected);
}

TEST_CASE("A newly closed parent promotes from borrowed children through a fresh native owner",
          "[scope-semantic][scope-parent-promotion]") {
    // The negative cases put an unsupported call or an outside reference after
    // the borrowed child. A mixed graph is never an independence certificate.
    const auto boundary = GENERATE(0, 1, 2);
    CAPTURE(boundary);
    const bool canPromote = boundary == 0;
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    std::string fixed = R"(
module leaf(input int a, output int y); assign y=a; endmodule
module stable #(parameter bit EXTERNAL=1)(input int a, output int y);
 wire [31:0] local_y;
 leaf child(.a(a),.y(local_y));
 if(EXTERNAL) assign y=local_y+$root.top.outside;
 else assign y=local_y;
endmodule
)";
    if (boundary == 1)
        fixed.insert(
            fixed.rfind("endmodule"),
            "if(!EXTERNAL) begin:g initial $printtimescale; end\n");
    if (boundary == 2)
        fixed.replace(fixed.find("else assign y=local_y;"),
                      std::string("else assign y=local_y;").size(),
                      "else assign y=local_y+$root.top.outside;");
    files.write(files.root / "fixed.sv", fixed);
    auto source = [](bool external) {
        return fmt::format("module top(input int a, output int y); int outside; "
                           "stable #(.EXTERNAL({})) u(.*); endmodule\n",
                           external ? 1 : 0);
    };
    files.write(files.root / "consumer.sv", source(true));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    REQUIRE(cache->status().publications == 1);
    auto make = [&](bool external, bool native = false) {
        auto result = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*result, driver->sm, driver->options));
        if (native)
            result->setInstanceBodyReuseHooks({}, {});
        result->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(external), driver->sm, "promotion-consumer.sv", "", driver->options));
        (void)result->getSemanticDiagnostics();
        return result;
    };
    auto root = [](auto& comp) -> const ast::InstanceBodySymbol& {
        return comp.getRoot()
            .topInstances.front()
            ->body.find("u")
            ->template as<ast::InstanceSymbol>()
            .body;
    };
    auto mixed = make(false);
    CHECK_FALSE(mixed->isImportedInstanceBody(root(*mixed)));
    CHECK(
        mixed->isImportedInstanceBody(root(*mixed).find("child")->as<ast::InstanceSymbol>().body));
    std::weak_ptr<ast::Compilation> old = mixed;
    std::weak_ptr<syntax::SyntaxTree> oldSyntax = mixed->getSyntaxTrees().front();
    mixed->offerInstanceBodies(mixed);
    CHECK(cache->status().publications == (canPromote ? 2 : 1));
    const auto buildsAfterAttempt = cache->status().ownerBuilds;
    if (boundary == 1)
        // Original and later mixed boundaries keep distinct negative advice.
        CHECK(cache->status().admissionRecords == 2);
    mixed.reset();
    CHECK(old.expired());
    CHECK(oldSyntax.expired());
    for (bool external : {false, true, false}) {
        auto current = make(external), native = make(external && !canPromote, true);
        const auto& body = root(*current);
        CHECK(current->isImportedInstanceBody(body) == canPromote);
        REQUIRE(body.find("EXTERNAL"));
        CHECK(body.find("EXTERNAL")->as<ast::ParameterSymbol>().getValue().integer().as<int>() ==
              int(external && !canPromote));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualAnalysis(opts), nativeAnalysis(opts);
        current->freeze();
        actualAnalysis.analyze(*current);
        current->unfreeze();
        native->freeze();
        nativeAnalysis.analyze(*native);
        native->unfreeze();
        auto expectedDiagnostics =
            DiagnosticEngine::reportAll(driver->sm, nativeAnalysis.getDiagnostics());
        if (external && canPromote) {
            // The native oracle supplies the frozen value at the instance. Its
            // diagnostic source excerpts should show the current editor text.
            const auto oldLine = source(false);
            const auto currentLine = source(true);
            size_t offset = 0;
            while ((offset = expectedDiagnostics.find(oldLine, offset)) != std::string::npos) {
                expectedDiagnostics.replace(offset, oldLine.size(), currentLine);
                offset += currentLine.size();
            }
        }
        CHECK(DiagnosticEngine::reportAll(driver->sm, actualAnalysis.getDiagnostics()) ==
              expectedDiagnostics);
        current->offerInstanceBodies(current);
        CHECK(cache->status().ownerBuilds == buildsAfterAttempt);
        const auto usage = cache->status();
        CHECK(usage.baseBytes + usage.ownerBytes + usage.pinnedBytes + usage.admissionBytes <=
              usage.budgetBytes);
    }
}

TEST_CASE("Mutable compilation-unit bindings suspend and restore fixed definition imports",
          "[scope-semantic][scope-unit-namespace]") {
    const auto kind = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
    CAPTURE(kind);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.u"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                std::string("package fixed_pkg; localparam int Z=1; endpackage\nmodule "
                            "stable(output wire [31:0] y); ") +
                    (kind == 0 ? ""
                               : "function automatic int helper(int a);return a+7;endfunction ") +
                    "localparam int N=helper(5); assign y=N; endmodule\n");
    auto source = [=](int value) {
        std::string declaration;
        if (value) {
            switch (kind) {
                case 0:
                    declaration = fmt::format(
                        "function automatic int helper(int a);return a+{};endfunction\n", value);
                    break;
                case 1:
                    declaration = "task automatic user_task;endtask\n";
                    break;
                case 2:
                    declaration = "typedef int user_t;\n";
                    break;
                case 3:
                    declaration = "int user_value;\n";
                    break;
                case 4:
                    declaration = "class User;endclass\n";
                    break;
                case 5:
                    declaration = "import fixed_pkg::*;\n";
                    break;
                case 6:
                    declaration = "import \"DPI-C\" function int foreign_dpi(int x);\n";
                    break;
                case 7:
                    declaration = "import fixed_pkg::Z;\n";
                    break;
            }
        }
        return declaration + "module top; wire [31:0] y; stable u(.*); endmodule\n";
    };
    files.write(files.root / "consumer.sv", source(7));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto cached = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(cached);
    auto library = cached->options.get<server::TrustedUvmImport>()->library;
    REQUIRE(library);
    auto nativeConfig = config;
    nativeConfig.experimentalScopeSemanticCache = false;
    Indexer nativeIndexer;
    ClientHarness nativeClient;
    auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                            nativeConfig, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(native);
    auto uri = URI::fromFile(files.root / "consumer.sv");
    cached->openDocument(uri, source(7), 0, true);
    native->openDocument(uri, source(7), 0, true);
    for (int version = 0; version < 4; version++) {
        const int value = version == 1 ? 8 : (version == 2 ? 0 : 7);
        if (version) {
            lsp::DidChangeTextDocumentParams change{
                .textDocument = {.version = version, .uri = uri},
                .contentChanges = {
                    lsp::TextDocumentContentChangeWholeDocument{.text = source(value)}}};
            cached->onDocDidChange(change);
            native->onDocDidChange(change);
        }
        const auto& actual = cached->comp->getInstancesOfModule("top")
                                 .front()
                                 ->body.find("u")
                                 ->as<ast::InstanceSymbol>()
                                 .body;
        const auto& expected = native->comp->getInstancesOfModule("top")
                                   .front()
                                   ->body.find("u")
                                   ->as<ast::InstanceSymbol>()
                                   .body;
        auto n = [](const auto& body) {
            return body.find("N")->template as<ast::ParameterSymbol>().getValue();
        };
        CHECK(n(actual) == n(expected));
        if (kind != 0 || value)
            CHECK(n(expected).integer().template as<int>() == (kind == 0 ? 5 + value : 12));
        CHECK(DiagnosticEngine::reportAll(cached->sm,
                                          actual.getCompilation().getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(native->sm,
                                          expected.getCompilation().getSemanticDiagnostics()));
        const auto fixed = URI::fromFile(files.root / "fixed.sv");
        auto sourceActual = cached->getDocument(fixed)->getAnalysis()->getCompilation();
        auto sourceExpected = native->getDocument(fixed)->getAnalysis()->getCompilation();
        CHECK(DiagnosticEngine::reportAll(cached->sm, sourceActual->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(native->sm, sourceExpected->getSemanticDiagnostics()));
        CHECK(cached->hasCompatibleTrustedNamespace() == (!value || kind >= 5));
        CHECK(cached->options.get<server::TrustedUvmImport>()->library == library);
    }
    CHECK((library->namespaceDeclines.load() > 0) == (kind < 5));
}

TEST_CASE("Generic cast warnings distinguish provisional compatibility from concrete certainty",
          "[scope-semantic][scope-generic-cast-certainty]") {
    const bool concrete = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                std::string("package stable; class Base; endclass "
                            "class Derived extends Base; endclass "
                            "class Group#(type T=Base); static Group#(T) src; "
                            "static Group#(Base) dst; static function int cast_it(); "
                            "return $cast(dst,src); endfunction endclass ") +
                    (concrete ? "Group#(Base) one; Group#(Derived) two; " : "") +
                    "endpackage\n");
    files.write(files.root / "consumer.sv", "module top; endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto make = [&](bool native) {
        auto result = std::make_shared<ast::Compilation>(driver->options);
        if (native) {
            auto tree = syntax::SyntaxTree::fromFile(
                (files.root / "fixed.sv").string(), driver->sm, driver->options);
            REQUIRE(tree);
            result->addSyntaxTree(*tree);
        }
        else
            REQUIRE(server::importTrustedUvm(*result, driver->sm, driver->options));
        result->addSyntaxTree(syntax::SyntaxTree::fromText(
            "module top; endmodule\n", driver->sm, "cast-consumer.sv", "", driver->options));
        result->forceElaborate(*result->getPackage("stable"));
        return result;
    };
    auto actual = make(false), native = make(true);
    const auto actualText = DiagnosticEngine::reportAll(driver->sm, actual->getAllDiagnostics());
    const auto nativeText = DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics());
    INFO(actualText);
    INFO(nativeText);
    REQUIRE_FALSE(native->hasIssuedErrors());
    auto diagnosticSet = [&](ast::Compilation& compilation) {
        std::vector<std::string> rendered;
        for (const auto& diagnostic : compilation.getAllDiagnostics()) {
            Diagnostics one;
            one.push_back(diagnostic);
            rendered.push_back(DiagnosticEngine::reportAll(driver->sm, one));
        }
        std::ranges::sort(rendered);
        return rendered;
    };
    // Distinct messages at the same source position have no semantic ordering.
    CHECK(diagnosticSet(*actual) == diagnosticSet(*native));
    if (concrete) {
        CHECK(nativeText.find("will always succeed") != std::string::npos);
        CHECK(nativeText.find("will always fail") != std::string::npos);
    }
    else {
        CHECK(nativeText.find("will always") == std::string::npos);
    }
}

TEST_CASE("Forced retained generic checks keep diagnostics and allocations in the consumer",
          "[scope-semantic][scope-forced-generic-diagnostics]") {
    const bool callbacks = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "package shared; parameter int Token=1; endpackage "
                "package stable; import shared::*; class Mem #(int Width=32); logic[Width-1:0] data; endclass "
                "class Device #(int unsigned Width=32); Mem#(.Width(Width)) mem; endclass "
                "Device#() seed; " +
                    std::string(callbacks ? "class Obj; endclass class CB; endclass "
                                            "class Derived extends CB; endclass "
                                            "class Callbacks#(type T=Obj,type C=CB); "
                                            "typedef Callbacks#(T,C) self_t; static self_t src; "
                                            "static Callbacks#(T,CB) dst; "
                                            "static function void run(); $cast(dst,src); endfunction "
                                            "endclass Callbacks#(Obj,Derived) seed_callbacks; " : "") +
                    "endpackage\n");
    files.write(files.root / "consumer.sv", "module top; endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto library = driver->options.get<server::TrustedUvmImport>()->library;
    REQUIRE(library);
    const auto wildcardData = library->compilation->getPackage("stable")->getWildcardImportData();
    REQUIRE(wildcardData);
    const bool ownerForced = wildcardData->hasForceElaborated;
    const auto ownerImports = wildcardData->importedSymbols.size();
    const auto ownerBytes = library->compilation->getTotalBytesAllocated();
    const auto ownerDiagnostics = DiagnosticEngine::reportAll(
        driver->sm, library->compilation->getSemanticDiagnostics());
    for (int version : {0, 1, 2}) {
        auto make = [&](bool native) {
            auto result = std::make_shared<ast::Compilation>(driver->options);
            if (native) {
                auto tree = syntax::SyntaxTree::fromFile(
                    (files.root / "fixed.sv").string(), driver->sm, driver->options);
                REQUIRE(tree);
                result->addSyntaxTree(*tree);
            }
            else
                REQUIRE(server::importTrustedUvm(*result, driver->sm, driver->options));
            result->addSyntaxTree(syntax::SyntaxTree::fromText(
                fmt::format("module top; localparam int V={}; endmodule\n",version),
                driver->sm, "forced-consumer.sv", "", driver->options));
            const auto package = result->getPackage("stable");
            REQUIRE(package);
            (void)package->find("seed")->as<ast::ValueSymbol>().getType();
            result->forceElaborateForWildcardLookup(*package);
            const auto bytes = result->getTotalBytesAllocated();
            result->forceElaborateForWildcardLookup(*package);
            CHECK(result->getTotalBytesAllocated() == bytes);
            return result;
        };
        auto actual = make(false), native = make(true);
        const auto text = DiagnosticEngine::reportAll(driver->sm, actual->getAllDiagnostics());
        CHECK(text == DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        CHECK(text.find("changes signedness") != std::string::npos);
        CHECK(library->compilation->getTotalBytesAllocated() == ownerBytes);
        CHECK(wildcardData->hasForceElaborated == ownerForced);
        CHECK(wildcardData->importedSymbols.size() == ownerImports);
        CHECK(DiagnosticEngine::reportAll(driver->sm, library->compilation->getSemanticDiagnostics()) ==
              ownerDiagnostics);
    }
}

TEST_CASE("Frozen generic parameter conversions retain native diagnostics",
          "[scope-semantic][scope-generic-parameter-diagnostics]") {
    const bool instantiateDevice = GENERATE(false, true);
    const bool providerDefault = GENERATE(false, true);
    const int nested = GENERATE(0, 1, 2);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "package stable; class Mem #(int Width=32); logic[Width-1:0] data; endclass "
                "class Device #(type REQ=int, int unsigned Width=32); "
                "Mem#(.Width(Width)) mem; endclass " +
                    std::string(providerDefault ? "Device#() provider_default; " : "") +
                    "endpackage\n");
    files.write(files.root / "consumer.sv",
                std::string(nested == 1 ? "class User#(int unsigned W=32) extends "
                                           "stable::Device#(int,W); endclass "
                            : nested == 2 ? "class User#(int unsigned W=32); "
                                            "stable::Device#(int,W) d; "
                                            "function int get(); return d.mem.data; endfunction "
                                            "endclass " : "") +
                    (instantiateDevice ? "module top; stable::Device#(int,8) d; endmodule\n"
                                       : "module top; stable::Mem#(16) m; endmodule\n"));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer, nativeIndexer;
    ClientHarness client, nativeClient;
    auto cached = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(cached);
    auto nativeConfig = config;
    nativeConfig.experimentalScopeSemanticCache = false;
    auto native = server::ServerDriver::createFromFileLists(
        nativeIndexer, nativeClient, nativeConfig, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(native);
    auto& actual = cached->comp->getInstancesOfModule("top").front()->body.getCompilation();
    auto& expected = native->comp->getInstancesOfModule("top").front()->body.getCompilation();
    CHECK(DiagnosticEngine::reportAll(cached->sm, actual.getAllDiagnostics()) ==
          DiagnosticEngine::reportAll(native->sm, expected.getAllDiagnostics()));
}

TEST_CASE("Package generic methods keep current user types through fixed import aliases",
          "[scope-semantic][scope-generic-imports]") {
    const bool wildcard = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "leaf.sv",
                "package leaf; typedef enum logic[1:0] {Ready,Busy} state_t; function int plus(int "
                "x);return x+1;endfunction endpackage\n");
    files.write(
        files.root / "box.svh",
        "class Box#(type T); T value; state_t state=Ready; extern function int get_value(); "
        "endclass\nfunction int Box::get_value();return plus(value.field);endfunction\n");
    files.write(files.root / "stable.sv",
                std::string("package stable; ") +
                    (wildcard ? "import leaf::*;"
                              : "import leaf::state_t; import leaf::Ready; import leaf::plus;") +
                    "\n`include \"box.svh\"\nendpackage\n");
    auto source = [](int width, bool broken) {
        return fmt::format(
            "package user_pkg; class Packet; logic [{}:0] {}; endclass endpackage\n"
            "module top; stable::Box#(user_pkg::Packet) b; "
            "initial begin b=new(); b.value=new(); $display(b.get_value()); end endmodule\n",
            width - 1, broken ? "other" : "field");
    };
    files.write(files.root / "consumer.sv", source(8, false));
    files.write(files.root / "design.f", "leaf.sv\nstable.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto cached = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(cached);
    auto library = cached->options.get<server::TrustedUvmImport>()->library;
    REQUIRE(library);
    auto package = library->compilation->getPackage("stable");
    auto& generic = package->find("Box")->as<ast::GenericClassDefSymbol>();
    const auto specializations = generic.numSpecializations();
    const auto bytes = library->compilation->getTotalBytesAllocated();
    auto fixedType = &library->compilation->getPackage("leaf")
                          ->find("state_t")
                          ->as<ast::Type>()
                          .getCanonicalType();
    auto nativeConfig = config;
    nativeConfig.experimentalScopeSemanticCache = false;
    Indexer nativeIndexer;
    ClientHarness nativeClient;
    auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                            nativeConfig, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(native);
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    cached->openDocument(uri, source(8, false), 0, true);
    native->openDocument(uri, source(8, false), 0, true);
    for (int version = 0; version < 24; version++) {
        const bool broken = version % 4 == 2;
        const int width = version % 4 == 1 ? 64 : (broken ? 16 : 8);
        lsp::DidChangeTextDocumentParams change{
            .textDocument = {.version = version + 1, .uri = uri},
            .contentChanges = {
                lsp::TextDocumentContentChangeWholeDocument{.text = source(width, broken)}}};
        cached->onDocDidChange(change);
        native->onDocDidChange(change);
        const auto& body = cached->comp->getInstancesOfModule("top").front()->body;
        auto& actual = body.getCompilation();
        auto& expected = native->comp->getInstancesOfModule("top").front()->body.getCompilation();
        const auto& diagnostics = actual.getSemanticDiagnostics();
        CHECK(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }) ==
              broken);
        CHECK(DiagnosticEngine::reportAll(cached->sm, diagnostics) ==
              DiagnosticEngine::reportAll(native->sm, expected.getSemanticDiagnostics()));
        const auto& box = body.find("b")
                              ->as<ast::ValueSymbol>()
                              .getType()
                              .getCanonicalType()
                              .as<ast::ClassType>();
        CHECK(&box.getCompilation() == &actual);
        const auto& packet = box.find("value")
                                 ->as<ast::ValueSymbol>()
                                 .getType()
                                 .getCanonicalType()
                                 .as<ast::ClassType>();
        REQUIRE(packet.find(broken ? "other" : "field"));
        CHECK(packet.find(broken ? "other" : "field")
                  ->as<ast::ValueSymbol>()
                  .getType()
                  .getBitWidth() == unsigned(width));
        CHECK(&box.find("state")->as<ast::ValueSymbol>().getType().getCanonicalType() == fixedType);
        CHECK(actual.getPackage("stable") == package);
        CHECK(generic.numSpecializations() == specializations);
        CHECK(library->compilation->getTotalBytesAllocated() == bytes);
    }
}

TEST_CASE("Fixed compilation-unit namespaces retain class and helper identity across edits",
          "[scope-semantic][scope-unit-declarations]") {
    const bool byPackage = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{.maxMiB = 64};
    if (byPackage)
        config.frozenSources.value()->packages = std::vector<std::string>{"fixed_imports"};
    else
        config.frozenSources.value()->instances = std::vector<std::string>{"top.u"};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
package fixed_imports;
  typedef logic [3:0] imported_word_t;
  typedef int imported_int_t;
endpackage
import fixed_imports::*;
import fixed_imports::*;
import fixed_imports::imported_int_t;
typedef struct packed { logic [7:0] bits; } word_t;
localparam int OFFSET=3;
int fixed_global;
function automatic int bump(input int x); return x+OFFSET; endfunction
class Base;
  word_t value;
  function int read(); return bump(value.bits); endfunction
endclass
class Trace #(type T=int) extends Base;
  T item;
  extern function int get();
endclass
function int Trace::get(); return bump(item); endfunction
module leaf(input logic a, output wire y); assign y=a; endmodule
module stable(input logic a, output wire y);
  Base base; Trace #(int) trace;
  initial begin trace=new; base=trace; end
  leaf child(a,y);
endmodule
)");
    auto source = [](int value, bool error) {
        return fmt::format(
            "module top; logic a,y; stable u(a,y); imported_word_t w; imported_int_t v; Base base; "
            "Trace#(byte) trace; localparam int V=bump({}); "
            "initial begin trace=new; base=trace; {} end endmodule\n",
            value, error ? "missing_user_symbol=1;" : "fixed_global=V;");
    };
    files.write(files.root / "consumer.sv", source(0, false));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    auto setting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    REQUIRE(library->hasUnitDeclarations);
    auto unit = library->compilation->getCompilationUnits().front();
    auto base = unit->find("Base");
    auto generic = unit->find("Trace");
    REQUIRE(base);
    REQUIRE(generic);
    const auto specializations = generic->as<ast::GenericClassDefSymbol>().numSpecializations();
    const auto ownerBytes = library->compilation->getTotalBytesAllocated();
    const auto uri = URI::fromFile(files.root / "consumer.sv");
    for (int version = 1; version <= 12; ++version) {
        const bool error = version == 5;
        if (version == 1)
            driver->openDocument(uri, source(version, error), version, true);
        else
            driver->onDocDidChange({.textDocument = {.version = version, .uri = uri},
                                    .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                                        .text = source(version, error)}}});
        auto compilation = driver->getDocument(uri)->getAnalysis()->getCompilation();
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        INFO("version=" << version);
        INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
        CHECK(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }) == error);
        bool found = false;
        for (auto currentUnit : compilation->getCompilationUnits()) {
            if (auto symbol = currentUnit->find("Base")) {
                CHECK(symbol == base);
                CHECK(currentUnit->find("Trace") == generic);
                CHECK(currentUnit->find("word_t") == unit->find("word_t"));
                CHECK(currentUnit->find("bump") == unit->find("bump"));
                found = true;
            }
        }
        CHECK(found);
        CHECK(generic->as<ast::GenericClassDefSymbol>().numSpecializations() == specializations);
        CHECK(library->compilation->getTotalBytesAllocated() == ownerBytes);
        CHECK(driver->options.get<server::TrustedUvmImport>()->library == library);
        auto nativeConfig = config;
        nativeConfig.experimentalScopeSemanticCache = false;
        Indexer nativeIndexer;
        ClientHarness nativeClient;
        auto native = server::ServerDriver::createFromFileLists(nativeIndexer, nativeClient,
                                                                nativeConfig, {"design.f"},
                                                                files.root.string(), nullptr, true);
        REQUIRE(native);
        native->openDocument(uri, source(version, error), version, true);
        auto& expectedCompilation =
            native->comp->getInstancesOfModule("top").front()->body.getCompilation();
        CHECK(
            DiagnosticEngine::reportAll(driver->sm, diagnostics) ==
            DiagnosticEngine::reportAll(native->sm, expectedCompilation.getSemanticDiagnostics()));
    }
}

TEST_CASE("Independent bodies retain inherited bind flags beside mutable errors",
          "[scope-semantic][scope-error-bind]") {
    const int scenario = GENERATE(0, 1, 2);
    const bool fixedError = scenario == 1;
    const bool insideBind = scenario == 2;
    CAPTURE(scenario);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(
        files.root / "fixed.sv",
        fixedError
            ? "module stable #(parameter int W=0); if(W) initial missing_fixed=1; endmodule\n"
            : "module stable(input logic a, output wire y); assign y=a; endmodule\n");
    std::string source = fixedError
                             ? "module monitor; endmodule bind top monitor observer(); module top; "
                               "stable #(.W(1)) u(); endmodule\n"
                             : "module monitor; endmodule bind top monitor observer(); module top; "
                               "logic a,y; stable u(a,y); initial missing_user=1; endmodule\n";
    if (insideBind)
        source.replace(source.find("bind top"), 8, "bind stable");
    files.write(files.root / "consumer.sv", source);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cacheSetting = driver->options.get<server::ScopeBodyImport>();
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    REQUIRE(cacheSetting);
    auto cache = cacheSetting->cache.lock();
    REQUIRE(cache);
    auto make = [&](bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source, driver->sm, "error-consumer.sv", "", driver->options));
        (void)compilation->getSemanticDiagnostics();
        return compilation;
    };
    for (int edit = 0; edit < 4; ++edit) {
        auto current = make(false);
        auto native = make(true);
        REQUIRE(native->hasIssuedErrors());
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        const auto& body =
            current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        CHECK(body.flags.has(ast::InstanceFlags::TargetedByBind));
        if (edit)
            CHECK(current->isImportedInstanceBody(body) == (!fixedError && !insideBind));
        current->offerInstanceBodies(current);
    }
    CHECK((cache->status().hits > 0) == (!fixedError && !insideBind));
}

TEST_CASE("Explicit unit lookups cannot be hidden by package-local names",
          "[scope-semantic][scope-unit-shadow]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
package api_pkg;
  function automatic int helper(int x); return x+1; endfunction
endpackage
import api_pkg::*;
package fixed_pkg;
  function automatic int helper(int x); return x+2; endfunction
  localparam int N=$unit::helper(3);
endpackage
module stable(output wire [31:0] y); assign y=fixed_pkg::N; endmodule
)");
    files.write(files.root / "consumer.sv", "import \"DPI-C\" function int helper(int x);\n"
                                            "module top; wire [31:0] y; stable u(y); endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    REQUIRE(library->hasUnitDeclarations);
    auto fixedValue = library->compilation->getPackage("fixed_pkg")->find("N");
    REQUIRE(fixedValue);
    CHECK(fixedValue->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 4);
    CHECK_FALSE(driver->hasCompatibleTrustedNamespace());
}

TEST_CASE("Closed ancestor type arguments retain nominal identity without old consumers",
          "[scope-semantic][scope-type-closure]") {
    const bool enumeration = GENERATE(false, true);
    INFO(enumeration);
    const bool trace = GENERATE(false, true);
    INFO(trace);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    auto provider = std::string(R"(
module stable #(parameter type T=logic)(input T a, output T y);
 localparam int SIZE=$bits(T);
 assign y=a;
)");
    if (trace) {
        provider = R"(
class frozen_packet #(parameter type P=logic, parameter P MASK=P'('0));
 P data;
 function new(P value); data=value; endfunction
 function P read(); return data; endfunction
endclass
)" + provider;
        provider += R"(
 T pending[$];
 task automatic record();
   frozen_packet #(.P(T)) item;
   pending.push_back(a);
   item=new(pending.pop_front());
   if(pending.size()) pending.delete();
   $display("%0t %h", $time, item.read());
 endtask
 initial record();
)";
    }
    files.write(files.root / "fixed.sv", provider + "endmodule\n");
    auto source = [&](int edit, int width = 8, bool alternate = false) {
        auto first =
            enumeration
                ? "typedef enum logic[7:0] {FIRST=1, SECOND=2} first_t;"
                : fmt::format(
                      "typedef struct packed {{logic [{}:0] payload; logic valid;}} first_t;",
                      width - 1);
        auto second =
            enumeration
                ? "typedef enum logic[7:0] {OTHER_FIRST=1, OTHER_SECOND=2} second_t;"
                : fmt::format(
                      "typedef struct packed {{logic [{}:0] payload; logic valid;}} second_t;",
                      width - 1);
        return fmt::format("module top; {} {} localparam int EDIT={}; {} a,y; "
                           "stable #(.T({})) u(.*); endmodule\n",
                           first, second, edit, alternate ? "second_t" : "first_t",
                           alternate ? "second_t" : "first_t");
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    auto cache = std::make_shared<server::ScopeBodyCache>(library, 64 * 1024 * 1024,
                                                          std::vector<std::string>{},
                                                          std::vector<std::string>{"top.u"});
    std::string extraSource;
    bool shiftLine = false;
    bool shiftMember = false;
    auto make = [&](int edit, int width = 8, bool alternate = false, bool native = false) {
        auto options = driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto result = std::make_shared<ast::Compilation>(options);
        REQUIRE(server::importTrustedUvm(*result, driver->sm, options));
        if (native)
            result->setInstanceBodyReuseHooks({}, {});
        auto oldBuffer = driver->sm.readSource(files.root / "consumer.sv").value();
        auto text = source(edit, width, alternate) + extraSource;
        if (shiftLine)
            text.replace(text.find("module top;"), 11, "module\ntop;");
        if (shiftMember)
            text.replace(text.find(" payload;"), 9, "\npayload;");
        SmallVector<char> bytes;
        bytes.insert(bytes.end(), text.begin(), text.end());
        bytes.push_back('\0');
        auto buffer = driver->sm.replaceBuffer(oldBuffer.id, std::move(bytes));
        result->addSyntaxTree(syntax::SyntaxTree::fromBuffer(buffer, driver->sm, options));
        (void)result->getSemanticDiagnostics();
        return result;
    };
    auto first = make(0);
    first->offerInstanceBodies(first);
    INFO(rfl::json::write(cache->status()));
    REQUIRE(cache->status().owners == 1);
    std::weak_ptr<ast::Compilation> oldCompilation = first;
    std::weak_ptr<syntax::SyntaxTree> oldSyntax = first->getSyntaxTrees().front();
    first.reset();
    CHECK(oldCompilation.expired());
    CHECK(oldSyntax.expired());
    auto repeated = make(1), native = make(1, 8, false, true);
    CHECK(repeated->hasImportedInstanceBodies());
    auto argument = [](ast::Compilation& compilation) -> const ast::Type& {
        const auto& top = compilation.getRoot().topInstances.front()->body;
        const auto& instance = top.find("u")->as<ast::InstanceSymbol>();
        return instance.body.find("T")->as<ast::TypeParameterSymbol>().targetType.getType();
    };
    for (unsigned flags = 0; flags < 16; ++flags) {
        ast::TypePrinter actual, expected;
        actual.options.printAKA = expected.options.printAKA = flags & 1;
        actual.options.skipTypeDefs = expected.options.skipTypeDefs = flags & 2;
        actual.options.skipScopedTypeNames = expected.options.skipScopedTypeNames = flags & 4;
        actual.options.anonymousTypeStyle = expected.options.anonymousTypeStyle =
            flags & 8 ? ast::TypePrintingOptions::FriendlyName
                      : ast::TypePrintingOptions::SystemName;
        actual.append(argument(*repeated));
        expected.append(argument(*native));
        CAPTURE(flags);
        CHECK(actual.toString() == expected.toString());
    }
    CHECK(DiagnosticEngine::reportAll(driver->sm, repeated->getSemanticDiagnostics()) ==
          DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
    auto sourcePosition = [&](const ast::Symbol& symbol) {
        auto location = driver->sm.getFullyOriginalLoc(symbol.location);
        return fmt::format("{}:{}:{}", driver->sm.getFullPath(location.buffer()).string(),
                           driver->sm.getLineNumber(location),
                           driver->sm.getColumnNumber(location));
    };
    const auto& actualType = argument(*repeated).getCanonicalType();
    const auto& expectedType = argument(*native).getCanonicalType();
    CHECK(sourcePosition(actualType) == sourcePosition(expectedType));
    if (!enumeration) {
        const auto& actual = actualType.as<ast::PackedStructType>();
        const auto& expected = expectedType.as<ast::PackedStructType>();
        REQUIRE(actual.find("payload"));
        REQUIRE(expected.find("payload"));
        CHECK(sourcePosition(*actual.find("payload")) == sourcePosition(*expected.find("payload")));
        REQUIRE(actual.find("payload")->getSyntax());
        CHECK(actual.find("payload")->getSyntax()->toString() ==
              expected.find("payload")->getSyntax()->toString());
    }
    analysis::AnalysisOptions analysisOptions{.flags = analysis::AnalysisFlags::CheckUnused |
                                                       analysis::AnalysisFlags::CheckShadow};
    analysis::AnalysisManager actualAnalysis(analysisOptions), expectedAnalysis(analysisOptions);
    repeated->freeze();
    actualAnalysis.analyze(*repeated);
    repeated->unfreeze();
    native->freeze();
    expectedAnalysis.analyze(*native);
    native->unfreeze();
    CHECK(DiagnosticEngine::reportAll(driver->sm, actualAnalysis.getDiagnostics()) ==
          DiagnosticEngine::reportAll(driver->sm, expectedAnalysis.getDiagnostics()));
    shiftLine = true;
    auto relocated = make(2), nativeRelocated = make(2, 8, false, true);
    CHECK_FALSE(relocated->hasImportedInstanceBodies());
    CHECK(DiagnosticEngine::reportAll(driver->sm, relocated->getSemanticDiagnostics()) ==
          DiagnosticEngine::reportAll(driver->sm, nativeRelocated->getSemanticDiagnostics()));
    shiftLine = false;
    CHECK(make(2)->hasImportedInstanceBodies());
    if (!enumeration) {
        shiftMember = true;
        CHECK_FALSE(make(2)->hasImportedInstanceBodies());
        shiftMember = false;
        CHECK(make(2)->hasImportedInstanceBodies());
    }
    for (const auto& bind : {"bind stable audit probe();", "bind top.u audit probe();"}) {
        extraSource = std::string("module audit; initial missing_audit=1; endmodule ") + bind;
        auto bound = make(2), expected = make(2, 8, false, true);
        CHECK_FALSE(bound->hasImportedInstanceBodies());
        CHECK(DiagnosticEngine::reportAll(driver->sm, bound->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, expected->getSemanticDiagnostics()));
        extraSource.clear();
        CHECK(make(2)->hasImportedInstanceBodies());
    }
    if (!enumeration) {
        auto resized = make(2, 9);
        CHECK_FALSE(resized->hasImportedInstanceBodies());
        auto expected = make(2, 9, false, true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, resized->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, expected->getSemanticDiagnostics()));
    }
    auto changedOrigin = make(3, 8, true);
    CHECK_FALSE(changedOrigin->hasImportedInstanceBodies());
    auto expected = make(3, 8, true, true);
    CHECK(DiagnosticEngine::reportAll(driver->sm, changedOrigin->getSemanticDiagnostics()) ==
          DiagnosticEngine::reportAll(driver->sm, expected->getSemanticDiagnostics()));
}

TEST_CASE("Captured fields keep native hover and declaration targets across edits",
          "[scope-semantic][scope-type-closure-hover]") {
    const bool macro = GENERATE(false, true);
    const bool forwarded = GENERATE(false, true);
    const auto macroView = GENERATE(Config::HoverConfig::MacroView::source,
                                    Config::HoverConfig::MacroView::expanded,
                                    Config::HoverConfig::MacroView::both);
    CAPTURE(macro, forwarded, int(macroView));
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv",
                "module stable #(parameter type T=logic)(input T a,output T y); "
                "T local_copy; assign local_copy=a; assign y=local_copy; endmodule\n");
    const std::string shape = "struct packed {logic [7:0] payload; logic valid;}";
    const std::string declaration = "typedef " + shape + " packet_t; ";
    const std::string prefix =
        forwarded ? (macro ? "`define SHAPE_DATA " + shape +
                                 "\nmodule top #(parameter type packet_t=`SHAPE_DATA); "
                           : "module top #(parameter type packet_t=" + shape + "); ")
                  : (macro ? "`define DECL_DATA " + declaration + "\nmodule top; `DECL_DATA\n"
                           : "module top; " + declaration);
    const std::string original =
        prefix +
        "packet_t a,y; stable #(.T(packet_t)) u(.*); wire [7:0] result=u.local_copy.payload; "
        "localparam int EDIT=0; endmodule\n";
    files.write(files.root / "consumer.sv", original);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    struct Harness : ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::string> native;
    for (bool enabled : {false, true}) {
        Config config;
        config.build = "design.f";
        config.flags = "--single-unit --threads 1 --top top";
        config.experimentalScopeSemanticCache = enabled;
        config.hovers.value().macroView = macroView;
        config.frozenSources = Config::FrozenSourcesConfig{
            .instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
        files.write(files.root / ".slang/server.json", rfl::json::write(config));
        Harness server(lsp::InitializeParams{
            .capabilities = {},
            .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(files.root),
                                                       .name = "closed-fields"}}}});
        REQUIRE(server.m_driver->comp);
        REQUIRE(server.m_driver->comp->setActiveInstance("top.u"));
        auto document = server.openFile("consumer.sv");
        auto fixedDocument = server.openFile("fixed.sv");
        for (int edit = 1; edit <= 3; ++edit) {
            auto text = original;
            text.replace(text.find("EDIT=0"), 6, fmt::format("EDIT={}", edit));
            document.replaceAll(text);
            document.publishChanges();
            auto cursor = document.before("payload; localparam");
            auto hover = document.getHoverAt(cursor.m_offset);
            REQUIRE(hover);
            auto completions = cursor.getResolvedCompletions();
            CHECK(completions.size() == 2);
            auto info = document.getDefinitionInfoAt(cursor.m_offset);
            REQUIRE(info);
            auto actual = rfl::json::write(*hover) +
                          rfl::json::write(info->getDefinitionLspLinks());
            CHECK(actual.find("__slang_scope_cache") == std::string::npos);
            if (enabled)
                CHECK(actual == native.at(edit - 1));
            else
                native.push_back(actual);
        }
        if (enabled) {
            auto cache = server.m_driver->options.get<server::ScopeBodyImport>()->cache.lock();
            REQUIRE(cache);
            CHECK(cache->status().hits >= 3);
            CHECK(cache->status().owners == 1);
            CHECK(cache->status().publications == 1);
            CHECK(cache->status().retainedRoots == std::vector<std::string>{"top.u"});
        }
    }
}

TEST_CASE("Independent nominal captures cannot overwrite a current declaration identity",
          "[scope-semantic][scope-type-closure-owners]") {
    const bool classScoped = GENERATE(false, true);
    CAPTURE(classScoped);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv",
                "module stable #(parameter type T=logic)(input T a,output T y); "
                "assign y=a; endmodule\n");
    auto source = [&](int edit) {
        auto declarations = classScoped
                                ? "class C #(parameter W=8); typedef struct packed {logic[W-1:0] "
                                  "data;} value_t; endclass typedef C#(8)::value_t packet_t;"
                                : "typedef struct packed {logic[7:0] data;} packet_t;";
        return fmt::format("module top; {} packet_t a,b,c; "
                           "stable #(.T(packet_t)) u(.a(a),.y(b)),v(.a(b),.y(c)); "
                           "localparam int EDIT={}; endmodule\n",
                           declarations, edit);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.u", "top.v"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library = setting->library;
    auto cache = std::make_shared<server::ScopeBodyCache>(
        library, 64 * 1024 * 1024, std::vector<std::string>{},
        std::vector<std::string>{"top.u", "top.v"});
    auto make = [&](int edit, bool native = false) {
        auto options = driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto compilation = std::make_shared<ast::Compilation>(options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        auto old = driver->sm.readSource(files.root / "consumer.sv").value();
        auto text = source(edit);
        SmallVector<char> bytes(text.begin(), text.end());
        bytes.push_back('\0');
        auto buffer = driver->sm.replaceBuffer(old.id, std::move(bytes));
        compilation->addSyntaxTree(syntax::SyntaxTree::fromBuffer(buffer, driver->sm, options));
        (void)compilation->getSemanticDiagnostics();
        return compilation;
    };
    auto first = make(0);
    REQUIRE_FALSE(first->hasIssuedErrors());
    first->offerInstanceBodies(first);
    CHECK(cache->status().owners == (classScoped ? 0 : 2));
    auto current = make(1), expected = make(1, true);
    CHECK_FALSE(current->hasIssuedErrors());
    CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
          DiagnosticEngine::reportAll(driver->sm, expected->getSemanticDiagnostics()));
    CHECK(cache->status().hits == (classScoped ? 0 : 1));
    analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                               analysis::AnalysisFlags::CheckShadow};
    analysis::AnalysisManager actualAnalysis(options), expectedAnalysis(options);
    current->freeze();
    actualAnalysis.analyze(*current);
    current->unfreeze();
    expected->freeze();
    expectedAnalysis.analyze(*expected);
    expected->unfreeze();
    CHECK(DiagnosticEngine::reportAll(driver->sm, actualAnalysis.getDiagnostics()) ==
          DiagnosticEngine::reportAll(driver->sm, expectedAnalysis.getDiagnostics()));
}

TEST_CASE("Configured syntax replay has an independent budget and invalidates edited prefixes",
          "[scope-semantic][configured-syntax-prefix]") {
    // Disabled, zero budget, bounded default, finite refusal, explicit unlimited
    // over a small or zero budget, and the unlimited default.
    const int mode = GENERATE(0, 1, 2, 3, 4, 5, 6);
    const int editedInput = GENERATE(0, 1, 2);
    const bool directRoot = editedInput == 1;
    const bool laterOpenRoot = editedInput == 2;
    INFO(mode);
    INFO(editedInput);
    INFO(directRoot);
    LibraryWorkspace files;
    Config config;
    CHECK_FALSE(config.experimentalSyntaxPrefixCache.value());
    CHECK_FALSE(config.syntaxPrefixBudgetMiB());
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.experimentalSyntaxPrefixCache = mode != 0;
    const bool unlimited = mode == 0 || mode >= 4;
    const bool largePrefix = mode == 3 || mode == 4 || mode == 6;
    if (mode == 1 || mode == 5)
        config.syntaxPrefixCacheMaxMiB = 0;
    if (mode == 3 || mode == 4)
        config.syntaxPrefixCacheMaxMiB = 1;
    if (mode == 2 || mode == 4 || mode == 5)
        config.syntaxPrefixCacheUnlimited = unlimited;
    const auto limit = config.syntaxPrefixBudgetMiB();
    CHECK(bool(limit) == !unlimited);
    CHECK(rfl::json::read<Config>(rfl::json::write(config)).value().syntaxPrefixBudgetMiB() == limit);
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"fixed_pkg"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", "package fixed_pkg; class Base; endclass endpackage\n");
    auto sharedSource = [&](int macro) {
        std::string text = "`pragma protect begin\npackage shared_pkg; class C;\n";
        if (largePrefix)
            for (int i = 0; i < 12000; ++i)
                text += "int member_" + std::to_string(i) + ";\n";
        text += "endclass endpackage\n`pragma protect end\n`define SHARED_VALUE " +
                std::to_string(macro) + "\n";
        return text;
    };
    files.write(files.root / "shared.sv", sharedSource(7));
    auto text = [=](int value) {
        return std::string(directRoot ? "module top;" : "class C;") +
               " shared_pkg::C obj; localparam int V=`SHARED_VALUE+" +
               std::to_string(value) + "; int added_" + std::to_string(value) +
               (directRoot ? "; endmodule\n" : "; endclass\n");
    };
    files.write(files.root / "user.svh", text(0));
    files.write(files.root / "user.sv", directRoot ? text(0) :
                "package user_pkg;\n`include \"user.svh\"\n"
                "endpackage\nmodule top; user_pkg::C obj; endmodule\n");
    const std::string otherText = "module other; localparam int Value = 3; endmodule\n";
    if (laterOpenRoot)
        files.write(files.root / "other.sv", otherText);
    files.write(files.root / "design.f", laterOpenRoot
        ? "fixed.sv\nshared.sv\nuser.sv\nother.sv\n" : "fixed.sv\nshared.sv\nuser.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto uri = URI::fromFile(files.root / (directRoot ? "user.sv" : "user.svh"));
    driver->openDocument(uri, text(0), 1, true);
    if (laterOpenRoot)
        driver->openDocument(URI::fromFile(files.root / "other.sv"), otherText, 1, true);
    auto boundaryScans = [&] {
        auto status = driver->scopeLibraryStatus().to_object().value()
                          .at("syntaxReplay").to_object().value();
        return rfl::from_generic<uint64_t>(status.at("boundaryScans")).value();
    };
    const auto beforeBoundary = boundaryScans();
    auto verify = [&](int version, int value, int expected) {
        driver->onDocDidChange({.textDocument = {.version = version, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text(value)}}});
        auto compilation = driver->getDocument(uri)->getAnalysis()->getCompilation();
        const ast::Symbol* parameter = nullptr;
        if (directRoot) {
            REQUIRE(compilation->getRoot().topInstances.size() == 1);
            parameter = compilation->getRoot().topInstances.front()->body.find("V");
        }
        else {
            REQUIRE(compilation->getPackage("user_pkg"));
            auto cls = compilation->getPackage("user_pkg")->find("C");
            REQUIRE(cls);
            parameter = cls->as<ast::ClassType>().find("V");
        }
        REQUIRE(parameter);
        CHECK(parameter->as<ast::ParameterSymbol>().getValue().integer().as<int>() == expected);
        CHECK(compilation->getSemanticDiagnostics().empty());
    };
    verify(2, 1, 8);
    if (mode == 2) {
        driver->onDocDidChange({.textDocument = {.version = 3, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text(2)}}});
        lsp::RequestContext request("test/syntax-prefix", lsp::ID_t{1});
        bool reached = false;
        request.setCheckpointObserverForTesting([&](std::string_view where) {
            if (where == "during disposable syntax parsing") {
                reached = true;
                request.cancel();
            }
        });
        CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(request), lsp::RequestCancelled);
        REQUIRE(reached);
        const auto cancelled = rfl::json::write(driver->scopeLibraryStatus());
        CHECK(cancelled.find("\"cachedRoots\":0") != std::string::npos);
        lsp::RequestContext late("test/syntax-prefix-late", lsp::ID_t{2});
        bool beforeCommit = false;
        late.setCheckpointObserverForTesting([&](std::string_view where) {
            if (where == "before syntax prefix cache commit") {
                beforeCommit = true;
                late.cancel();
            }
        });
        CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(late), lsp::RequestCancelled);
        REQUIRE(beforeCommit);
        const auto afterLateCancel = rfl::json::write(driver->scopeLibraryStatus());
        CHECK(afterLateCancel.find("\"cachedRoots\":0") != std::string::npos);
        CHECK(afterLateCancel.find("\"pendingRoots\":2") != std::string::npos);
    }
    verify(4, 2, 9);
    if (mode == 2 || mode == 3 || mode == 4 || mode == 6)
        CHECK(boundaryScans() > beforeBoundary);
    auto status = rfl::json::write(driver->scopeLibraryStatus());
    INFO(status);
    const auto syntaxReplay = status.find("\"syntaxReplay\":");
    REQUIRE(syntaxReplay != std::string::npos);
    const auto syntaxStatus = std::string_view(status).substr(syntaxReplay);
    CHECK(syntaxStatus.find(unlimited ? "\"budgetUnlimited\":true" : "\"budgetUnlimited\":false") !=
          std::string_view::npos);
    const auto budgetBytes = limit.value_or(0) * 1024 * 1024;
    CHECK(syntaxStatus.find("\"budgetBytes\":" + std::to_string(budgetBytes) + ",") !=
          std::string_view::npos);
    if (mode == 2 || mode >= 4) {
        CHECK(status.find("\"cachedRoots\":2") != std::string::npos);
        CHECK(status.find("\"hits\":1") != std::string::npos);
        CHECK(syntaxStatus.find("\"refusals\":0") != std::string_view::npos);
        driver->prepareForContextRetirement(true);
        const auto retired = rfl::json::write(driver->scopeLibraryStatus());
        CHECK(retired.find("\"cachedRoots\":0") != std::string::npos);
        CHECK(retired.find("\"pendingRoots\":0") != std::string::npos);
        CHECK(retired.find("\"chargedBytes\":0") != std::string::npos);
        verify(5, 3, 10);
        verify(6, 4, 11);
        CHECK(rfl::json::write(driver->scopeLibraryStatus()).find("\"cachedRoots\":2") !=
              std::string::npos);
        const auto sharedUri = URI::fromFile(files.root / "shared.sv");
        driver->openDocument(sharedUri, sharedSource(13), 7, true);
        verify(8, 5, 18);
        auto changed = rfl::json::write(driver->scopeLibraryStatus());
        CHECK(changed.find("\"cachedRoots\":0") != std::string::npos);
    }
    else {
        CHECK(status.find("\"cachedRoots\":0") != std::string::npos);
        CHECK(status.find("\"pendingRoots\":0") != std::string::npos);
        if (mode == 3)
            CHECK(status.find("\"refusals\":1") != std::string::npos);
    }
}

TEST_CASE("An independent syntax checkpoint witnesses its ordered project inputs",
          "[scope-semantic][configured-syntax-prefix][independent-syntax-prefix]") {
    const bool newGlobMatch = GENERATE(false, true);
    const auto route = GENERATE(std::string_view("scope"), std::string_view("native"),
                                std::string_view("native startup"));
    CAPTURE(route);
    const bool startup = route == "native startup";
    LibraryWorkspace files;
    Config config;
    config.experimentalCooperativeAnalysis = true;
    config.experimentalSyntaxPrefixCache = true;
    config.experimentalMethodBodyQueries = startup;
    if (route == "scope") {
        config.experimentalScopeSemanticCache = true;
        config.frozenSources = Config::FrozenSourcesConfig{
            .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    }
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    config.inputSources = std::vector<Config::InputSource>{
        {(files.root / "server.json").string(), "{}\n"}};
    files.write(files.root / "server.json", "{}\n");
    files.write(files.root / "fixed.sv", "module stable; endmodule\n");
    const std::string firstRoot = "`define SHARED_VALUE 7\npackage shared_pkg; endpackage\n";
    files.write(files.root / "extras/a.sv", firstRoot);
    files.write(files.root / "values.svh", "`define SUFFIX_ADDEND 0\n");
    const auto text = [](int value) {
        return "`include \"values.svh\"\n"
               "module top; stable inst(); localparam int V=`SHARED_VALUE+`SUFFIX_ADDEND+" +
               std::to_string(value) + "; endmodule\n";
    };
    files.write(files.root / "user.sv", text(0));
    files.write(files.root / "tail.sv", "package after_user; endpackage\n");
    files.write(files.root / "design.f", "extras/*.sv\nfixed.sv\nuser.sv\ntail.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto status = [&] { return rfl::json::write(driver->scopeLibraryStatus()); };
    REQUIRE((status().find("\"prepared\":true") != std::string::npos) == (route == "scope"));
    REQUIRE((status().find("\"startupJournalPending\":true") != std::string::npos) == startup);
    if (route != "scope")
        driver->openDocument(URI::fromFile(files.root / "extras/a.sv"), firstRoot, 1, true);
    const auto uri = URI::fromFile(files.root / "user.sv");
    driver->openDocument(uri, text(0), 1, true);
    auto edit = [&](int value) {
        driver->onDocDidChange({.textDocument = {.version = value + 1, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text(value)}}});
    };
    auto verify = [&](int expected) {
        REQUIRE(driver->getDocument(uri)->getAnalysis());
        const auto design = driver->comp->createActiveDesignContext({});
        auto& compilation = design.getAnalysis().compilation;
        REQUIRE(compilation.getRoot().topInstances.size() == 1);
        auto value = compilation.getRoot().topInstances.front()->body.find("V");
        REQUIRE(value);
        CHECK(value->as<ast::ParameterSymbol>().getValue().integer().as<int>() == expected);
        CHECK(compilation.getSemanticDiagnostics().empty());
    };
    if (!startup) {
        edit(1);
        verify(8);
        REQUIRE(status().find("\"pendingRoots\":2") != std::string::npos);
    }
    const int firstReuse = startup ? 1 : 2;
    edit(firstReuse);
    lsp::RequestContext cancelled("test/independent-syntax-prefix", lsp::ID_t{1});
    cancelled.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == "before syntax prefix cache commit")
            cancelled.cancel();
    });
    CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(cancelled), lsp::RequestCancelled);
    CHECK(status().find("\"cachedRoots\":0") != std::string::npos);
    CHECK(status().find(startup ? "\"startupJournalPending\":true" : "\"pendingRoots\":2") !=
          std::string::npos);
    verify(7 + firstReuse);
    REQUIRE(status().find("\"cachedRoots\":2") != std::string::npos);
    REQUIRE(status().find("\"hits\":1") != std::string::npos);
    auto changeInput = [&] {
        if (newGlobMatch)
            files.write(files.root / "extras/b.sv", "package newly_matched; endpackage\n");
        else
            files.write(files.root / "server.json", "{\"flags\": \"--top top\"}\n");
    };
    edit(3);
    lsp::RequestContext changed("test/independent-syntax-suffix", lsp::ID_t{2});
    bool changedDuringParse = false;
    if (route == "scope") {
        changed.setCheckpointObserverForTesting([&](std::string_view where) {
            if (where == "before scoped native suffix witness" && !changedDuringParse) {
                changedDuringParse = true;
                changeInput();
            }
        });
    }
    else
        changeInput();
    CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(changed), lsp::RequestFailed);
    CHECK(changedDuringParse == (route == "scope"));
    CHECK(driver->hasStaleSyntaxPrefixInputs());
    CHECK(status().find("\"cachedRoots\":0") != std::string::npos);
    CHECK(driver->getDocument(uri)->getText().starts_with(text(3)));
}

TEST_CASE("Syntax prefix witness failures refuse stale native inputs and preserve editor recovery",
          "[scope-semantic][syntax-prefix-input-change]") {
    const int mode = GENERATE(0, 1, 2); // changed bytes, same-byte alias, new negative lookup
    INFO(mode);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.experimentalSyntaxPrefixCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"fixed_pkg"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", "package fixed_pkg; endpackage\n");
    files.write(files.root / "first/value.svh", "localparam int N=7;\n");
    files.write(files.root / "second/value.svh", "localparam int N=7;\n");
    fs::create_directory_symlink(files.root / "first", files.root / "alias");
    files.write(files.root / "shared.sv", "package shared_pkg;\n`include \"alias/value.svh\"\nendpackage\n");
    auto text = [](int value) { return "module top; localparam int V=shared_pkg::N+" +
        std::to_string(value) + "; int added_" + std::to_string(value) + "; endmodule\n"; };
    files.write(files.root / "user.sv", text(0));
    files.write(files.root / "design.f", "fixed.sv\nshared.sv\nuser.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto uri = URI::fromFile(files.root / "user.sv");
    driver->openDocument(uri, text(0), 1, true);
    if (mode == 2)
        REQUIRE_FALSE(driver->sm.readSource(files.root / "later.svh"));
    auto edit = [&](int value) {
        driver->onDocDidChange({.textDocument = {.version = value + 1, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text(value)}}});
    };
    edit(1);
    REQUIRE(driver->getDocument(uri)->getAnalysis());
    edit(2);
    REQUIRE(driver->getDocument(uri)->getAnalysis());
    REQUIRE(rfl::json::write(driver->scopeLibraryStatus()).find("\"cachedRoots\":2") !=
            std::string::npos);
    if (mode == 0)
        files.write(files.root / "first/value.svh", "localparam int N=11;\n");
    else if (mode == 1) {
        fs::remove(files.root / "alias");
        fs::create_directory_symlink(files.root / "second", files.root / "alias");
    }
    else
        files.write(files.root / "later.svh", "newly available\n");
    edit(3);
    CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(), lsp::RequestFailed);
    const auto failed = rfl::json::write(driver->scopeLibraryStatus());
    INFO(failed);
    CHECK(failed.find("\"witnessFailures\":1") != std::string::npos);
    CHECK(failed.find("\"cachedRoots\":0") != std::string::npos);
    CHECK(failed.find("\"pendingRoots\":0") != std::string::npos);
    CHECK(driver->hasStaleSyntaxPrefixInputs());
    CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(), lsp::RequestFailed);
    // The ordinary recovery path constructs a fresh manager and preserves the
    // unsaved editor document, rather than parsing through stale failed lookups.
    auto fresh = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), driver.get(), true);
    REQUIRE(fresh);
    CHECK(fresh->getDocument(uri)->getText().starts_with(text(3)));
    auto compilation = fresh->getDocument(uri)->getAnalysis()->getCompilation();
    REQUIRE(compilation->getRoot().topInstances.size() == 1);
    CHECK(compilation->getRoot().topInstances.front()->body.find("V")
              ->as<ast::ParameterSymbol>().getValue().integer().as<int>() == (mode == 0 ? 14 : 10));
}

TEST_CASE("Bundled UVM resumes native syntax across macro refusal with witnessed inputs",
          "[uvm-library][bundled-uvm][bundled-native-syntax]") {
    const bool lineMapping = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.uvm = Config::UvmConfig{.useBundled = true};
    config.experimentalUvmPrefixCache = true;
    config.experimentalSyntaxPrefixCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const auto prefix = [&](int value) {
        return std::string(lineMapping ? "`line 40 \"mapped.sv\" 0\n"
                                       : "`pragma protect begin\n") +
            "package stable; localparam int N=" + std::to_string(value) + "; endpackage\n" +
            (lineMapping ? "" : "`pragma protect end\n");
    };
    auto text = [](int offset, bool overrideMacro) {
        return std::string(overrideMacro ? "`undef uvm_info\n" : "") +
            "module top;\n"
            "`ifdef uvm_info\nlocalparam int M=100;\n"
            "`else\nlocalparam int M=200;\n`endif\n"
            "localparam int V=stable::N+M+" + std::to_string(offset) + ";\nendmodule\n";
    };
    files.write(files.root / "stable.sv", prefix(7));
    files.write(files.root / "user.sv", text(0, false));
    files.write(files.root / "design.f", "stable.sv\nuser.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto uri = URI::fromFile(files.root / "user.sv");
    driver->openDocument(uri, text(0, false), 1, true);
    auto edit = [&](int version, bool overrideMacro) {
        driver->onDocDidChange({.textDocument = {.version = version, .uri = uri},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{
                .text = text(version, overrideMacro)}}});
    };
    auto status = [&](std::string_view name) {
        const auto fields = driver->scopeLibraryStatus().to_object().value()
                                .at("syntaxReplay").to_object().value();
        return rfl::from_generic<size_t>(fields.at(std::string(name))).value();
    };
    auto verify = [&](server::ServerDriver& current, int expected) {
        auto compilation = current.getDocument(uri)->getAnalysis()->getCompilation();
        REQUIRE(compilation->getRoot().topInstances.size() == 1);
        auto* value = compilation->getRoot().topInstances.front()->body.find("V");
        REQUIRE(value);
        CHECK(value->as<ast::ParameterSymbol>().getValue().integer().as<int>() == expected);
    };

    edit(2, false);
    verify(*driver, 109);
    REQUIRE(status("pendingRoots") == 2);
    edit(3, true);
    if (!lineMapping) {
        lsp::RequestContext request("test/bundled-native-suffix", lsp::ID_t{1});
        bool reached = false;
        request.setCheckpointObserverForTesting([&](std::string_view where) {
            if (where == "before bundled native suffix witness") {
                reached = true;
                request.cancel();
            }
        });
        CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(request), lsp::RequestCancelled);
        REQUIRE(reached);
    }
    verify(*driver, 210);
    CHECK(status("cachedRoots") == (lineMapping ? 0 : 2));
    if (lineMapping) {
        CHECK(status("hits") == 0);
        return;
    }
    REQUIRE(status("hits") > 0);
    edit(4, false);
    lsp::RequestContext obsolete("test/bundled-native-obsolete", lsp::ID_t{2});
    bool superseded = false;
    obsolete.setCheckpointObserverForTesting([&](std::string_view where) {
        if (!superseded && where == "before bundled native suffix witness") {
            superseded = true;
            edit(5, true);
        }
    });
    CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(obsolete), lsp::RequestFailed);
    REQUIRE(superseded);
    CHECK_FALSE(driver->hasStaleSyntaxPrefixInputs());
    verify(*driver, 212);
    edit(6, false);
    verify(*driver, 113);

    files.write(files.root / "stable.sv", prefix(11));
    edit(7, true);
    CHECK_THROWS_AS(driver->getDocument(uri)->getAnalysis(), lsp::RequestFailed);
    CHECK(driver->hasStaleSyntaxPrefixInputs());
    CHECK(status("cachedRoots") == 0);
    auto fresh = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), driver.get(), true);
    REQUIRE(fresh);
    CHECK(fresh->getDocument(uri)->getText().starts_with(text(7, true)));
    verify(*fresh, 218);
}

TEST_CASE("The server reloads failed syntax inputs without a watcher event or lost editor text",
          "[scope-semantic][syntax-prefix-input-change][syntax-prefix-server-recovery]") {
    const int mode = GENERATE(0, 1, 2);
    INFO(mode);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", "package fixed_pkg; endpackage\n");
    fs::create_directories(files.root / "first");
    if (mode != 2)
        files.write(files.root / "first/value.svh", "localparam int N=7;\n");
    files.write(files.root / "second/value.svh", "localparam int N=7;\n");
    fs::create_directory_symlink(files.root / "first", files.root / "alias");
    files.write(files.root / "shared.sv", mode == 2 ?
        "package shared_pkg;\n`include \"value.svh\"\nendpackage\n" :
        "package shared_pkg;\n`include \"alias/value.svh\"\nendpackage\n");
    auto text = [](int value) { return "module top; localparam int V=shared_pkg::N+" +
        std::to_string(value) + "; int added_" + std::to_string(value) + "; endmodule\n"; };
    files.write(files.root / "user.sv", text(0));
    files.write(files.root / "design.f", "fixed.sv\nshared.sv\nuser.sv\n");
    files.write(files.root / ".slang/server.json", R"({
        "indexingThreads":1,"build":"design.f",
        "flags":"--single-unit --threads 1 --top top +incdir+first +incdir+second",
        "experimentalScopeSemanticCache":true,"experimentalCooperativeAnalysis":true,
        "experimentalSyntaxPrefixCache":true,
        "frozenSources":{"packages":["fixed_pkg"],"maxMiB":64}})");
    ServerHarness harness(lsp::InitializeParams{.workspaceFolders = {{
        lsp::WorkspaceFolder{.uri = URI::fromFile(files.root), .name = "syntax-recovery"}}}});
    const auto uri = URI::fromFile(files.root / "user.sv");
    harness.onDocDidOpen({.textDocument = {.uri = uri, .languageId = "systemverilog",
                                          .version = 1, .text = text(0)}});
    auto edit = [&](int value) {
        harness.SlangServer::onDocDidChange(
            {.textDocument = {.version = value + 1, .uri = uri},
             .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text(value)}}});
    };
    const lsp::HoverParams hover{.textDocument = {.uri = uri},
        .position = {0, uint32_t(text(0).find(" V=") + 1)}};
    edit(1); REQUIRE(harness.getDocHover(hover));
    edit(2); REQUIRE(harness.getDocHover(hover));
    REQUIRE(rfl::json::write(harness.m_driver->scopeLibraryStatus()).find("\"cachedRoots\":2") !=
            std::string::npos);
    std::weak_ptr<syntax::SyntaxTree> previousTree =
        harness.m_driver->getDocument(uri)->getCachedSyntaxTree();
    REQUIRE_FALSE(previousTree.expired());
    if (mode == 1) {
        fs::remove(files.root / "alias");
        fs::create_directory_symlink(files.root / "second", files.root / "alias");
    }
    else
        files.write(files.root / "first/value.svh", "localparam int N=11;\n");
    edit(3);
    CHECK_THROWS_AS(harness.getDocHover(hover), lsp::RequestFailed);
    REQUIRE(harness.m_driver->hasStaleSyntaxPrefixInputs());
    const auto* previous = harness.m_driver.get();
    lsp::RequestContext cancelled("test/syntax-input-recovery", lsp::ID_t{7});
    bool candidateComplete = false;
    cancelled.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == "before retirement commit") {
            candidateComplete = true;
            cancelled.cancel();
        }
    });
    CHECK_THROWS_AS(harness.getDocHover(hover, cancelled), lsp::RequestCancelled);
    REQUIRE(candidateComplete);
    CHECK(harness.m_driver.get() == previous);
    CHECK(harness.m_driver->hasStaleSyntaxPrefixInputs());
    CHECK(harness.m_driver->getDocument(uri)->getText().starts_with(text(3)));
    REQUIRE(harness.getDocHover(hover));
    CHECK(harness.m_driver.get() != previous);
    CHECK(previousTree.expired());
    CHECK_FALSE(harness.m_driver->hasStaleSyntaxPrefixInputs());
    CHECK(harness.m_driver->getDocument(uri)->getText().starts_with(text(3)));
    auto compilation = harness.m_driver->getDocument(uri)->getAnalysis()->getCompilation();
    REQUIRE(compilation->getRoot().topInstances.size() == 1);
    CHECK(compilation->getRoot().topInstances.front()->body.find("V")
              ->as<ast::ParameterSymbol>().getValue().integer().as<int>() == (mode == 1 ? 10 : 14));
}

TEST_CASE("Fixed string parameters preserve escaped bytes and detach current caller inputs",
          "[scope-semantic][scope-body-string-parameters]") {
    const bool nested = GENERATE(false, true);
    CAPTURE(nested);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const std::string parameters = R"(#(parameter string NAME="default",
        parameter string ITEMS[2]='{"first","second"}, parameter type T=string)
        (output wire [31:0] y); T label=NAME; )";
    std::string fixed = "module stable " + parameters;
    if (nested)
        fixed += "child #(.NAME(NAME),.ITEMS(ITEMS),.T(T)) nested(y); endmodule\n"
                 "module child " + parameters;
    fixed += "assign y=NAME.len()+ITEMS[0].len()+ITEMS[1].len(); endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    const std::vector<std::string> names{"", "same", "sAme", "quotes\"\\\n\t", "\303\251",
                                        "same", ""};
    auto source = [&](int variant) {
        // The SV string result drops a zero byte, so this override equals the empty literal.
        const auto value = variant == 6 ? "$sformatf(\"%c\",0)" : quoteSVString(names[variant]);
        return "module top; localparam string CURRENT=" + value +
               "; wire[31:0] y; stable #(.NAME(CURRENT),.ITEMS('{CURRENT," +
               quoteSVString(variant == 5 ? "TAIL" : "tail") + "}),"
               ".T(string)) u(y); endmodule\n";
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    int previous = -1;
    for (int variant : {0, 0, 1, 1, 5, 5, 2, 2, 3, 3, 4, 4, 6, 6, 0, 0}) {
        CAPTURE(variant);
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(variant), driver->sm, "string-consumer.sv", "", driver->options));
            INFO(DiagnosticEngine::reportAll(driver->sm, compilation->getSemanticDiagnostics()));
            CAPTURE(native);
            REQUIRE_FALSE(compilation->hasIssuedErrors());
            return compilation;
        };
        auto current = make(false), native = make(true);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getAllDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getAllDiagnostics()));
        const auto& body = current->getRoot().topInstances.front()->body.find("u")
                               ->as<ast::InstanceSymbol>().body;
        const auto imported = current->getImportedInstanceBodyPaths();
        CHECK((std::ranges::find(imported, "top.u") != imported.end()) ==
              current->isImportedInstanceBody(body));
        const auto& value = body.find("NAME")->as<ast::ParameterSymbol>();
        const auto& nativeBody = native->getRoot().topInstances.front()->body.find("u")
                                     ->as<ast::InstanceSymbol>().body;
        CHECK(nativeBody.find("NAME")->as<ast::ParameterSymbol>().getValue().str() == names[variant]);
        CHECK(value.getValue().str() == names[variant]);
        CHECK(body.find("ITEMS")->as<ast::ParameterSymbol>().getValue().elements()[1].str() ==
              (variant == 5 ? "TAIL" : "tail"));
        if (previous == variant)
            CHECK(current->isImportedInstanceBody(body));
        if (current->isImportedInstanceBody(body)) {
            REQUIRE(value.getInitializer());
            CHECK_FALSE(value.getDeclaredType()->getInitializerSyntax());
            ast::EvalContext context(ast::ASTContext(body, ast::LookupLocation::max));
            CHECK(value.getInitializer()->eval(context).str() == names[variant]);
        }
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                   analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actual(options), expected(options);
        current->freeze(); actual.analyze(*current); current->unfreeze();
        native->freeze(); expected.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, actual.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, expected.getDiagnostics()));
        current->offerInstanceBodies(current);
        previous = variant;
    }
    CHECK(cache->status().hits >= 6);
    CHECK(cache->status().publications >= 5);
}

TEST_CASE("Frozen interface handle flows close complete prototypes without adding design instances",
          "[scope-semantic][scope-body-interface-handles]") {
    const std::string mode = GENERATE("direct", "relay", "external", "prototype-external",
                                      "external-method", "consumer-store", "consumer-before",
                                      "provider-store", "provider-consumer", "provider-external-method",
                                      "provider-assertion-error", "provider-assertion-expression",
                                      "provider-assertion-multiple", "provider-external-bits");
    const bool reusable = mode == "direct" || mode == "relay" || mode == "consumer-store" ||
                          mode == "provider-store" || mode == "provider-consumer" ||
                          mode == "provider-assertion-error" || mode == "provider-assertion-multiple";
    CAPTURE(mode);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    std::string fixed = R"(
interface bus_if #(parameter int WIDTH=4);
 logic[WIDTH-1:0] data;
)";
    fixed += mode == "provider-external-bits"
                 ? "logic[$bits($root.top.mutable_value)-1:0] mirror;\n"
                 : "logic[$bits(data)-1:0] mirror;\n";
    fixed += R"(
 function automatic int width(); )";
    if (mode == "provider-assertion-error" || mode == "provider-assertion-multiple")
        fixed += "$assertoff(0,\"top.u\"); $asserton(0,\"top.u\"); ";
    if (mode == "provider-assertion-expression")
        fixed += "$assertoff($root.top.mutable_value,\"top.u\"); ";
    fixed += "return WIDTH";
    if (mode == "external-method" || mode == "provider-external-method")
        fixed += "+$root.top.mutable_value";
    fixed += R"(; endfunction
endinterface
package handle_store;
 class Store #(type T=bit);
   static T value;
   static function void set(input T item); value=item; endfunction
   static function T get(); return value; endfunction
 endclass
)";
    if (mode.starts_with("provider-"))
        fixed += "typedef Store#(virtual bus_if#(4)) prebuilt_t;\n";
    if (mode == "provider-assertion-multiple")
        fixed += "typedef Store#(virtual bus_if#(8)) prebuilt_other_t;\n";
    fixed += R"(endpackage
module stable #(parameter int WIDTH=4);
 bus_if#(WIDTH) local_if();
)";
    const std::string type = "virtual bus_if#(" +
                             std::string(mode == "prototype-external"
                                             ? "consumer_pkg::WIDTH" : "WIDTH") + ")";
    if (mode == "provider-assertion-multiple")
        fixed += "bus_if#(8) other_if(); initial handle_store::Store#(virtual bus_if#(8))::set(other_if); ";
    fixed += "virtual bus_if#(WIDTH) relay; initial begin ";
    if (mode == "relay")
        fixed += "relay=local_if; ";
    fixed += "handle_store::Store#(" + type + ")::set(" +
             (mode == "external" ? "$root.top.external" :
              mode == "relay" ? "relay" : "local_if") + "); ";
    if (mode == "relay")
        fixed += "relay=handle_store::Store#(" + type + ")::get(); "
                 "$display(relay.width(),relay.data); ";
    fixed += "end endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    auto source = [&](int width) {
        const int actualWidth = mode == "prototype-external" ? 4 : width;
        const auto call = fmt::format("initial handle_store::Store#(virtual bus_if#({}))"
                                      "::set(external);", actualWidth);
        return fmt::format("package consumer_pkg; parameter int WIDTH=4, MARKER={}; endpackage "
                           "module top; int mutable_value; bus_if#({}) external(); "
                           "{} stable#(.WIDTH({})) u(); {} endmodule\n", width, actualWidth,
                           mode == "consumer-before" ? call : "", actualWidth,
                           mode == "consumer-store" || mode == "provider-consumer" ? call : "");
    };
    files.write(files.root / "consumer.sv", source(4));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    int previous = 0;
    for (int width : {4, 4, 8, 8, 4, 4}) {
        CAPTURE(width);
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(width), driver->sm, "interface-flow-consumer.sv", "", driver->options));
            compilation->getSemanticDiagnostics();
            return compilation;
        };
        auto current = make(false), native = make(true);
        if (mode.starts_with("provider-assertion-"))
            CHECK(std::ranges::any_of(current->getSemanticDiagnostics(),
                                     [](const auto& diagnostic) { return diagnostic.isError(); }));
        CHECK(DiagnosticEngine::reportAll(driver->sm,current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm,native->getSemanticDiagnostics()));
        auto paths = [](ast::Compilation& compilation) {
            std::vector<std::string> result;
            auto visitor = ast::makeVisitor([&](auto& self, const ast::InstanceSymbol& instance) {
                result.push_back(instance.getHierarchicalPath());
                self.visitDefault(instance);
            });
            compilation.getRoot().topInstances.front()->body.visit(visitor);
            std::ranges::sort(result);
            return result;
        };
        CHECK(paths(*current) == paths(*native));
        const auto& body = current->getRoot().topInstances.front()->body.find("u")
                               ->as<ast::InstanceSymbol>().body;
        const auto imports = current->getImportedInstanceBodyPaths();
        CHECK((std::ranges::find(imports, "top.u") != imports.end()) ==
              current->isImportedInstanceBody(body));
        if (width == previous)
            CHECK(current->isImportedInstanceBody(body) ==
                  reusable);
        if (mode == "consumer-store" || mode == "consumer-before" || mode == "provider-consumer") {
            auto identities = [](ast::Compilation& compilation) {
                std::vector<const ast::SubroutineSymbol*> result;
                auto visitor = ast::makeVisitor([&](auto&, const ast::CallExpression& call) {
                    if (!call.isSystemCall() && call.getSubroutineName() == "set") {
                        auto symbol = std::get<0>(call.subroutine);
                        if (std::ranges::find(result, symbol) == result.end())
                            result.push_back(symbol);
                    }
                });
                compilation.getRoot().topInstances.front()->body.visit(visitor);
                return result.size();
            };
            CHECK(identities(*current) == identities(*native));
        }
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                   analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actual(options), expected(options);
        current->freeze(); actual.analyze(*current); current->unfreeze();
        native->freeze(); expected.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm,actual.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm,expected.getDiagnostics()));
        current->offerInstanceBodies(current);
        previous=width;
    }
    const auto roots = cache->status().retainedRoots;
    // The pool can prepare a valid owner even when an earlier native class
    // prevents this consumer from borrowing it. Only imports above prove reuse.
    CHECK((std::ranges::find(roots, "top.u") != roots.end()) ==
          (reusable || mode == "provider-store" || mode == "consumer-before"));
}

TEST_CASE("Argument dependency contracts reuse numeric and memory binders without executing IO",
          "[scope-semantic][scope-body-argument-contract]") {
    const auto implementation = GENERATE(
        std::string("int seed=1; always_comb y=int'($urandom(seed));"),
        std::string("always_comb y=int'($urandom_range(7,0));"),
        std::string("int words[]; initial words='{3{1}}; always_comb y=a+words.size();"),
        std::string("int fd; initial fd=$fseek(0,0,0); always_comb y=a+fd;"),
        std::string("initial begin: work_block if(a) disable work_block; y=a; end"),
        std::string("always_comb y=$rtoi($sqrt($itor(a)));"),
        std::string("always_comb y=$rtoi($ln($exp($itor(a))));"),
        std::string("always_comb y=$rtoi($pow($itor(a),2.0));"),
        std::string("always_comb y=$rtoi($bitstoreal($realtobits($itor(a))));"),
        std::string("always_comb y=$rtoi($bitstoshortreal($shortrealtobits(shortreal'(a))));"),
        std::string("localparam int N=$rtoi($sqrt(16.0)); always_comb y=a+N;"),
        std::string("logic [7:0] mem[0:3]; initial begin "
                    "$readmemh(\"scope-reuse-never-execute.hex\",mem); "
                    "$readmemb(\"scope-reuse-never-execute.bin\",mem,0,3); "
                    "$writememh(\"scope-reuse-never-execute.hex\",mem); "
                    "$writememb(\"scope-reuse-never-execute.bin\",mem); "
                    "$sreadmemh(mem,0,3,\"AA BB CC DD\"); "
                    "$sreadmemb(mem,0,3,\"00000001\"); end always_comb y=int'(mem[a[1:0]]);"));
    INFO(implementation);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
                "module stable(input int a, output int y); " + implementation + " endmodule\n");
    auto source = [](int edit) {
        return fmt::format("module top; int a,y; localparam int EDIT={}; stable u(.*); endmodule\n",
                           edit);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int edit : {0, 1, 0}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(edit), driver->sm, "argument-user.sv", "", driver->options));
            const auto& diagnostics = compilation->getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
            REQUIRE_FALSE(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
            return compilation;
        };
        auto current = make(false), native = make(true);
        auto& body = current->getRoot().topInstances.front()->body.find("u")
                         ->as<ast::InstanceSymbol>().body;
        CHECK(current->isImportedInstanceBody(body) == (edit != 0 || cache->status().publications > 0));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze(); am.analyze(*current); current->unfreeze();
        native->freeze(); nm.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        current->offerInstanceBodies(current);
        REQUIRE(cache->status().publications > 0);
    }
    CHECK(cache->status().hits >= 2);
    CHECK_FALSE(std::filesystem::exists(files.root / "scope-reuse-never-execute.hex"));
    CHECK_FALSE(std::filesystem::exists(files.root / "scope-reuse-never-execute.bin"));
}

TEST_CASE("Folded hierarchy selectors close value and control dependencies",
          "[scope-semantic][scope-folded-lookup-indices]") {
    const std::string origin=GENERATE("local","fixed","mutable");
    CAPTURE(origin);
    LibraryWorkspace files;
    const auto index=origin=="local" ? "IDX" : origin=="fixed" ? "fixed_index::I" : "consumer_pkg::I";
    files.write(files.root/"fixed.sv",
        std::string(origin=="fixed" ? "package fixed_index; localparam int I=1; endpackage\n" : "")+
        "module stable #(parameter int IDX=1)(input int a, output int y); "
        "for(genvar i=0;i<2;i++) begin:g localparam int V=10+i; "
        "initial begin:work #1; end end " +
        "wire signed [31:0] SELECTED=g["+index+"].V; "
        "initial disable g["+index+"].work; assign y=a+SELECTED; endmodule\n");
    auto user=[](int i) {
        return fmt::format("package consumer_pkg; parameter int I={}; endpackage\n"
                           "module top; int a,y; stable #(.IDX({})) u(.*); endmodule\n",i,i);
    };
    files.write(files.root/"consumer.sv",user(1));
    files.write(files.root/"design.f","fixed.sv\nconsumer.sv\n");
    struct Result {int value;std::vector<std::string> semantic,flow;};
    std::vector<Result> expected;
    for (bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=origin=="fixed" ? std::vector<std::string>{"fixed_index"} : std::vector<std::string>{},
            .modules = std::vector<std::string>{"stable"}};
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),"--single-unit --threads 1 --timescale 1ns/1ps --top top"}};
        Indexer indexer;ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                               files.root.string(),nullptr,true);
        REQUIRE(driver);
        if(enabled) REQUIRE(driver->options.get<server::TrustedUvmImport>());
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,user(1),0,true);
        for (int edit=0;edit<4;++edit) {
            const int i=1-edit%2;
            driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=user(i)}}});
            driver->comp->prepareDiagnostics({});
            const auto& roots=driver->comp->getInstancesOfModule("top");
            REQUIRE(roots.size()==1);
            const auto& body=roots.front()->body.find("u")->as<ast::InstanceSymbol>().body;
            auto& compilation=body.getCompilation();
            const auto& diagnostics=compilation.getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm,diagnostics));
            REQUIRE_FALSE(std::ranges::any_of(diagnostics,[](const auto& d) { return d.isError(); }));
            const auto initializer=body.find("SELECTED")->as<ast::NetSymbol>().getInitializer();
            REQUIRE(initializer);
            const auto target=initializer->getSymbolReference();
            REQUIRE(target);
            REQUIRE(target->kind==ast::SymbolKind::Parameter);
            const int value=target->as<ast::ParameterSymbol>().getValue().integer().as<int>().value();
            CHECK(value==10+(origin=="fixed" ? 1 : i));
            Result result{value,diagnosticMessages(driver->sm,compilation.getSemanticDiagnostics()),{}};
            analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
            analysis::AnalysisManager manager(opts);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            result.flow=diagnosticMessages(driver->sm,manager.getDiagnostics());
            if(enabled) {
                CHECK(result.value==expected.at(edit).value);
                CHECK(result.semantic==expected.at(edit).semantic);
                CHECK(result.flow==expected.at(edit).flow);
                // Each new root parameterization first produces a certified
                // owner during diagnostics; repeats must actually reuse it.
                if(edit>=2 || origin=="mutable")
                    CHECK(compilation.isImportedInstanceBody(body)==(origin!="mutable"));
            }
            else expected.push_back(std::move(result));
        }
    }
}

TEST_CASE("Retained net inout boundaries bind current connections and preserve analysis",
          "[scope-semantic][scope-body-inout-boundary]") {
    const auto port = GENERATE(std::string("inout tri [3:0] io"),
                               std::string("inout wire [3:0] io"));
    INFO(port);
    const auto implementation = GENERATE(
        std::string("assign io=enable ? 4'b1010 : 4'bzzzz;"),
        std::string("bufif1 #(1,2,3) b[3:0](io,4'b1010,enable);"));
    INFO(implementation);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", "module stable(" + port +
                ", input logic enable, output wire [3:0] seen); "
                + implementation + " assign seen=io; endmodule\n");
    auto source = [](int edit) {
        return fmt::format("module top; tri [3:0] first,second; wire [3:0] seen; "
                           "stable u(.io({}),.enable(1'b{}),.seen(seen)); endmodule\n",
                           edit ? "second" : "first", edit);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int edit : {0, 1, 0}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(edit), driver->sm, "inout-user.sv", "", driver->options));
            auto& diagnostics = compilation->getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
            REQUIRE_FALSE(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
            return compilation;
        };
        auto current = make(false), native = make(true);
        const auto& instance = current->getRoot().topInstances.front()->body.find("u")
                                   ->as<ast::InstanceSymbol>();
        CHECK(current->isImportedInstanceBody(instance.body) == (cache->status().publications > 0));
        CHECK(instance.getPortConnections().front()->getExpression()->getSymbolReference()->name ==
              (edit ? "second" : "first"));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze(); am.analyze(*current); current->unfreeze();
        native->freeze(); nm.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        current->offerInstanceBodies(current);
        REQUIRE(cache->status().publications > 0);
    }
    CHECK(cache->status().hits >= 2);
}

TEST_CASE("Rejected fixed tops retain compact child owners beside unrelated mutable tops",
          "[scope-semantic][scope-body-fixed-parent-fallback]") {
    const bool multipleTops = GENERATE(false, true);
    const bool nested = GENERATE(false, true);
    const bool moduleSelector = GENERATE(false, true);
    CAPTURE(multipleTops, nested, moduleSelector);
    const std::string selectedPath = nested ? "top.box" : "dut";
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        moduleSelector
            ? Config::FrozenSourcesConfig{.modules = std::vector<std::string>{"dut"}, .maxMiB = 64}
            : Config::FrozenSourcesConfig{.instances = std::vector<std::string>{selectedPath}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --top ") + (nested ? "top" : "dut") +
             (multipleTops ? " --top consumer" : "")}};
    files.write(files.root / "fixed.sv", R"(
module stable(input logic a, output wire y);
  assign y=a;
endmodule
module dut;
  logic a;
  wire y;
  stable u(a,y);
  initial $printtimescale;
endmodule
)");
    auto source = [&](int edit) {
        return fmt::format("module consumer; localparam int EDIT={}; endmodule\n", edit) +
               (nested ? "module top; dut box(); endmodule\n" : "");
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    auto make = [&](int edit, bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(edit), driver->sm, "multitop-user.sv", "", driver->options));
        auto& diagnostics = compilation->getSemanticDiagnostics();
        INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
        REQUIRE_FALSE(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
        return compilation;
    };
    auto first = make(0, false);
    std::weak_ptr<syntax::SyntaxTree> oldSyntax = first->getSyntaxTrees().front();
    first->offerInstanceBodies(first);
    REQUIRE(cache->status().publications == 1);
    // A top-level selection now retains its original isolated model even
    // for one safe child; contextual selections still use a compact owner.
    CHECK(cache->status().compactPublications == (nested || moduleSelector ? 1 : 0));
    CHECK(cache->status().retainedRoots == std::vector<std::string>{selectedPath + ".u"});
    first.reset();
    CHECK(oldSyntax.expired());
    for (int edit : {1, 2, 0}) {
        auto current = make(edit, false), native = make(edit, true);
        const ast::InstanceSymbol* dut = nullptr;
        for (auto instance : current->getRoot().topInstances)
            if (instance->name == (nested ? "top" : "dut"))
                dut = instance;
        REQUIRE(dut);
        if (nested)
            dut = &dut->body.find("box")->as<ast::InstanceSymbol>();
        CHECK_FALSE(current->isImportedInstanceBody(dut->body));
        CHECK(current->isImportedInstanceBody(dut->body.find("u")->as<ast::InstanceSymbol>().body));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze(); am.analyze(*current); current->unfreeze();
        native->freeze(); nm.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().hits >= 3);
    CHECK(cache->status().owners == 1);
}

TEST_CASE("Attribute metadata closes declaration statement expression and connection values",
          "[scope-semantic][scope-attribute-dependencies]") {
    const std::string attachment=GENERATE("symbol","statement","expression","connection",
                                                "root-instance","root-connection","class-property");
    const std::string origin=GENERATE("local","fixed","mutable");
    CAPTURE(attachment,origin);
    const bool callerAttribute=attachment=="root-instance" || attachment=="root-connection";
    LibraryWorkspace files;
    const std::string dependency=origin=="local" ? "W" : origin=="fixed" ? "fixed_limits::N" : "consumer_pkg::N";
    const std::string attribute="(* stamp="+dependency+" *) ";
    files.write(files.root/"fixed.sv",
        std::string(origin=="fixed" ? "package fixed_limits; localparam int N=9; endpackage\n" : "")+
        "module leaf(input int a,output int y); assign y=a+1; endmodule\n"
        "module stable #(parameter int W=7)(input int a,output int y); "+
        (attachment=="symbol" ? attribute : "")+"wire signed [31:0] q; leaf child("+
        (attachment=="connection" ? attribute : "")+"a,q); "+
        (attachment=="class-property" ? "class C; "+attribute+"int field; endclass C item=new; " : "")+
        (attachment=="class-property" ? "assign y=q+item.field; " : attachment=="statement" ? "always_comb begin "+attribute+"y=q; end " :
         "assign y=q + "+(attachment=="expression" ? attribute : "")+"0; ")+
        "endmodule\n");
    auto user=[&](int n,bool keepAttribute=true) {
        const std::string callerDependency=origin=="local" ? "LOCAL" : dependency;
        const std::string callerStamp="(* stamp="+callerDependency+" *) ";
        return fmt::format("package consumer_pkg; parameter int N={}; endpackage\n"
                           "module top; localparam int LOCAL=7; int a,y; ",n)+
            (attachment=="root-instance" && keepAttribute ? callerStamp : "")+
            "stable dut("+(attachment=="root-connection" && keepAttribute ? callerStamp+"a,y" : ".*")+
            "); endmodule\n";
    };
    files.write(files.root/"consumer.sv",user(7));
    files.write(files.root/"design.f","fixed.sv\nconsumer.sv\n");
    struct Result {std::vector<int> attributes;std::vector<std::string> semantic,flow;};
    std::vector<Result> expected;
    for(bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=origin=="fixed" ? std::vector<std::string>{"fixed_limits"} : std::vector<std::string>{},
            .instances=std::vector<std::string>{"top.dut"}};
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),"--single-unit --threads 1 --top top"}};
        Indexer indexer;ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                               files.root.string(),nullptr,true);
        REQUIRE(driver);
        if(enabled)REQUIRE(driver->options.get<server::TrustedUvmImport>());
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,user(7),0,true);
        for(int edit=0;edit<4;++edit) {
            const int n=edit==1 ? 8 : 7;
            driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=user(n,edit!=3)}}});
            driver->comp->prepareDiagnostics({});
            const auto& tops=driver->comp->getInstancesOfModule("top");
            REQUIRE(tops.size()==1);
            const auto& instance=tops.front()->body.find("dut")->as<ast::InstanceSymbol>();
            const auto& body=instance.body;
            auto& compilation=body.getCompilation();
            const auto& diagnostics=compilation.getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm,diagnostics));
            REQUIRE_FALSE(std::ranges::any_of(diagnostics,[](const auto& d){return d.isError();}));
            Result result{{},diagnosticMessages(driver->sm,diagnostics),{}};
            auto collect=[&](const auto& node) {
                for(const auto attr:compilation.getAttributes(node))
                    if(attr->name=="stamp") {
                        REQUIRE(attr->getValue().isInteger());
                        result.attributes.push_back(attr->getValue().integer().template as<int>().value());
                    }
            };
            auto visitor=ast::makeVisitor([&](auto& self,const auto& node) {
                using T=std::remove_cvref_t<decltype(node)>;
                if constexpr(std::derived_from<T,ast::Symbol> || std::derived_from<T,ast::Statement> ||
                             std::derived_from<T,ast::Expression>)collect(node);
                if constexpr(std::same_as<T,ast::InstanceSymbol>)
                    for(const auto connection:node.getPortConnections())collect(*connection);
                self.visitDefault(node);
            });
            body.visit(visitor);
            collect(instance);
            for(const auto connection:instance.getPortConnections())collect(*connection);
            if(callerAttribute && edit==3)CHECK(result.attributes.empty());
            else {
                REQUIRE(result.attributes.size()==1);
                CHECK(result.attributes.front()==(origin=="local" ? 7 : origin=="fixed" ? 9 : n));
            }
            CHECK(compilation.isImportedInstanceBody(body)==(enabled && (origin!="mutable" || callerAttribute)));
            CHECK(compilation.isImportedInstanceBody(body.find("child")->as<ast::InstanceSymbol>().body)==enabled);
            analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
            analysis::AnalysisManager manager(opts);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            result.flow=diagnosticMessages(driver->sm,manager.getDiagnostics());
            if(enabled) {
                CHECK(result.attributes==expected.at(edit).attributes);
                CHECK(result.semantic==expected.at(edit).semantic);
                CHECK(result.flow==expected.at(edit).flow);
            }
            else expected.push_back(std::move(result));
        }
    }
}

TEST_CASE("Min typ max certification includes selected and unevaluated branches",
          "[scope-semantic][scope-mtm-branches]") {
    const std::string timing=GENERATE("min","typ","max");
    const std::string origin=GENERATE("local","fixed","mutable");
    const int dependencySlot=GENERATE_REF(Catch::Generators::values<int>(
        origin=="local" ? std::initializer_list<int>{0} : std::initializer_list<int>{0,1,2}));
    CAPTURE(timing,origin,dependencySlot);
    LibraryWorkspace files;
    std::vector<std::string> terms={"W","W+1","W+2"};
    if(origin!="local")terms[dependencySlot]=origin=="fixed" ? "fixed_limits::N" : "consumer_pkg::N";
    files.write(files.root/"fixed.sv",
        std::string(origin=="fixed" ? "package fixed_limits; localparam int N=9; endpackage\n" : "")+
        "module stable #(parameter int W=4)(input int a,output int y); localparam int K=("+
        terms[0]+":"+terms[1]+":"+terms[2]+"); assign y=a+K; endmodule\n");
    auto user=[](int n) {
        return fmt::format("package consumer_pkg; parameter int N={}; endpackage\n"
                           "module top; int a,y; stable dut(.*); endmodule\n",n);
    };
    files.write(files.root/"consumer.sv",user(7));
    files.write(files.root/"design.f","fixed.sv\nconsumer.sv\n");
    struct Result {int value;std::vector<std::string> semantic,flow;};
    std::vector<Result> expected;
    for(bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=origin=="fixed" ? std::vector<std::string>{"fixed_limits"} : std::vector<std::string>{},
            .instances=std::vector<std::string>{"top.dut"}};
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),"--single-unit --threads 1 --top top --timing "+timing}};
        Indexer indexer;ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                               files.root.string(),nullptr,true);
        REQUIRE(driver);
        if(enabled)REQUIRE(driver->options.get<server::TrustedUvmImport>());
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,user(7),0,true);
        for(int edit=0;edit<3;++edit) {
            const int n=edit==1 ? 8 : 7;
            driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=user(n)}}});
            driver->comp->prepareDiagnostics({});
            const auto& tops=driver->comp->getInstancesOfModule("top");
            REQUIRE(tops.size()==1);
            const auto& body=tops.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
            auto& compilation=body.getCompilation();
            const auto& diagnostics=compilation.getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm,diagnostics));
            REQUIRE_FALSE(std::ranges::any_of(diagnostics,[](const auto& d){return d.isError();}));
            const int value=body.find("K")->as<ast::ParameterSymbol>().getValue().integer().as<int>().value();
            const int selected=timing=="min" ? 0 : timing=="typ" ? 1 : 2;
            CHECK(value==(origin!="local" && selected==dependencySlot ? (origin=="fixed" ? 9 : n) : 4+selected));
            CHECK(compilation.isImportedInstanceBody(body)==(enabled && origin!="mutable"));
            Result result{value,diagnosticMessages(driver->sm,diagnostics),{}};
            analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
            analysis::AnalysisManager manager(opts);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            result.flow=diagnosticMessages(driver->sm,manager.getDiagnostics());
            if(enabled) {
                CHECK(result.value==expected.at(edit).value);
                CHECK(result.semantic==expected.at(edit).semantic);
                CHECK(result.flow==expected.at(edit).flow);
            }
            else expected.push_back(std::move(result));
        }
    }
}

TEST_CASE("Finite context boundaries preserve reusable children and current diagnostics",
          "[scope-semantic][scope-finite-boundaries]") {
    const std::string boundary=GENERATE("ordinary","randsequence","checker","specify",
                                        "ref-port","clocking-items","assertion-formals");
    CAPTURE(boundary);
    LibraryWorkspace files;
    std::string extra;
    if(boundary=="randsequence")
        extra="initial randsequence(main) main : { }; endsequence ";
    else if(boundary=="checker")
        extra="checker local_check(logic b); endchecker initial local_check probe(a[0]); ";
    else if(boundary=="specify")
        extra="specify specparam T=1; endspecify ";
    else if(boundary=="clocking-items")
        extra="default clocking cb @(posedge clk); input a; endclocking ";
    else if(boundary=="assertion-formals")
        extra="sequence s(bit b); b; endsequence assert property(@(posedge clk) s(a[0])); ";
    files.write(files.root/"fixed.sv",
        "module leaf(input int a,output int y); assign y=a+1; endmodule\n"
        "module stable(input logic clk,"+std::string(boundary=="ref-port" ? "ref" : "input")+
        " int a,output int y); leaf good(.a(a),.y(y)); "+extra+"endmodule\n");
    auto user=[](int edit) {
        return std::string("module top; logic clk; int a,y; stable dut(.*); ")+
            (edit==1 ? "localparam int ADDED=1; " : edit==2 ? "initial missing_user=1; " : "")+
            "endmodule\n";
    };
    files.write(files.root/"consumer.sv",user(0));
    files.write(files.root/"design.f","fixed.sv\nconsumer.sv\n");
    struct Result {std::vector<std::string> semantic,flow;};
    std::vector<Result> expected;
    for(bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{.instances=std::vector<std::string>{"top.dut"}};
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),"--single-unit --threads 1 --timescale 1ns/1ps --top top"}};
        Indexer indexer;ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                               files.root.string(),nullptr,true);
        REQUIRE(driver);
        if(enabled) REQUIRE(driver->options.get<server::TrustedUvmImport>());
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,user(0),0,true);
        for(int edit=0;edit<4;++edit) {
            driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=user(edit)}}});
            driver->comp->prepareDiagnostics({});
            const auto& roots=driver->comp->getInstancesOfModule("top");
            REQUIRE(roots.size()==1);
            const auto& parent=roots.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
            const auto& leaf=parent.find("good")->as<ast::InstanceSymbol>().body;
            auto& compilation=parent.getCompilation();
            const auto& diagnostics=compilation.getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm,diagnostics));
            CHECK(std::ranges::any_of(diagnostics,[](const auto& d) { return d.isError(); })==(edit==2));
            CHECK(compilation.isImportedInstanceBody(parent)==(enabled && boundary=="ordinary"));
            CHECK(compilation.isImportedInstanceBody(leaf)==enabled);
            Result result{diagnosticMessages(driver->sm,diagnostics),{}};
            analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
            analysis::AnalysisManager manager(opts);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            result.flow=diagnosticMessages(driver->sm,manager.getDiagnostics());
            if(enabled) {
                CHECK(result.semantic==expected.at(edit).semantic);
                CHECK(result.flow==expected.at(edit).flow);
                CHECK(driver->comp->hasCurrentModel());
                CHECK(driver->comp->lastModelLibraryImport().status=="imported");
            }
            else expected.push_back(std::move(result));
        }
    }
}

TEST_CASE("Constant dependencies use the same closed semantic rule before and after folding",
          "[scope-semantic][scope-body-constant-closure]") {
    const auto declaration = GENERATE(
        std::string("typedef struct packed { logic [7:0] hi; } limits_t; "
                    "localparam limits_t CFG='{hi:8'd4}; localparam int N=CFG.hi;"),
        std::string("typedef struct packed { int lo; int hi; } limits_t; "
                    "localparam limits_t CFG='{lo:1,hi:4}; localparam int N=CFG.hi;"),
        std::string("typedef struct packed { int lo; int hi; } limits_t; "
                    "localparam limits_t CFG[2]='{'{lo:1,hi:4},'{lo:2,hi:8}}; "
                    "localparam int N=CFG[1].hi;"),
        std::string("typedef enum int {Begin=1, End=4} limits_t; localparam int N=End;"),
        std::string("function automatic int extent(input int x); return x+3; endfunction "
                    "localparam int N=extent(1);"),
        std::string("typedef logic [3:0] word_t; localparam int N=$bits(word_t);"),
        std::string("typedef enum int {Begin=1, End=4} limits_t; "
                    "function automatic int extent(input int x); return x+int'(Begin); "
                    "endfunction localparam int N=extent(int'(End));"));
    INFO(declaration);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", "module stable(input int a, output int y); " + declaration +
                " assign y=a+N; endmodule\n");
    auto source = [](int edit) {
        return fmt::format("module top; int a,y; localparam int EDIT={}; stable u(.*); endmodule\n", edit);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    for (int edit : {0, 1, 0}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(edit), driver->sm, "constant-user.sv", "", driver->options));
            const auto& diagnostics = compilation->getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
            REQUIRE_FALSE(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
            return compilation;
        };
        auto current = make(false), native = make(true);
        auto& body = current->getRoot().topInstances.front()->body.find("u")
                         ->as<ast::InstanceSymbol>().body;
        CHECK(current->isImportedInstanceBody(body) == (cache->status().publications > 0));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze(); am.analyze(*current); current->unfreeze();
        native->freeze(); nm.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        current->offerInstanceBodies(current);
        REQUIRE(cache->status().publications > 0);
    }
    CHECK(cache->status().hits >= 2);
}

TEST_CASE("Mutable module binds invalidate their effect closure while safe siblings reuse",
          "[scope-semantic][scope-body-bind-effects]") {
    const bool importFirst = GENERATE(false, true);
    const bool hierarchical = GENERATE(false, true);
    CAPTURE(importFirst, hierarchical);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"fixed_parent"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", R"(
module clean(input int a, output int y); assign y=a+1; endmodule
module affected(input int a, output int y); assign y=a+2; endmodule
module fixed_parent(input int a, output int y,z);
  clean safe_i(a,y);
  affected changed_i(a,z);
endmodule
)");
    auto source = [hierarchical](int edit) {
        const std::string target = hierarchical
            ? (edit == 2 ? "top.dut.safe_i" : "top.dut.changed_i")
            : (edit == 2 ? "clean" : "affected");
        return fmt::format(
            "module observer #(parameter int N={}); {} endmodule\n"
            "bind {} observer #(.N({})) observation();\n"
            "module top; int a,y,z; fixed_parent dut(a,y,z); endmodule\n",
            edit+1, edit == 3 ? "initial missing_bind_symbol=1;" : "",
            target, edit+2);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto fixed = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(fixed);
    auto cache = std::make_shared<server::ScopeBodyCache>(
        fixed->library, 64 * 1024 * 1024, std::vector<std::string>{},
        std::vector<std::string>{"top.dut"});
    auto make = [&](int edit, bool native) {
        auto options = driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto compilation = std::make_shared<ast::Compilation>(options);
        if (importFirst) {
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, options));
            CHECK(compilation->isInstanceBodyBindContextCompatible());
        }
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(edit), driver->sm, "bind-effect-user.sv", "", options));
        // A query before imports must not leave a stale positive result once
        // those definitions become fixed bind targets.
        if (!importFirst) {
            CHECK(compilation->isInstanceBodyBindContextCompatible() == !hierarchical);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, options));
        }
        CHECK_FALSE(compilation->isInstanceBodyBindContextCompatible());
        if (edit == 4) {
            // A second target added after a cached conflict must also enter
            // every later subtree proof.
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                "bind clean observer observation_two();\n", driver->sm, "extra-bind.sv", "", options));
            CHECK_FALSE(compilation->isInstanceBodyBindContextCompatible());
        }
        if (edit == 5 || edit == 6) {
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                edit == 5 ? "bind top.missing observer unresolved();\n"
                          : "bind affected : top.dut.changed_i, top.missing "
                            "observer observation_two();\n",
                driver->sm, "unresolved-bind.sv", "", options));
            CHECK_FALSE(compilation->isInstanceBodyBindContextCompatible());
        }
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
        CHECK(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }) ==
              (edit == 3 || edit == 5 || edit == 6));
        return compilation;
    };
    bool published = false;
    for (int edit : {0, 1, 2, 3, 4, 5, 6, 0}) {
        INFO(edit);
        auto current = make(edit, false), native = make(edit, true);
        const auto& dut = current->getRoot().topInstances.front()->body.find("dut")
                              ->as<ast::InstanceSymbol>().body;
        const auto& safe = dut.find("safe_i")->as<ast::InstanceSymbol>().body;
        const auto& changed = dut.find("changed_i")->as<ast::InstanceSymbol>().body;
        CHECK_FALSE(current->isImportedInstanceBody(dut));
        CHECK(current->isImportedInstanceBody(safe) ==
              (published && edit != 2 && edit != 4 && edit != 5 &&
               (!hierarchical || edit != 6)));
        CHECK((safe.find("observation") != nullptr) == (edit == 2));
        CHECK((safe.find("observation_two") != nullptr) == (edit == 4));
        CHECK((changed.find("observation") != nullptr) == (edit != 2));
        CHECK((changed.find("observation_two") != nullptr) == (edit == 6));
        if (hierarchical) {
            const auto& nativeSafe = native->getRoot().topInstances.front()->body.find("dut")
                                         ->as<ast::InstanceSymbol>().body.find("safe_i")
                                         ->as<ast::InstanceSymbol>().body;
            CHECK_FALSE(native->isInstanceBodyBindContextCompatible(&nativeSafe));
            CHECK(native->isInstanceBodyBindContextCompatible(&nativeSafe, &nativeSafe) ==
                  (edit != 2 && edit != 4 && edit != 5 && edit != 6));
        }
        const auto& monitor = (edit == 2 ? safe : changed).find("observation")
                                  ->as<ast::InstanceSymbol>().body;
        CHECK(monitor.find("N")->as<ast::ParameterSymbol>().getValue().integer().as<int>() == edit+2);
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze(); am.analyze(*current); current->unfreeze();
        native->freeze(); nm.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        current->offerInstanceBodies(current);
        CHECK(cache->status().publications > 0);
        published = true;
    }
    CHECK(cache->status().hits >= 3);
}

TEST_CASE("Resolved bind changes preserve local diagnostics in unrelated frozen bodies",
          "[scope-semantic][scope-bind-diagnostic-calls]") {
    SourceManager sources;
    auto fixed = std::make_shared<ast::Compilation>();
    fixed->addSyntaxTree(syntax::SyntaxTree::fromText(R"(
module leaf(input logic a); endmodule
module affected(input logic a); endmodule
module stable(input logic a);
  leaf child(a);
  initial if (a) $info("local %m %d", a);
  initial if (a) $warning("local %m %d", a);
  initial if (a) $error("local %m %d", a);
  initial if (a) $fatal(1, "local %m %d", a);
  initial if (a) $stop(1);
  initial if (a) $finish(1);
endmodule
)", sources, "fixed.sv"));
    REQUIRE(std::ranges::none_of(fixed->getSemanticDiagnostics(),
                                 [](const auto& diagnostic) { return diagnostic.isError(); }));

    ast::CompilationOptions options;
    options.topModules.emplace("top");
    auto make = [&](std::string_view bind) {
        auto compilation = std::make_shared<ast::Compilation>(Bag{options});
        for (auto name : {"leaf", "affected", "stable"})
            compilation->importDefinition(fixed, name, sources);
        std::string text = R"(
module top(input logic a);
  stable dut(a);
  affected other(a);
endmodule
)";
        text += bind;
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(text, sources, "consumer.sv"));
        return compilation;
    };
    const auto getDut = [](ast::Compilation& compilation) -> const ast::InstanceBodySymbol& {
        return compilation.getRoot().topInstances.front()->body.find<ast::InstanceSymbol>("dut").body;
    };
    auto owner = make("");
    owner->enableInstanceBodyReferenceTracking(true);
    (void)owner->getSemanticDiagnostics();
    const auto& retained = getDut(*owner);
    REQUIRE(owner->prepareInstanceBodyReuse(retained));
    owner->finishInstanceBodyAdmission();

    const std::string_view target = GENERATE("affected", "stable", "leaf", "top.dut.child");
    CAPTURE(target);
    const auto bind = fmt::format(
        "module observer; initial missing_bind_symbol=1; endmodule\n"
        "bind {} observer observation();\n", target);
    auto current = make(bind);
    bool considered = false;
    bool imported = false;
    current->setInstanceBodyReuseHooks([&](ast::Compilation& candidate,
                                           ast::InstanceBodySymbol& body) {
        if (body.getDefinition().name == "stable") {
            considered = true;
            imported = candidate.tryImportInstanceBody(owner, retained, body);
        }
    }, {});
    auto native = make(bind);
    const auto& diagnostics = current->getSemanticDiagnostics();
    const auto actual = DiagnosticEngine::reportAll(sources, diagnostics);
    CHECK(actual.find("missing_bind_symbol") != std::string::npos);
    CHECK(actual == DiagnosticEngine::reportAll(sources, native->getSemanticDiagnostics()));
    CHECK(considered);
    CHECK(imported == (target == "affected"));
    const auto& dut = getDut(*current);
    CHECK((dut.find("observation") != nullptr) == (target == "stable"));
    const auto& child = dut.find<ast::InstanceSymbol>("child").body;
    CHECK((child.find("observation") != nullptr) == (target == "leaf" || target == "top.dut.child"));
}

TEST_CASE("Resolved definition binds retain an unchanged closed hierarchy",
          "[scope-semantic][scope-definition-bind-equivalence]") {
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", R"(
module observer #(parameter int N=0); endmodule
module affected; endmodule
module stable;
  affected child();
  observer keeper();
  function automatic int increment(input int value);
    return value+1;
  endfunction
  int result;
  assign result=increment(1);
endmodule
)");
    const auto consumer = files.root / "consumer.sv";
    auto source = [](int edit) {
        std::string bind = "bind affected observer #(.N(2)) observation();\n";
        if (edit == 2)
            bind.replace(bind.find("N(2)"), 4, "N(3)");
        else if (edit == 3)
            bind.clear();
        else if (edit == 4)
            bind.insert(0, "\n");
        else if (edit == 6)
            bind = "bind stable observer #(.N(4)) observation();\n";
        return bind + fmt::format("module top; stable dut(); stable peer(); "
                                  "localparam int EDIT={}; endmodule\n", edit);
    };
    files.write(consumer, source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.dut", "top.peer"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    const std::vector<std::string> selectedRoots{"top.dut", "top.peer"};
    CHECK(cache->status().retainedRoots == selectedRoots);
    CHECK(cache->status().owners == 1);
    auto make = [&](int edit, bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        auto buffer = driver->sm.assignQueryText(consumer.string(), source(edit));
        compilation->addSyntaxTree(syntax::SyntaxTree::fromBuffer(buffer, driver->sm,
                                                                 driver->options));
        (void)compilation->getSemanticDiagnostics();
        return compilation;
    };
    for (int edit : {1, 2, 3, 4, 5, 6}) {
        CAPTURE(edit);
        auto current = make(edit, false), native = make(edit, true);
        const auto paths = current->getImportedInstanceBodyPaths();
        CHECK(paths == (edit == 1 || edit == 5 ? selectedRoots : std::vector<std::string>{}));
        // Both roots use the same resolved overlay pair, including edits
        // where the proof finds a changed definition.
        if (edit != 3 && edit != 6)
            CHECK(current->getBodyReuseIndexStats().definitionBindListsCompared == 1);
        const auto& dut = current->getRoot().topInstances.front()->body.find("dut")
                              ->as<ast::InstanceSymbol>().body;
        auto monitor = dut.find("child")->as<ast::InstanceSymbol>().body.find("observation");
        CHECK((monitor != nullptr) == (edit != 3 && edit != 6));
        if (monitor)
            CHECK(monitor->as<ast::InstanceSymbol>().body.find("N")
                      ->as<ast::ParameterSymbol>().getValue().integer().as<int>() ==
                  (edit == 2 ? 3 : 2));
        auto rootMonitor = dut.find("observation");
        CHECK((rootMonitor != nullptr) == (edit == 6));
        if (rootMonitor)
            CHECK(rootMonitor->as<ast::InstanceSymbol>().body.find("N")
                      ->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 4);
        CHECK(diagnosticMessages(driver->sm, current->getSemanticDiagnostics()) ==
              diagnosticMessages(driver->sm, native->getSemanticDiagnostics()));
    }
}

TEST_CASE("Certified bind proof preserves independently closed subtrees",
          "[scope-semantic][scope-certified-bind-footprint]") {
    SourceManager sources;
    auto fixed = std::make_shared<ast::Compilation>();
    fixed->addSyntaxTree(syntax::SyntaxTree::fromText(R"(
module leaf(input logic a, output logic y);
  assign y=a;
endmodule
module branch(input logic a, output logic y);
  logic intermediate;
  leaf u_leaf(a, intermediate);
  function automatic logic identity(input logic value);
    return value;
  endfunction
  assign y=identity(intermediate);
endmodule
module stable(input logic a, output logic y);
  branch u_branch(a,y);
endmodule
)", sources));
    REQUIRE(fixed->getSemanticDiagnostics().empty());
    ast::CompilationOptions options;
    options.topModules.emplace("top");
    const auto make = [&](int revision, bool bindChild) {
        auto compilation = std::make_shared<ast::Compilation>(Bag{options});
        for (auto definition : {"leaf", "branch", "stable"})
            compilation->importDefinition(fixed, definition, sources);
        std::string text = fmt::format(R"(
module top;
  logic a,y;
  stable dut(a,y);
  localparam int EDIT={};
endmodule
module observer #(parameter int VALUE=0); endmodule
bind stable observer outside_probe();
)", revision);
        if (bindChild)
            text += "bind leaf observer #(.VALUE(19)) inside_probe();\n";
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(text, sources, "consumer.sv"));
        return compilation;
    };
    const auto branch = [](ast::Compilation& compilation) -> const ast::InstanceBodySymbol& {
        const auto& top = compilation.getRoot().topInstances.front()->body;
        const auto& stable = top.find<ast::InstanceSymbol>("dut").body;
        return stable.find<ast::InstanceSymbol>("u_branch").body;
    };

    auto owner = make(1, false);
    owner->enableScopedInstanceBodyReferenceTracking({"top.dut.u_branch"});
    const auto& retained = branch(*owner);
    (void)owner->getSemanticDiagnostics();
    REQUIRE(owner->prepareInstanceBodyReuse(retained));
    owner->finishInstanceBodyAdmission();

    for (bool bindChild : {false, true}) {
        CAPTURE(bindChild);
        auto current = make(2, bindChild);
        bool considered = false;
        bool imported = false;
        current->setInstanceBodyReuseHooks([&](ast::Compilation& candidate,
                                               ast::InstanceBodySymbol& body) {
            if (body.getDefinition().name == "branch") {
                considered = true;
                imported = candidate.tryImportInstanceBody(owner, retained, body);
            }
        }, {});
        const auto& diagnostics = current->getSemanticDiagnostics();
        auto native = make(2, bindChild);
        CHECK(diagnosticMessages(sources, diagnostics) ==
              diagnosticMessages(sources, native->getSemanticDiagnostics()));
        CHECK(considered);
        CHECK(imported == !bindChild);
        const auto& leaf = branch(*current).find<ast::InstanceSymbol>("u_leaf").body;
        const auto* observer = leaf.find("inside_probe");
        CHECK((observer != nullptr) == bindChild);
        if (observer) {
            const auto& value = observer->as<ast::InstanceSymbol>().body
                                    .find<ast::ParameterSymbol>("VALUE").getValue();
            CHECK(value.integer().as<int>() == 19);
        }
    }
}

TEST_CASE("Aggregate projection ownership follows the base rather than shared field declarations",
          "[scope-semantic][scope-body-aggregate-provenance]") {
    const auto mode = GENERATE("local", "array", "shared-variable", "outside");
    const std::string kind = mode;
    const bool reusable = kind != "outside";
    INFO(kind);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    std::string fixed = R"(
package shared_types;
  typedef struct { logic en; logic [7:0] count; } record_t;
  record_t shared_record;
endpackage
module stable(input logic a, output int y);
)";
    if (kind == "array")
        fixed += "shared_types::record_t state[2]; always_comb begin "
                 "state[0].en=a; state[0].count=8'd3; state[1]=state[0]; "
                 "y=int'(state[1].en)+state[1].count; end\n";
    else if (kind == "shared-variable")
        fixed += "always_comb begin shared_types::shared_record.en=a; "
                 "shared_types::shared_record.count=8'd3; "
                 "y=int'(shared_types::shared_record.en)+shared_types::shared_record.count; end\n";
    else if (kind == "outside")
        fixed += "always_comb y=int'($root.top.record.en)+$root.top.record.count;\n";
    else
        fixed += "shared_types::record_t state; always_comb begin state.en=a; "
                 "state.count=8'd3; y=int'(state.en)+state.count; end\n";
    fixed += "endmodule\n";
    files.write(files.root / "fixed.sv", fixed);
    auto source = [](int edit) {
        return fmt::format("module top; logic a; int y; shared_types::record_t record; "
                           "initial record.count=8'd{}; stable u(a,y); endmodule\n", edit);
    };
    files.write(files.root / "consumer.sv", source(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    bool published = cache->status().publications > 0;
    for (int edit : {0, 1, 0}) {
        auto make = [&](bool native) {
            auto compilation = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
            if (native)
                compilation->setInstanceBodyReuseHooks({}, {});
            compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(edit), driver->sm, "aggregate-user.sv", "", driver->options));
            const auto& diagnostics = compilation->getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm, diagnostics));
            REQUIRE_FALSE(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
            return compilation;
        };
        auto current = make(false), native = make(true);
        const auto& body = current->getRoot().topInstances.front()->body.find("u")
                               ->as<ast::InstanceSymbol>().body;
        CHECK(current->isImportedInstanceBody(body) == (reusable && published));
        CHECK(DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags = analysis::AnalysisFlags::CheckUnused |
                                                analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(opts), nm(opts);
        current->freeze(); am.analyze(*current); current->unfreeze();
        native->freeze(); nm.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm, am.getDiagnostics()) ==
              DiagnosticEngine::reportAll(driver->sm, nm.getDiagnostics()));
        current->offerInstanceBodies(current);
        CHECK((cache->status().publications > 0) == reusable);
        published = true;
    }
    CHECK((cache->status().hits >= 2) == reusable);
}

TEST_CASE("Declaration preparation reports bound storage and keep final route identity",
          "[scope-semantic][scope-preparation-report-bounds]") {
    server::ScopePreparationReport report;
    const std::string unicode=std::string(159,'a')+"层级";
    report.exclude("first",unicode,unicode);
    REQUIRE(report.refusals.size()==1);
    CHECK(report.refusals.front().sampleDeclarations.front()==std::string(159,'a'));
    CHECK(report.refusals.front().sampleBindings.front()==std::string(159,'a'));
    for (int i=0;i<100;++i) report.exclude("category-"+std::to_string(i),std::string(1000,'b'),
                                         std::to_string(i)+std::string(1000,'b'));
    CHECK(report.refusals.size()==32);
    CHECK(report.samples==8);
    CHECK(report.bindings==8);
    CHECK(report.samplesTruncated);
    size_t count=report.uncategorizedDeclarations;
    for (const auto& item:report.refusals) count+=item.declarations;
    CHECK(count==101);
    const auto bytes=report.chargedBytes();
    for (int i=0;i<10000;++i) report.exclude("overflow",std::string(1000,'c'));
    CHECK(report.chargedBytes()==bytes);
    CHECK(report.excludedDeclarations==10101);
    for (int i=0;i<20;++i) report.attempt("route-"+std::to_string(i),true);
    report.choose("final-route");
    report.commit();
    CHECK(report.attempts.size()==8);
    CHECK(report.attemptsTruncated);
    CHECK(std::ranges::count(report.attempts,"used",&server::ScopePreparationReport::Attempt::outcome)==1);
    CHECK(report.route=="final-route");
    CHECK(rfl::json::read<rfl::Generic>(rfl::json::write(report)));
    report.decline("native-error");
    CHECK(report.refusals.empty());
    CHECK(report.excludedDeclarations==0);
    CHECK(report.bindings==0);
    CHECK(report.route=="native");
    CHECK(std::ranges::none_of(report.attempts,[](const auto& a){return a.outcome=="used";}));
}

TEST_CASE("Successful prefix fallback discards tentative declaration refusals",
          "[scope-semantic][scope-preparation-report-fallback]") {
    LibraryWorkspace files;
    files.write(files.root/"fixed.sv",
        "package settings; parameter int W=4; endpackage\n"
        "module stable(output logic[settings::W-1:0] y); assign y='0; endmodule\n");
    files.write(files.root/"consumer.sv","module top; logic[3:0] y; stable u(.*); endmodule\n");
    files.write(files.root/"design.f","fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache=true;
    config.semanticCacheUnlimited=true;
    config.frozenSources=Config::FrozenSourcesConfig{.instances=std::vector<std::string>{"top.u"}};
    config.flagsByFile=std::vector<Config::FlagSource>{
        {(files.root/"server.json").string(),"--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                          files.root.string(),nullptr,true);
    REQUIRE(driver);
    auto imported=driver->options.get<server::TrustedUvmImport>();
    REQUIRE(imported);
    auto report=imported->library->preparationReport;
    REQUIRE(report);
    CHECK(report->status=="prepared");
    CHECK(report->route=="ordered-prefix");
    CHECK(report->excludedDeclarations==0);
    CHECK(report->refusals.empty());
    CHECK(report->candidateDeclarations==2);
    CHECK(report->preparedDeclarations==2);
    CHECK(std::ranges::any_of(report->attempts,[](const auto& a) {
        return a.route=="rtl-subset" && a.outcome=="not-applicable" && a.category=="no-safe-declarations";
    }));
    CHECK(std::ranges::count(report->attempts,"used",&server::ScopePreparationReport::Attempt::outcome)==1);
    CHECK(imported->library->semanticBytes>=report->chargedBytes());
    const auto publicStatus=rfl::json::write(driver->scopeLibraryStatus());
    CHECK(publicStatus.find("\"preparationReportBytes\":")!=std::string::npos);
    CHECK(publicStatus.find("\"route\":\"ordered-prefix\"")!=std::string::npos);
}

TEST_CASE("A named package checkpoint must match the resolved first-parse boundary",
          "[scope-semantic]") {
    const bool match = GENERATE(false, true);
    LibraryWorkspace files;
    const std::string selected = "package stable_pkg; typedef logic [`WIDTH-1:0] word_t; "
                                 "endpackage\n";
    files.write(files.root / "setup.sv", "`define WIDTH 3\n");
    files.write(files.root / "stable_pkg.sv", match ? selected : "// name hint only\n");
    if (!match)
        files.write(files.root / "definitions.sv", selected);
    files.write(files.root / "consumer.sv", "module top; stable_pkg::word_t value; endmodule\n");
    files.write(files.root / "design.f",
                std::string("setup.sv\nstable_pkg.sv\n") +
                    (match ? "" : "definitions.sv\n") + "consumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"stable_pkg"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto* imported = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(imported);
    CHECK(imported->library->preparationReport->route == "ordered-prefix");
    REQUIRE(driver->driver.syntaxTrees.size() == 1);
    const auto& preparedTrees = imported->library->compilation->getSyntaxTrees();
    REQUIRE(preparedTrees.size() == 1);
    const auto packageDeclaration = [](const auto& tree) {
        for (const auto& [node, _] : tree->getMetadata().nodeMeta)
            if (node->header->name.valueText() == "stable_pkg")
                return node;
        return static_cast<const syntax::ModuleDeclarationSyntax*>(nullptr);
    };
    const auto* original = packageDeclaration(driver->driver.syntaxTrees.front());
    const auto* retained = packageDeclaration(preparedTrees.front());
    REQUIRE(original);
    REQUIRE(retained);
    CHECK((original == retained) == match);
    CHECK(imported->library->compilation->getSemanticDiagnostics().empty());
}

TEST_CASE("A selected RTL subtree can retain its initial ordered prefix",
          "[scope-semantic][scope-subtree-startup-prefix]") {
    const bool cooperative = GENERATE(false, true);
    const bool reuseStartup = GENERATE(false, true);
    const auto middleState = GENERATE(std::string_view("closed"), std::string_view("unchanged"),
                                      std::string_view("edited"));
    CAPTURE(middleState);
    LibraryWorkspace files;
    files.write(files.root / "types.sv", R"(
`define WIDTH 8
package stable_types;
    typedef logic [`WIDTH - 1:0] word_t;
endpackage
)");
    files.write(files.root / "leaf.sv",
                "module leaf(input stable_types::word_t data); endmodule\n");
    const std::string middle = "package middle; localparam int W=5; endpackage\n";
    files.write(files.root / "middle.sv", middle);
    const std::string top = "module top; logic [`WIDTH-1:0] data; leaf u(data); endmodule\n";
    files.write(files.root / "top.sv", top);
    files.write(files.root / "design.f", "types.sv\nleaf.sv\nmiddle.sv\ntop.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = cooperative;
    config.experimentalSyntaxPrefixCache = reuseStartup;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.u"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto* imported = driver->options.get<server::TrustedUvmImport>();
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    REQUIRE(imported);
    REQUIRE(imported->library->packages == std::vector<std::string>{"stable_types"});
    const auto& prepared = imported->library->compilation->getSyntaxTrees();
    REQUIRE(prepared.size() == 1);
    REQUIRE(driver->driver.syntaxTrees.size() == 1);
    const auto firstMember = [](const auto& tree) {
        return tree->root().template as<syntax::CompilationUnitSyntax>().members[0];
    };
    CHECK((firstMember(prepared.front()) == firstMember(driver->driver.syntaxTrees.front())) ==
          cooperative);
    CHECK_FALSE(driver->options.getOrDefault<parsing::PreprocessorOptions>().trackMacroHistory);
    CHECK(imported->library->compilation->getSemanticDiagnostics().empty());
    auto syntaxStatus = [&] {
        return driver->scopeLibraryStatus().to_object().value().at("syntaxReplay").to_object().value();
    };
    const bool useJournal = cooperative && reuseStartup;
    CHECK(rfl::from_generic<bool>(syntaxStatus().at("startupJournalPending")).value() == useJournal);
    if (middleState != "closed") {
        const auto middleUri = URI::fromFile(files.root / "middle.sv");
        driver->openDocument(middleUri, middle, 1, true);
        if (middleState == "edited") {
            driver->onDocDidChange({.textDocument = {.version = 2, .uri = middleUri},
                .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text =
                    "package middle; localparam int W=17; endpackage\n"}}});
        }
    }
    const auto uri = URI::fromFile(files.root / "top.sv");
    driver->openDocument(uri, top, 1, true);
    driver->onDocDidChange({.textDocument = {.version = 2, .uri = uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text =
            "module top; logic [`WIDTH-1:0] data; leaf u(data); "
            "localparam int edited = middle::W; endmodule\n"}}});
    auto analysis = driver->getDocument(uri)->getAnalysis();
    auto& root = analysis->getCompilation()->getRoot();
    REQUIRE(root.topInstances.size() == 1);
    const auto* edited = root.topInstances.front()->body.find("edited");
    REQUIRE(edited);
    CHECK(edited->as<ast::ParameterSymbol>().getValue().integer() ==
          (middleState == "edited" ? 17 : 5));
    const bool expectJournal = useJournal && middleState != "edited";
    CHECK(rfl::from_generic<size_t>(syntaxStatus().at("cachedRoots")).value() ==
          (expectJournal ? 3 : 0));
    CHECK(rfl::from_generic<size_t>(syntaxStatus().at("hits")).value() == (expectJournal ? 1 : 0));
}

TEST_CASE("Startup syntax is reused only before the first changed root",
          "[scope-semantic][configured-syntax-prefix]") {
    const bool beforeBoundary = GENERATE(false, true);
    const auto route = GENERATE(std::string_view("scope"), std::string_view("adaptive scope"),
                                std::string_view("native"));
    CAPTURE(route);
    const bool adaptive = route != "scope";
    LibraryWorkspace files;
    const std::string early =
        "package broken; unknown_type item; endpackage\n"
        "package changing; localparam int WIDTH=4; endpackage\n";
    const std::string consumer =
        "module top; stable_pkg::word_t value; "
        "localparam int WIDTH=changing::WIDTH; endmodule\n";
    files.write(files.root / "early.sv", early);
    files.write(files.root / "stable_pkg.sv",
                "package stable_pkg; typedef logic [3:0] word_t; endpackage\n");
    files.write(files.root / "middle.sv", "package middle; endpackage\n");
    files.write(files.root / "consumer.sv", consumer);
    files.write(files.root / "design.f", "early.sv\nstable_pkg.sv\nmiddle.sv\nconsumer.sv\n");
    Config config;
    config.experimentalSyntaxPrefixCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.experimentalMethodBodyQueries = adaptive;
    if (route != "native") {
        config.experimentalScopeSemanticCache = true;
        config.frozenSources =
            Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"stable_pkg"}};
    }
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto status = [&] {
        auto fields = driver->scopeLibraryStatus().to_object().value();
        return fields.at("syntaxReplay").to_object().value();
    };
    const auto number = [&](std::string_view key) {
        auto fields = status();
        return rfl::from_generic<uint64_t>(fields.at(std::string(key))).value();
    };
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    REQUIRE(number("pendingRoots") == (adaptive ? 0 : 2));
    REQUIRE(rfl::from_generic<bool>(status().at("startupJournalPending")).value() == adaptive);

    const auto uri = URI::fromFile(files.root / (beforeBoundary ? "early.sv" : "consumer.sv"));
    const auto& original = beforeBoundary ? early : consumer;
    driver->openDocument(uri, original, 1, true);
    auto changed = original;
    const std::string_view previous = beforeBoundary ? "WIDTH=4" : "WIDTH=changing::WIDTH";
    changed.replace(changed.find(previous), previous.size(), "WIDTH=6");
    driver->onDocDidChange({.textDocument = {.version = 2, .uri = uri},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = changed}}});
    const auto doc = driver->getDocument(uri);
    REQUIRE(doc);
    REQUIRE(doc->getVersion() == 2);
    REQUIRE(doc->getText().starts_with(changed));
    if (adaptive && !beforeBoundary) {
        lsp::RequestContext cancelled("test/startup-prefix-cancel", lsp::ID_t{1});
        bool reachedCommit = false;
        cancelled.setCheckpointObserverForTesting([&](std::string_view where) {
            if (where == "before syntax prefix cache commit") {
                reachedCommit = true;
                cancelled.cancel();
            }
        });
        CHECK_THROWS_AS(doc->getAnalysis(cancelled), lsp::RequestCancelled);
        REQUIRE(reachedCommit);
        CHECK(number("cachedRoots") == 0);
        CHECK(rfl::from_generic<bool>(status().at("startupJournalPending")).value());
    }
    lsp::RequestContext request("test/startup-prefix-first-edit", lsp::ID_t{1});
    size_t physicalChecks = 0;
    request.setCheckpointObserverForTesting([&](std::string_view where) {
        if (where == "before syntax prefix physical witness")
            ++physicalChecks;
    });
    REQUIRE(doc->getAnalysis(request));
    const auto design = driver->comp->createActiveDesignContext({});
    auto& compilation = design.getAnalysis().compilation;
    REQUIRE(compilation.getRoot().topInstances.size() == 1);
    const auto* width = compilation.getRoot().topInstances.front()->body.find("WIDTH");
    REQUIRE(width);
    CHECK(width->as<ast::ParameterSymbol>().getValue().integer().as<int>() == 6);
    CHECK(number("hits") == (beforeBoundary ? 0 : 1));
    CHECK(number("pendingRoots") == (beforeBoundary || adaptive ? 0 : 3));
    CHECK(number("cachedRoots") == (beforeBoundary ? 0 : adaptive ? 3 : 2));
    CHECK_FALSE(rfl::from_generic<bool>(status().at("startupJournalPending")).value());
    CHECK(physicalChecks == (beforeBoundary ? 0 : 1));
}

TEST_CASE("Bundled UVM package alone can retain the initial project syntax prefix",
          "[scope-semantic][configured-syntax-prefix]") {
    const bool changedEarlier = GENERATE(false, true);
    LibraryWorkspace files;
    const std::string stable = "package stable; localparam int N=7; endpackage\n";
    const std::string user =
        "module top; localparam int V=stable::N; endmodule\n";
    files.write(files.root / "stable.sv", stable);
    files.write(files.root / "user.sv", user);
    files.write(files.root / "design.f", "stable.sv\nuser.sv\n");
    Config config;
    config.uvm = Config::UvmConfig{.useBundled = true};
    config.experimentalUvmSemanticCache = true;
    config.experimentalScopeSemanticCache = true;
    config.experimentalSyntaxPrefixCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.experimentalMethodBodyQueries = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.packages = std::vector<std::string>{"uvm_pkg"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto state = [&] {
        return driver->scopeLibraryStatus().to_object().value().at("syntaxReplay").to_object().value();
    };
    REQUIRE(rfl::from_generic<bool>(state().at("startupJournalPending")).value());
    const auto earlier = URI::fromFile(files.root / "stable.sv");
    const auto target = URI::fromFile(files.root / "user.sv");
    driver->openDocument(earlier, stable, 1, true);
    driver->openDocument(target, user, 1, true);
    if (changedEarlier) {
        driver->onDocDidChange({.textDocument = {.version = 2, .uri = earlier},
            .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text =
                "package stable; localparam int N=17; endpackage\n"}}});
    }
    driver->onDocDidChange({.textDocument = {.version = 2, .uri = target},
        .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text =
            "module top; localparam int V=stable::N+1; endmodule\n"}}});
    auto compilation = driver->getDocument(target)->getAnalysis()->getCompilation();
    REQUIRE(compilation->getRoot().topInstances.size() == 1);
    const auto* value = compilation->getRoot().topInstances.front()->body.find("V");
    REQUIRE(value);
    CHECK(value->as<ast::ParameterSymbol>().getValue().integer() == (changedEarlier ? 18 : 8));
    CHECK(rfl::from_generic<size_t>(state().at("cachedRoots")).value() == (changedEarlier ? 0 : 2));
    CHECK(rfl::from_generic<size_t>(state().at("hits")).value() == (changedEarlier ? 0 : 1));
}

TEST_CASE("A whole top in the last root retains the initial compilation unit",
          "[scope-semantic]") {
    const bool last = GENERATE(false, true);
    LibraryWorkspace files;
    files.write(files.root / "provider.sv",
                "package stable_pkg; typedef logic [2:0] word_t; endpackage\n");
    files.write(files.root / "input.sv", "module top; stable_pkg::word_t value; endmodule\n");
    files.write(files.root / "extra.sv", "module another_top; endmodule\n");
    files.write(files.root / "design.f", last ? "provider.sv\nextra.sv\ninput.sv\n"
                                             : "provider.sv\ninput.sv\nextra.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto* imported = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(imported);
    CHECK(imported->library->preparationReport->route == "ordered-prefix");
    REQUIRE(driver->driver.syntaxTrees.size() == 1);
    const auto& trees = imported->library->compilation->getSyntaxTrees();
    REQUIRE(trees.size() == 1);
    // The promoted driver wraps the same tree in its own source namespace.
    CHECK((&trees.front()->root() == &driver->driver.syntaxTrees.front()->root()) == last);
    CHECK(imported->library->compilation->getSemanticDiagnostics().empty());
}

TEST_CASE("Whole-top prefix preserves dependencies on a second explicit top",
          "[scope-semantic][scope-whole-top-boundary]") {
    const bool usesSecondTop = GENERATE(false, true);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", usesSecondTop
        ? "module top; inner u(); endmodule\nmodule inner; consumer child(); endmodule\n"
        : "module top; inner u(); endmodule\nmodule inner; endmodule\n");
    files.write(files.root / "consumer.sv", "module consumer; endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalCooperativeAnalysis = true;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources =
        Config::FrozenSourcesConfig{.instances = std::vector<std::string>{"top"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top --top consumer"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto* imported = driver->options.get<server::TrustedUvmImport>();
    REQUIRE(imported);
    CHECK(imported->library->preparationReport->route == "ordered-prefix");
    CHECK((std::ranges::find(imported->library->definitions, "consumer") !=
           imported->library->definitions.end()) == usesSecondTop);
    const auto status = rfl::from_generic<rfl::Object<rfl::Generic>>(driver->scopeLibraryStatus());
    REQUIRE(status);
    auto selections = rfl::from_generic<std::vector<server::FrozenInstanceCache::Selection>>(
        status.value().at("instances"));
    REQUIRE(selections);
    REQUIRE(selections.value().size() == 1);
    CHECK(selections.value().front().resolved);
    const auto& modules = selections.value().front().modules;
    CHECK(modules == (usesSecondTop ? std::vector<std::string>{"consumer", "inner", "top"}
                                    : std::vector<std::string>{"inner", "top"}));
}

TEST_CASE("A declined isolated scope closure is attempted once before native analysis",
          "[scope-semantic][scope-preparation-report-fallback]") {
    const bool wholeTop = GENERATE(false, true);
    CAPTURE(wholeTop);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv",
                std::string("package stable_pkg; typedef missing_type word_t; endpackage\n") +
                    (wholeTop ? "" : "`include \"stable.svh\"\n"));
    files.write(files.root / "stable.svh", "module stable; endmodule\n");
    const std::string design =
        wholeTop ? "module top; stable_pkg::word_t value; " : "module top; stable u(); ";
    const std::string original = design + "endmodule\n";
    files.write(files.root / "consumer.sv", original);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    struct Harness : ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    struct Status {
        bool prepared;
        server::ScopePreparationReport preparation;
    };
    std::vector<std::string> expected;
    for (bool enabled : {false, true}) {
        Config config;
        config.build = "design.f";
        config.flags = "--single-unit --threads 1 --top top";
        config.experimentalScopeSemanticCache = enabled;
        config.frozenSources = wholeTop
                                   ? Config::FrozenSourcesConfig{
                                         .instances = std::vector<std::string>{"top"}}
                                   : Config::FrozenSourcesConfig{
                                         .packages = std::vector<std::string>{"stable_pkg"},
                                         .modules = std::vector<std::string>{"stable"}};
        files.write(files.root / ".slang/server.json", rfl::json::write(config));
        Harness session(lsp::InitializeParams{
            .capabilities = {},
            .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(files.root),
                                                       .name = "declined-scope"}}}});
        auto& driver = *session.m_driver;
        REQUIRE(driver.comp);
        if (enabled) {
            const auto status = driver.scopeLibraryStatus();
            INFO(rfl::json::write(status));
            const auto parsed = rfl::from_generic<Status>(status);
            REQUIRE(parsed);
            CHECK_FALSE(parsed.value().prepared);
            const auto& report = parsed.value().preparation;
            CHECK(report.route == "native");
            CHECK(std::ranges::count(report.attempts, "closed-unit-subset",
                                     &server::ScopePreparationReport::Attempt::route) == 1);
            CHECK(std::ranges::count(report.attempts, "whole-top-prefix",
                                     &server::ScopePreparationReport::Attempt::route) ==
                  (wholeTop ? 1 : 0));
            CHECK(report.failureCategory == "native-error");
        }
        auto doc = session.openFile("consumer.sv");
        const std::string edited = design + "initial missing_user = 1; endmodule\n";
        doc.replaceAll(edited);
        doc.publishChanges();
        CHECK(driver.getDocument(doc.m_uri)->textMatches(edited));
        const auto& tops = driver.comp->getInstancesOfModule("top");
        REQUIRE(tops.size() == 1);
        auto& compilation = tops.front()->body.getCompilation();
        const auto diagnostics = diagnosticMessages(driver.sm, compilation.getSemanticDiagnostics());
        CHECK(std::ranges::any_of(diagnostics, [](const auto& message) {
            return message.find("missing_type") != std::string::npos;
        }));
        CHECK(std::ranges::any_of(diagnostics, [](const auto& message) {
            return message.find("missing_user") != std::string::npos;
        }));
        if (enabled)
            CHECK(diagnostics == expected);
        else
            expected = diagnostics;
    }
}

TEST_CASE("Closed RTL sublibraries preserve native compilation units beside vendor cells",
          "[scope-semantic][scope-declaration-subset]") {
    const bool separateUnits = GENERATE(false, true);
    const std::string siblingMode = GENERATE("none", "closed", "external");
    const bool sameFileSibling = siblingMode != "none";
    const bool nativeSibling = siblingMode == "external";
    const bool brokenDut = GENERATE(false, true);
    const bool vendorAvailable = GENERATE(false, true);
    CAPTURE(separateUnits, siblingMode, brokenDut, vendorAvailable);
    LibraryWorkspace files;
    files.write(files.root / "leaf.sv",
                "`timescale 1ns/1ps\nmodule leaf(input logic a, output wire y); assign y=a; endmodule\n");
    files.write(files.root / "safe.sv",
                "`timescale 10ns/1ps\nmodule safe(input logic a, output wire y); leaf l(.*); endmodule\n" +
                std::string(siblingMode == "external"
                    ? "module unused_sibling; outside_mutable external_user(); endmodule\n"
                    : sameFileSibling ? "module unused_sibling; side_helper extra(); endmodule\n"
                      "module side_helper; wire y; leaf nested(1\'b0,y); endmodule\n" : ""));
    files.write(files.root / "vendor/vendor_cell.sv",
                "module vendor_cell(input logic a, output wire y); assign y=~a; endmodule\n");
    files.write(files.root / "dut.sv",
                "module dut(input logic a, output wire y,z); safe good(.a(a),.y(y)); "
                "vendor_cell outside(.a(a),.y(z)); " +
                std::string(brokenDut ? "localparam int BAD=; " : "") + "endmodule\n");
    const std::string original =
        "module top; logic a; wire y,z; dut u(.*); localparam int EDIT=0; endmodule\n"
        "module outside_mutable; localparam int VALUE=0; endmodule\n";
    files.write(files.root / "consumer.sv", original);
    files.write(files.root / "leaf.f", "leaf.sv\n");
    files.write(files.root / "safe.f", "safe.sv\n");
    files.write(files.root / "design.f",
                std::string(vendorAvailable ? "-y vendor\n+libext+.sv\n" : "") +
                    (separateUnits ? "-C leaf.f\n-C safe.f\n" : "leaf.sv\nsafe.sv\n") +
                    "dut.sv\nconsumer.sv\n");
    struct Harness : ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::string> expected;
    std::vector<std::vector<std::string>> expectedFlow;
    for (bool enabled : {false, true}) {
        Config config;
        config.build = "design.f";
        config.flags = separateUnits ? "--threads 1 --top top" : "--single-unit --threads 1 --top top";
        config.experimentalScopeSemanticCache = enabled;
        config.semanticCacheUnlimited = true;
        config.frozenSources = Config::FrozenSourcesConfig{
            .instances = std::vector<std::string>{"top.u"}};
        files.write(files.root / ".slang/server.json", rfl::json::write(config));
        Harness server(lsp::InitializeParams{
            .capabilities = {},
            .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(files.root),
                                                       .name = "closed-sublibrary"}}}});
        REQUIRE(server.m_driver->comp);
        auto doc = server.openFile("consumer.sv");
        std::shared_ptr<server::ScopeBodyCache> cache;
        if (enabled) {
            auto setting = server.m_driver->options.get<server::TrustedUvmImport>();
            INFO(rfl::json::write(server.m_driver->scopeLibraryStatus()));
            REQUIRE(setting);
            CHECK(setting->library->projectedDefinitions);
            const auto& defs = setting->library->definitions;
            const auto report=setting->library->preparationReport;
            REQUIRE(report);
            CHECK(report->status=="prepared");
            CHECK(report->route=="rtl-subset");
            CHECK(report->preparedDeclarations==defs.size());
            CHECK(report->candidateDeclarations==report->preparedDeclarations+report->excludedDeclarations);
            CHECK(report->excludedDeclarations>=1);
            CHECK(report->chargedBytes()<=setting->library->semanticBytes);
            size_t excluded=report->uncategorizedDeclarations;
            for (const auto& refusal:report->refusals) excluded+=refusal.declarations;
            CHECK(excluded==report->excludedDeclarations);
            CHECK(std::ranges::any_of(report->refusals,[&](const auto& refusal) {
                return std::ranges::find(refusal.sampleDeclarations,"dut")!=refusal.sampleDeclarations.end();
            }));
            if (brokenDut) CHECK(std::ranges::any_of(report->refusals,[](const auto& refusal) {
                return refusal.category=="syntax-error-root";
            }));
            CHECK(std::ranges::find(defs, "dut") == defs.end());
            CHECK(std::ranges::find(defs, "vendor_cell") == defs.end());
            CHECK(std::ranges::find(defs,"safe")!=defs.end());
            CHECK((std::ranges::find(defs, "unused_sibling") != defs.end()) ==
                  (sameFileSibling && !nativeSibling));
            CHECK((std::ranges::find(defs,"side_helper")!=defs.end())==
                  (sameFileSibling && !nativeSibling));
            CHECK(std::ranges::find(defs,"outside_mutable")==defs.end());
            CHECK_FALSE(setting->library->files.contains((files.root/"consumer.sv").generic_string()));
            if (nativeSibling) CHECK(std::ranges::any_of(report->refusals,[](const auto& refusal) {
                return refusal.category=="outside-fixed-root-dependency";
            }));
            REQUIRE(std::ranges::find(defs, "leaf") != defs.end());
            CHECK(setting->library->compilation->getSyntaxTrees().size() ==
                  size_t(separateUnits ? 2 : 1));
            cache = server.m_driver->options.get<server::ScopeBodyImport>()->cache.lock();
            REQUIRE(cache);
        }
        for (int edit = 1; edit <= 3; ++edit) {
            auto text = original;
            text.replace(text.find("EDIT=0"), 6, fmt::format("EDIT={}", edit));
            text.replace(text.find("VALUE=0"),7,fmt::format("VALUE={}",edit));
            if (edit == 2)
                text.insert(text.find("endmodule"), "initial missing_user=1; ");
            doc.replaceAll(text);
            doc.publishChanges();
            const auto& instances = server.m_driver->comp->getInstancesOfModule("dut");
            REQUIRE(instances.size() == 1);
            auto compilation = &instances.front()->body.getCompilation();
            const auto diagnostics =
                DiagnosticEngine::reportAll(server.m_driver->sm, compilation->getSemanticDiagnostics());
            CHECK((diagnostics.find("missing_user") != std::string::npos) == (edit == 2));
            INFO(diagnostics);
            REQUIRE(compilation->getRoot().topInstances.size() == 1);
            auto root = compilation->getRoot().topInstances.front();
            REQUIRE(root->name == "top");
            REQUIRE(root->body.find("u"));
            REQUIRE(root->body.find("u")->kind == ast::SymbolKind::Instance);
            auto& dut = root->body.find("u")->as<ast::InstanceSymbol>().body;
            REQUIRE(dut.find("good"));
            REQUIRE(dut.find("good")->kind == ast::SymbolKind::Instance);
            const auto& safe = dut.find("good")->as<ast::InstanceSymbol>().body;
            REQUIRE(safe.find("l"));
            analysis::AnalysisOptions flowOptions{.flags=analysis::AnalysisFlags::CheckUnused};
            analysis::AnalysisManager manager(flowOptions);
            compilation->freeze();manager.analyze(*compilation);compilation->unfreeze();
            const auto flow=diagnosticMessages(server.m_driver->sm,manager.getDiagnostics());
            if (enabled) CHECK(flow==expectedFlow.at(edit-1));
            else expectedFlow.push_back(flow);
            CHECK_FALSE(compilation->isImportedInstanceBody(dut));
            if (enabled) {
                CHECK(compilation->isImportedInstanceBody(safe));
                CHECK(diagnostics == expected.at(edit - 1));
            }
            else
                expected.push_back(diagnostics);
        }
        if (enabled) {
            CHECK(cache->status().hits >= 3);
            CHECK(cache->status().retainedRoots == std::vector<std::string>{
                "top.u.good"});
        }
    }
}


TEST_CASE("Partial fixed files keep native remainder values and query scopes",
          "[scope-semantic][scope-native-remainder-queries]") {
    const bool separateUnits=GENERATE(false,true);
    CAPTURE(separateUnits);
    LibraryWorkspace files;
    files.write(files.root/"leaf.sv",
        "module leaf(input int a, output int y); assign y=a+1; endmodule\n");
    const std::string fixed=
        "module stable(input int a, output int y); leaf child(.*); endmodule\n"
        "module remainder #(parameter int W=4)(output logic[W-1:0] bits); "
        "timeunit 1ps / 1ns; timeunit 10ns; "
        "assign bits='0; missing_vendor external_cell(); endmodule\n";
    files.write(files.root/"fixed.sv",fixed);
    auto user=[](int width) {
        return fmt::format("module top; int a,y; stable dut(.*); "
                           "remainder #(.W({})) exposed(); endmodule\n",width);
    };
    files.write(files.root/"consumer.sv",user(4));
    files.write(files.root/"leaf.f","leaf.sv\n");
    files.write(files.root/"fixed.f","fixed.sv\n");
    files.write(files.root/"design.f",separateUnits ? "-C leaf.f\n-C fixed.f\nconsumer.sv\n" :
                                                     "leaf.sv\nfixed.sv\nconsumer.sv\n");
    struct Harness:ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::vector<std::string>> expectedDiagnostics;
    std::vector<std::string> expectedQueries;
    for (bool enabled:{false,true}) {
        Config config;
        config.build="design.f";
        config.flags=std::string(separateUnits ? "" : "--single-unit ")+
                     "--threads 1 --timescale 1ns/1ps --top top";
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{.instances=std::vector<std::string>{"top.dut"}};
        files.write(files.root/".slang/server.json",rfl::json::write(config));
        Harness server(lsp::InitializeParams{.capabilities={},.workspaceFolders={{lsp::WorkspaceFolder{
            .uri=URI::fromFile(files.root),.name="partial-fixed-file"}}}});
        auto doc=server.openFile("consumer.sv");
        auto provider=server.openFile("fixed.sv");
        for (int edit=0;edit<3;++edit) {
            CAPTURE(enabled,edit);
            const int width=edit==1 ? 8 : 4;
            doc.replaceAll(user(width));doc.publishChanges();
            const auto& tops=server.m_driver->comp->getInstancesOfModule("top");
            REQUIRE(tops.size()==1);
            auto& comp=tops.front()->body.getCompilation();
            const auto& stable=tops.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
            const auto& remainder=tops.front()->body.find("exposed")->as<ast::InstanceSymbol>().body;
            CHECK(comp.isImportedInstanceBody(stable)==enabled);
            CHECK_FALSE(comp.isImportedInstanceBody(remainder));
            CHECK(remainder.find("W")->as<ast::ParameterSymbol>().getValue().integer().as<int32_t>()==width);
            if (enabled) {
                const auto library=server.m_driver->options.get<server::TrustedUvmImport>()->library;
                CHECK(library->nativeRemainderFiles.contains((files.root/"fixed.sv").generic_string()));
                CHECK_FALSE(server.m_driver->trustedLibrarySourceContext(URI::fromFile(files.root/"fixed.sv")));
            }
            const auto diagnostics=diagnosticMessages(server.m_driver->sm,comp.getSemanticDiagnostics());
            CHECK(std::ranges::any_of(diagnostics,[](const auto& text) {
                return text.find("missing_vendor")!=std::string::npos;
            }));
            auto stableHover=provider.getHoverAt(fixed.find("input int a")+10);
            auto remainderHover=provider.getHoverAt(fixed.find("W-1:0"));
            REQUIRE(stableHover); REQUIRE(remainderHover);
            const auto definitions=provider.before("W-1:0").getDefinitions();
            REQUIRE_FALSE(definitions.empty());
            const auto queries=rfl::json::write(stableHover)+rfl::json::write(remainderHover)+
                               rfl::json::write(definitions);
            if (enabled) {
                CHECK(diagnostics==expectedDiagnostics.at(edit));
                CHECK(queries==expectedQueries.at(edit));
            }
            else { expectedDiagnostics.push_back(diagnostics);expectedQueries.push_back(queries); }
        }
        if (enabled) {
            // Also cover a fixed provider in a later compilation unit: edits
            // are held for rebuild even when its private query view is bypassed.
            provider.append("// fixed input changed\n");
            CHECK_NOTHROW(provider.publishChanges());
            CHECK_FALSE(server.m_driver->trustedLibrarySourceContext(provider.m_uri));
            CHECK_THROWS_AS(server.m_driver->requireFixedScopeQueryCoordinates(provider.m_uri),
                            lsp::RequestFailed);
        }
    }
}

TEST_CASE("Stable sibling closure respects macro provider root boundaries",
          "[scope-semantic][scope-sibling-macro-roots]") {
    const bool fixedMacro = GENERATE(false,true);
    CAPTURE(fixedMacro);
    LibraryWorkspace files;
    files.write(files.root/"controls.sv","`define SIDE_VALUE 1\n");
    files.write(files.root/"leaf.sv",fixedMacro
        ? "module leaf; localparam int L=`SIDE_VALUE; logic x; initial x=L[0]; endmodule\n"
        : "module leaf; localparam int L=1; logic x; initial x=L[0]; endmodule\n");
    files.write(files.root/"stable.sv",
        "module stable; leaf child(); endmodule\n"
        "module side; localparam int V=`SIDE_VALUE; endmodule\n");
    files.write(files.root/"parent.sv",
        "module parent; stable dut(); missing_vendor external_cell(); endmodule\n");
    const std::string user="module top; parent p(); side exposure(); localparam EDIT=0; endmodule\n";
    files.write(files.root/"consumer.sv",user);
    files.write(files.root/"design.f","controls.sv\nleaf.sv\nstable.sv\nparent.sv\nconsumer.sv\n");
    struct Harness:ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::string> expected;
    std::vector<std::vector<std::string>> expectedFlow;
    for (bool enabled:{false,true}) {
        files.write(files.root/"controls.sv","`define SIDE_VALUE 1\n");
        Config config;
        config.build="design.f";
        config.flags="--single-unit --threads 1 --top top";
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{.instances=std::vector<std::string>{"top.p"}};
        files.write(files.root/".slang/server.json",rfl::json::write(config));
        Harness server(lsp::InitializeParams{.capabilities={},.workspaceFolders={{lsp::WorkspaceFolder{
            .uri=URI::fromFile(files.root),.name="stable-sibling-macro-roots"}}}});
        auto control=server.openFile("controls.sv");
        auto doc=server.openFile("consumer.sv");
        if (enabled) {
            const auto imported=server.m_driver->options.get<server::TrustedUvmImport>();
            REQUIRE(imported);
            const auto report=imported->library->preparationReport;
            REQUIRE(report);
            CHECK(imported->library->files.contains((files.root/"controls.sv").generic_string())==fixedMacro);
            CHECK(imported->library->files.contains((files.root/"stable.sv").generic_string()));
            CHECK(std::ranges::any_of(report->refusals,[](const auto& r) {
                return r.category=="outside-fixed-root-context";
            })==!fixedMacro);
        }
        for (int edit=1;edit<=3;++edit) {
            if (!fixedMacro) {
                control.replaceAll(fmt::format("`define SIDE_VALUE {}\n",edit+1));
                control.publishChanges();
            }
            std::string text=user;
            text.replace(text.find("EDIT=0"),6,fmt::format("EDIT={}",edit));
            doc.replaceAll(text); doc.publishChanges();
            const auto& tops=server.m_driver->comp->getInstancesOfModule("top");
            REQUIRE(tops.size()==1);
            auto& comp=tops.front()->body.getCompilation();
            const auto root=comp.getRoot().topInstances.front();
            const auto& parent=root->body.find("p")->as<ast::InstanceSymbol>().body;
            const auto& stable=parent.find("dut")->as<ast::InstanceSymbol>().body;
            const auto& leaf=stable.find("child")->as<ast::InstanceSymbol>().body;
            CHECK(comp.isImportedInstanceBody(stable)==(enabled && fixedMacro));
            if (enabled && !fixedMacro) {
                const auto library=server.m_driver->options.get<server::TrustedUvmImport>()->library;
                // A changed leading directive invalidates the existing strict
                // declaration witness even when this module's tokens are equal.
                // Verify the native path and its current values; never weaken
                // the namespace / diagnostic / documentation witness to get a hit.
                CHECK_FALSE(comp.isImportedInstanceBody(leaf));
                CHECK(library->namespaceDeclines.load()>0);
                const auto& import=server.m_driver->comp->lastModelLibraryImport();
                CHECK(import.status=="declined");
                CHECK(import.witnessFailure=="projected-syntax");
                const auto original=library->compilation->tryGetDefinition("leaf",
                    library->compilation->getRoot()).definition;
                REQUIRE(original);
                auto render=[](const syntax::SyntaxNode& node,bool trivia) {
                    syntax::SyntaxPrinter printer;
                    return printer.setIncludeDirectives(true).setIncludeTrivia(trivia).print(node).str();
                };
                CHECK(render(*original->getSyntax(),false)==render(*leaf.getDefinition().getSyntax(),false));
                CHECK(render(*original->getSyntax(),true)!=render(*leaf.getDefinition().getSyntax(),true));
            }
            const auto& side=root->body.find("exposure")->as<ast::InstanceSymbol>().body;
            CHECK(side.find("V")->as<ast::ParameterSymbol>().getValue().integer().as<int32_t>()==
                  (fixedMacro ? 1 : edit+1));
            analysis::AnalysisOptions flowOptions{.flags=analysis::AnalysisFlags::CheckUnused};
            analysis::AnalysisManager manager(flowOptions);
            comp.freeze();manager.analyze(comp);comp.unfreeze();
            const auto flow=diagnosticMessages(server.m_driver->sm,manager.getDiagnostics());
            if (enabled) CHECK(flow==expectedFlow.at(edit-1));
            else expectedFlow.push_back(flow);
            const auto diagnostics=DiagnosticEngine::reportAll(server.m_driver->sm,comp.getSemanticDiagnostics());
            if (enabled) CHECK(diagnostics==expected.at(edit-1));
            else expected.push_back(diagnostics);
        }
    }
}

TEST_CASE("Isolated native member views reject recovery and retain directive witnesses",
          "[scope-semantic][scope-member-view-errors]") {
    const bool errorBefore = GENERATE(false, true);
    SourceManager sources;
    const auto good = sources.assignText("intact.sv",
        "`timescale 10ns/1ps\n`default_nettype none\nmodule intact; wire kept; endmodule\n");
    const auto bad = sources.assignText("broken.sv",
        "module broken; localparam int N=; endmodule\n");
    std::vector<SourceBuffer> buffers = errorBefore ? std::vector{bad, good} : std::vector{good, bad};
    auto owner = syntax::SyntaxTree::fromBuffers(buffers, sources);
    REQUIRE(std::ranges::any_of(owner->diagnostics(), [](const auto& d) { return d.isError(); }));
    const syntax::MemberSyntax *intact = nullptr, *broken = nullptr;
    for (auto member : owner->root().as<syntax::CompilationUnitSyntax>().members) {
        auto name = member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText();
        if (name == "intact") intact = member;
        if (name == "broken") broken = member;
    }
    REQUIRE(intact);
    REQUIRE(broken);
    const syntax::MemberSyntax* selected[] = {intact};
    CHECK_THROWS_AS(syntax::SyntaxTree::selectCompilationUnitMembers(owner, selected),
                    std::invalid_argument);
    auto view = syntax::SyntaxTree::selectCompilationUnitMembers(owner, selected, true);
    REQUIRE(view->root().as<syntax::CompilationUnitSyntax>().members.front() == intact);
    CHECK_FALSE(std::ranges::any_of(view->diagnostics(), [](const auto& d) { return d.isError(); }));
    REQUIRE(view->getMetadata().nodeMeta.size() == 1);
    const auto& original = owner->getMetadata().nodeMeta;
    auto context = std::ranges::find_if(original, [&](const auto& entry) { return entry.first == intact; });
    REQUIRE(context != original.end());
    CHECK(view->getMetadata().nodeMeta.front().second.timeScale == context->second.timeScale);
    CHECK(view->getMetadata().nodeMeta.front().second.defaultNetType == context->second.defaultNetType);
    const syntax::MemberSyntax* rejected[] = {broken};
    CHECK_THROWS_AS(syntax::SyntaxTree::selectCompilationUnitMembers(owner, rejected, true),
                    std::invalid_argument);
    const syntax::MemberSyntax* both[] = {intact, broken};
    CHECK_THROWS_AS(syntax::SyntaxTree::selectCompilationUnitMembers(owner, both, true),
                    std::invalid_argument);
}

TEST_CASE("A recovered prefix preserves independently closed fixed declarations",
          "[scope-semantic][scope-recovered-prefix]") {
    LibraryWorkspace files;
    files.write(files.root / "broken.sv", "module unrelated; localparam int BAD=; endmodule\n");
    files.write(files.root / "fixed.sv", R"(
package stable_pkg;
    parameter int VALUE=1;
endpackage
module stable(output wire y);
    assign y = stable_pkg::VALUE;
endmodule
)");
    files.write(files.root / "consumer.sv", "module top; wire y; stable u(y); endmodule\n");
    files.write(files.root / "design.f", "broken.sv\nfixed.sv\nconsumer.sv\n");
    struct Harness : ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::string nativeDiagnostics;
    for (bool enabled : {false, true}) {
        Config config;
        config.build = "design.f";
        config.flags = "--single-unit --threads 1 --top top";
        config.experimentalScopeSemanticCache = enabled;
        config.semanticCacheUnlimited = true;
        config.frozenSources = Config::FrozenSourcesConfig{
            .packages = std::vector<std::string>{"stable_pkg"},
            .instances = std::vector<std::string>{"top.u"}};
        files.write(files.root / ".slang/server.json", rfl::json::write(config));
        Harness server(lsp::InitializeParams{
            .capabilities = {},
            .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(files.root),
                                                       .name = "scope-recovered-prefix"}}}});
        if (enabled) {
            auto setting = server.m_driver->options.get<server::TrustedUvmImport>();
            INFO(rfl::json::write(server.m_driver->scopeLibraryStatus()));
            REQUIRE(setting);
            CHECK(setting->library->projectedDefinitions);
            CHECK_FALSE(setting->library->files.contains((files.root / "broken.sv").generic_string()));
        }
        auto doc = server.openFile("consumer.sv");
        server.m_driver->runPendingDiagnostics();
        doc.replaceAll("module top; wire y; stable u(y); localparam int EDIT=1; endmodule\n");
        doc.publishChanges();
        const auto& instances = server.m_driver->comp->getInstancesOfModule("stable");
        REQUIRE(instances.size() == 1);
        const auto& body = instances.front()->body;
        auto& compilation = body.getCompilation();
        const auto& diagnostics = compilation.getAllDiagnostics();
        CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
            return diagnostic.isError();
        }));
        auto formatted = DiagnosticEngine::reportAll(server.m_driver->sm, diagnostics);
        if (enabled) {
            CHECK(compilation.isImportedInstanceBody(body));
            CHECK(formatted == nativeDiagnostics);
        }
        else
            nativeDiagnostics = std::move(formatted);
    }
}

TEST_CASE("Private package imports do not enter a compilation-unit wildcard namespace",
          "[scope-semantic][scope-wildcard-visibility]") {
    const bool reexport = GENERATE(false, true);
    const bool retainWrapper = GENERATE(false, true);
    CAPTURE(reexport, retainWrapper);
    LibraryWorkspace files;
    auto packages = [](bool exports) {
        return "package hidden; typedef logic [7:0] shared_t; endpackage\n"
               "package extra; typedef int extra_word_t; endpackage\n"
               "package wrapper; import hidden::*; typedef shared_t wrapped_t; " +
               std::string(exports ? "export hidden::*; " : "") + "endpackage\n";
    };
    files.write(files.root / "packages.sv", packages(reexport));
    files.write(files.root / "native.sv",
                "import wrapper::*;\nimport extra::*;\n"
                "module unrelated; localparam int BAD=; endmodule\n");
    files.write(files.root / "fixed.sv", R"(
package stable_pkg;
    function int read();
        int shared_t=1;
        return shared_t;
    endfunction
endpackage
module stable; endmodule
)");
    files.write(files.root / "consumer.sv", "module top; stable u(); endmodule\n");
    files.write(files.root / "design.f", "packages.sv\nnative.sv\nfixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = retainWrapper ? std::vector<std::string>{"stable_pkg", "wrapper"}
                                  : std::vector<std::string>{"stable_pkg"},
        .modules = std::vector<std::string>{"stable"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    auto setting = driver->options.get<server::TrustedUvmImport>();
    if (reexport) {
        CHECK_FALSE(setting);
    }
    else {
        REQUIRE(setting);
        CHECK(setting->library->projectedDefinitions);
        const auto providerIndex = setting->library->projectedNamespaceIndex;
        REQUIRE(providerIndex);
        CHECK_FALSE(setting->library->files.contains((files.root / "native.sv").generic_string()));
        CHECK(driver->hasCompatibleTrustedNamespace());
        if (!retainWrapper) {
            CHECK_FALSE(setting->library->files.contains((files.root / "packages.sv").generic_string()));
            const auto uri = URI::fromFile(files.root / "packages.sv");
            driver->openDocument(uri, packages(false), 0, true);
            for (int version = 1; version <= 3; ++version) {
                auto text = packages(version == 1);
                if (version == 2)
                    text += "package extra; typedef byte extra_word_t; endpackage\n";
                driver->onDocDidChange({.textDocument = {.version = version, .uri = uri},
                    .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text}}});
                CHECK(driver->hasCompatibleTrustedNamespace() == (version == 3));
                REQUIRE(driver->options.get<server::TrustedUvmImport>());
                CHECK(driver->options.get<server::TrustedUvmImport>()->library->
                          projectedNamespaceIndex == providerIndex);
            }
        }
    }
}

TEST_CASE("Declaration semantic errors preserve independent siblings and reject dependent parents",
          "[scope-semantic][scope-declaration-semantic-errors]") {
    const bool mixedFile = GENERATE(false, true);
    const bool separateUnits = GENERATE(false, true);
    CAPTURE(mixedFile, separateUnits);
    LibraryWorkspace files;
    const std::string leaf = "module leaf(input int a, output int y); assign y=a+1; endmodule\n";
    const std::string safe = "module closed(input int a, output int y); leaf l(.*); endmodule\n";
    const std::string bad =
        "module poisoned; timeunit 1ps / 1ns; timeunit 10ns; endmodule\n";
    files.write(files.root / "leaf.sv", leaf);
    files.write(files.root / "bad.sv", bad + (mixedFile ? safe : ""));
    files.write(files.root / "closed.sv", mixedFile ? "" : safe);
    files.write(files.root / "parent.sv",
                "module parent(input int a, output int y); closed good(.*); poisoned bad(); endmodule\n");
    const std::string user =
        "module top; int a,y; parent u(.*); localparam int EDIT=0; endmodule\n";
    files.write(files.root / "consumer.sv", user);
    files.write(files.root / "fixed.f", "leaf.sv\nbad.sv\nclosed.sv\nparent.sv\n");
    files.write(files.root / "design.f", separateUnits
                    ? "-C fixed.f\nconsumer.sv\n"
                    : "leaf.sv\nbad.sv\nclosed.sv\nparent.sv\nconsumer.sv\n");
    // The failure must arise from declaration semantics, not parse recovery or
    // a body certificate, so this fixture actually exercises provider peeling.
    ast::CompilationOptions proofOptions;
    proofOptions.flags |= ast::CompilationFlags::PackageAnalysis;
    auto parsed = syntax::SyntaxTree::fromText(bad);
    REQUIRE(parsed->diagnostics().empty());
    ast::Compilation proof(proofOptions);
    proof.addSyntaxTree(parsed);
    REQUIRE(std::ranges::any_of(proof.getSemanticDiagnostics(),
                                [](const auto& d) { return d.isError(); }));
    struct Harness : ServerHarness {
        using server::SlangServer::m_driver;
        using server::SlangServer::processMessage;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::string> expected;
    for (bool enabled : {false, true}) {
        Config config;
        config.build = "design.f";
        config.flags = separateUnits ? "--threads 1 --timescale 1ns/1ps --top top"
                                     : "--single-unit --threads 1 --timescale 1ns/1ps --top top";
        config.experimentalScopeSemanticCache = enabled;
        config.semanticCacheUnlimited = true;
        config.frozenSources = Config::FrozenSourcesConfig{
            .instances = std::vector<std::string>{"top.u"}};
        files.write(files.root / ".slang/server.json", rfl::json::write(config));
        Harness server(lsp::InitializeParams{
            .capabilities = {},
            .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(files.root),
                                                       .name = "semantic-subset"}}}});
        REQUIRE(server.m_driver->comp);
        if (enabled) {
            INFO(rfl::json::write(server.m_driver->scopeLibraryStatus()));
            auto setting = server.m_driver->options.get<server::TrustedUvmImport>();
            REQUIRE(setting);
            const auto& defs = setting->library->definitions;
            const auto report=setting->library->preparationReport;
            REQUIRE(report);
            CHECK(report->route=="rtl-subset");
            CHECK(report->status=="prepared");
            CHECK(report->candidateDeclarations==4);
            CHECK(report->excludedDeclarations==size_t(2));
            CHECK(report->preparedDeclarations==defs.size());
            CHECK(std::ranges::any_of(report->refusals,[](const auto& refusal) {
                return refusal.category=="semantic-error-declaration";
            }));
            CHECK(std::ranges::any_of(report->refusals,[](const auto& refusal) {
                return refusal.category=="dependency-refused";
            }));
            CHECK(defs.size()==2);
            CHECK(std::ranges::find(defs, "poisoned") == defs.end());
            CHECK(std::ranges::find(defs, "parent") == defs.end());
            CHECK(std::ranges::find(defs,"closed")!=defs.end());
            CHECK(std::ranges::find(defs, "leaf") != defs.end());
        }
        auto doc = server.openFile("consumer.sv");
        for (int edit = 1; edit <= 3; ++edit) {
            auto text = user;
            text.replace(text.find("EDIT=0"), 6, fmt::format("EDIT={}", edit));
            if (edit == 2)
                text.insert(text.find("endmodule"), "initial missing_user=1; ");
            doc.replaceAll(text);
            doc.publishChanges();
            const auto& instances = server.m_driver->comp->getInstancesOfModule("parent");
            REQUIRE(instances.size() == 1);
            auto& body = instances.front()->body;
            auto& compilation = body.getCompilation();
            const auto diagnostics = DiagnosticEngine::reportAll(
                server.m_driver->sm, compilation.getSemanticDiagnostics());
            REQUIRE_FALSE(diagnostics.empty());
            CHECK((diagnostics.find("missing_user") != std::string::npos) == (edit == 2));
            REQUIRE(body.find("good"));
            const auto& closed = body.find("good")->as<ast::InstanceSymbol>().body;
            CHECK_FALSE(compilation.isImportedInstanceBody(body));
            CHECK_FALSE(compilation.isImportedInstanceBody(
                body.find("bad")->as<ast::InstanceSymbol>().body));
            if (enabled) {
                CHECK(compilation.isImportedInstanceBody(closed));
                CHECK(diagnostics == expected.at(edit - 1));
            }
            else
                expected.push_back(diagnostics);
        }
        if (enabled) {
            const auto previous=server.m_driver->options.get<server::TrustedUvmImport>()
                                    ->library->preparationReport;
            files.write(files.root/"bad.sv",std::string("module poisoned; endmodule\n")+
                                             (mixedFile ? safe : ""));
            auto response=server.processMessage({.id=9001,.method="workspace/executeCommand",
                .params=rfl::to_generic(lsp::ExecuteCommandParams{
                    .command="slang.rebuildScopeLibrary",.arguments=std::vector<rfl::Generic>{}})});
            if (auto error=std::get_if<lsp::RpcError>(&response)) INFO(error->message);
            REQUIRE(std::holds_alternative<rfl::Generic>(response));
            REQUIRE(rfl::from_generic<bool>(std::get<rfl::Generic>(response)).value());
            const auto replacement=server.m_driver->options.get<server::TrustedUvmImport>();
            REQUIRE(replacement);
            const auto fresh=replacement->library->preparationReport;
            REQUIRE(fresh);
            CHECK(fresh!=previous);
            CHECK(fresh->status=="prepared");
            CHECK(fresh->refusals.empty());
            CHECK(fresh->excludedDeclarations==0);
            CHECK(fresh->preparedDeclarations==4);
            CHECK(previous->excludedDeclarations==size_t(2));
            std::string unsaved=user;
            unsaved.replace(unsaved.find("EDIT=0"),6,"EDIT=3");
            REQUIRE(server.m_driver->getDocument(URI::fromFile(files.root/"consumer.sv")));
            CHECK(server.m_driver->getDocument(URI::fromFile(files.root/"consumer.sv"))->textMatches(unsaved));
        }
    }
}


TEST_CASE("Ambiguous macro declaration errors retain conservative root fallback",
          "[scope-semantic][scope-macro-error-attribution]") {
    LibraryWorkspace files;
    files.write(files.root/"leaf.sv","module leaf; endmodule\n");
    files.write(files.root/"fixed.sv",
        "`define PAIR module poisoned; timeunit 1ps / 1ns; timeunit 10ns; endmodule "
        "module closed; leaf child(); endmodule\n`PAIR\n");
    files.write(files.root/"parent.sv",
        "module parent; closed good(); poisoned bad(); endmodule\n");
    const std::string user="module top; parent dut(); localparam int EDIT=0; endmodule\n";
    files.write(files.root/"consumer.sv",user);
    files.write(files.root/"design.f","leaf.sv\nfixed.sv\nparent.sv\nconsumer.sv\n");
    struct Harness:ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::vector<std::string>> expected;
    for (bool enabled:{false,true}) {
        Config config;
        config.build="design.f";
        config.flags="--single-unit --threads 1 --timescale 1ns/1ps --top top";
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{.instances=std::vector<std::string>{"top.dut"}};
        files.write(files.root/".slang/server.json",rfl::json::write(config));
        Harness server(lsp::InitializeParams{.capabilities={},.workspaceFolders={{lsp::WorkspaceFolder{
            .uri=URI::fromFile(files.root),.name="ambiguous-macro-error"}}}});
        if (enabled) {
            const auto setting=server.m_driver->options.get<server::TrustedUvmImport>();
            REQUIRE(setting);
            CHECK(setting->library->definitions==std::vector<std::string>{"leaf"});
            const auto report=setting->library->preparationReport;
            REQUIRE(report);
            CHECK(report->excludedDeclarations==3);
            CHECK(std::ranges::any_of(report->refusals,[](const auto& refusal) {
                return refusal.category=="semantic-error-root" && refusal.declarations==2;
            }));
        }
        auto doc=server.openFile("consumer.sv");
        for (int edit=0;edit<3;++edit) {
            auto text=user;
            text.replace(text.find("EDIT=0"),6,fmt::format("EDIT={}",edit));
            if (edit==1) text.insert(text.find("endmodule"),"initial missing_user=1; ");
            doc.replaceAll(text);doc.publishChanges();
            const auto& roots=server.m_driver->comp->getInstancesOfModule("top");
            REQUIRE(roots.size()==1);
            auto& comp=roots.front()->body.getCompilation();
            const auto& parent=roots.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
            const auto& closed=parent.find("good")->as<ast::InstanceSymbol>().body;
            CHECK_FALSE(comp.isImportedInstanceBody(parent));
            CHECK_FALSE(comp.isImportedInstanceBody(closed));
            CHECK(comp.isImportedInstanceBody(closed.find("child")->as<ast::InstanceSymbol>().body)==enabled);
            const auto diagnostics=diagnosticMessages(server.m_driver->sm,comp.getSemanticDiagnostics());
            REQUIRE_FALSE(diagnostics.empty());
            if (enabled) CHECK(diagnostics==expected.at(edit));
            else expected.push_back(diagnostics);
        }
    }
}

TEST_CASE("Internal custom net resolution remains native while builtin nets reuse",
          "[scope-semantic][scope-internal-nettype]") {
    const bool custom = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"fixed_nets"},
        .instances = std::vector<std::string>{"top.u"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv",
        "package fixed_nets; function automatic logic resolve(input logic drivers[]); "
        "return drivers[0]; endfunction nettype logic custom_t with resolve; endpackage\n"
        "module stable; " + std::string(custom ? "import fixed_nets::*; custom_t" : "wire") +
        " value; assign value=1'b0; endmodule\n");
    const std::string user = "module top; stable u(); endmodule\n";
    files.write(files.root / "consumer.sv", user);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    for (int edit = 0; edit < 3; ++edit) {
        auto make = [&](bool native) {
            auto c = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*c, driver->sm, driver->options));
            if (native) c->setInstanceBodyReuseHooks({}, {});
            c->addSyntaxTree(syntax::SyntaxTree::fromText(
                "module top; stable u(); localparam int EDIT=" + std::to_string(edit) +
                    "; endmodule\n", driver->sm, "net-consumer.sv", "", driver->options));
            (void)c->getSemanticDiagnostics();
            return c;
        };
        auto current = make(false), native = make(true);
        const auto diagnostics = DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics());
        INFO(diagnostics);
        CHECK(diagnostics == DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        CHECK_FALSE(current->hasIssuedErrors());
        const auto& body = current->getRoot().topInstances.front()->body.find("u")->as<ast::InstanceSymbol>().body;
        if (edit) CHECK(current->isImportedInstanceBody(body) == !custom);
        if (!current->isImportedInstanceBody(body)) {
            std::string_view reason;
            CHECK(current->prepareInstanceBodyReuse(body, &reason) == !custom);
            CHECK(reason == (custom ? "user-nettype-resolution" : ""));
            std::string_view repeated = "sentinel";
            CHECK(current->prepareInstanceBodyReuse(body, &repeated) == !custom);
            CHECK(repeated == reason);
        }
        current->offerInstanceBodies(current);
    }
    const auto status = cache->status();
    CHECK(status.refusalReportBytes > 0);
    CHECK((status.hits > 0) == !custom);
    if (custom) {
        CHECK(std::ranges::any_of(status.refusals, [](const auto& refusal) {
            return refusal.category == "user-nettype-resolution" && refusal.attempts > 0;
        }));
        CHECK(status.owners == 0);
    }
}

TEST_CASE("Refusal reports own bounded samples without retaining editing models",
          "[scope-semantic][scope-refusal-report]") {
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}, .maxMiB = 64};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    files.write(files.root / "fixed.sv", "module stable #(parameter int TAG=0); initial $printtimescale; endmodule\n");
    const std::string name(300, 'x');
    auto text = [&](int edit) {
        std::string s = "module top; localparam int EDIT=" + std::to_string(edit) + ";\n";
        for (int i = 0; i < 40; ++i)
            s += "stable #(.TAG(" + std::to_string(i) + ")) i" +
                 std::to_string(i) + "_" + name + "();\n";
        return s + "endmodule\n";
    };
    files.write(files.root / "consumer.sv", text(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    for (int edit = 1; edit < 4; ++edit) {
        auto c = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*c, driver->sm, driver->options));
        c->addSyntaxTree(syntax::SyntaxTree::fromText(
            text(edit), driver->sm, "report-consumer.sv", "", driver->options));
        INFO(DiagnosticEngine::reportAll(driver->sm, c->getSemanticDiagnostics()));
        REQUIRE_FALSE(c->hasIssuedErrors());
        c->offerInstanceBodies(c);
        std::weak_ptr<ast::Compilation> editing = c;
        c.reset();
        CHECK(editing.expired());
    }
    const auto status = cache->status();
    CHECK(status.owners == 0);
    CHECK(status.refusalAttempts >= 120);
    CHECK(status.refusalReportBytes > 0);
    CHECK(status.refusalReportBytes < 4096);
    CHECK(status.baseBytes == library->semanticBytes + status.refusalReportBytes);
    CHECK(status.refusals.size() <= 32);
    CHECK(status.refusalSamplesTruncated);
    size_t samples = 0;
    uint64_t attempts = status.uncategorizedRefusals;
    for (const auto& refusal : status.refusals) {
        attempts += refusal.attempts;
        for (const auto& root : refusal.sampleRoots) {
            ++samples;
            CHECK(root.size() <= 255);
        }
    }
    CHECK(samples > 0);
    CHECK(samples <= 8);
    CHECK(attempts == status.refusalAttempts);
    const auto encoded = rfl::json::write(status);
    CHECK(encoded.size() < 32 * 1024);
    REQUIRE(rfl::json::read<server::ScopeBodyCache::Stats>(encoded));
    auto fresh = std::make_shared<server::ScopeBodyCache>(library, 64 * 1024 * 1024,
        std::vector<std::string>{"stable"}, std::vector<std::string>{});
    CHECK(fresh->status().refusalAttempts == 0);
    CHECK(fresh->status().refusals.empty());
}


TEST_CASE("Unrestricted semantic evaluation bypasses numeric scope and UVM limits",
          "[scope-semantic][semantic-unlimited]") {
    const int mode = GENERATE(0, 1, 2, 3);
    const bool uvm = GENERATE(false, true);
    const bool unlimited = mode == 1 || mode == 3;
    CAPTURE(mode, uvm);
    LibraryWorkspace files;
    Config config;
    if (uvm) {
        config = files.config();
        config.experimentalUvmSemanticCache = true;
        if (mode != 3)
            config.uvm.value()->semanticMaxMiB = 0;
        files.write(files.root / "design.f", "consumer.sv\n");
    }
    else {
        config.experimentalScopeSemanticCache = true;
        config.frozenSources = Config::FrozenSourcesConfig{
            .instances = std::vector<std::string>{unlimited ? "top.u" : "top.not_present"}};
        if (mode != 3)
            config.frozenSources.value()->maxMiB = 0;
        config.flagsByFile = std::vector<Config::FlagSource>{
            {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
        files.write(files.root / "fixed.sv",
            "module stable(input int a, output int y); assign y=a+1; endmodule\n");
        files.write(files.root / "consumer.sv", "module top; int a,y; stable u(.*); endmodule\n");
        files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    }
    if (mode < 2)
        config.semanticCacheUnlimited = unlimited;
    const auto roundTrip = rfl::json::read<Config>(rfl::json::write(config)).value();
    CHECK((uvm ? roundTrip.uvmSemanticBudgetMiB() : roundTrip.scopeSemanticBudgetMiB()) ==
          (unlimited ? std::nullopt : std::optional<uint32_t>(0)));
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto trusted = driver->options.get<server::TrustedUvmImport>();
    CHECK(bool(trusted) == unlimited);
    if (!unlimited) {
        const auto status = rfl::json::write(uvm ? driver->trustedUvmStatus()
                                                 : driver->scopeLibraryStatus());
        CHECK(status.find(uvm ? "uvm.semanticMaxMiB is zero" : "frozenSources.maxMiB is zero") !=
              std::string::npos);
        return;
    }
    REQUIRE(trusted);
    if (uvm) {
        CHECK(trusted->library->compilation->getPackage("uvm_pkg"));
        CHECK(rfl::json::write(driver->trustedUvmStatus()).find("\"budgetUnlimited\":true") != std::string::npos);
        return;
    }
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    for (int edit = 0; edit < 3; ++edit) {
        auto c = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*c, driver->sm, driver->options));
        c->addSyntaxTree(syntax::SyntaxTree::fromText(
            "module top; int a,y; stable u(.*); localparam int EDIT=" + std::to_string(edit) +
            "; endmodule\n", driver->sm, "unlimited-consumer.sv", "", driver->options));
        INFO(DiagnosticEngine::reportAll(driver->sm, c->getSemanticDiagnostics()));
        CHECK_FALSE(c->hasIssuedErrors());
        if (edit) CHECK(c->hasImportedInstanceBodies());
        c->offerInstanceBodies(c);
    }
    const auto status = cache->status();
    CHECK(status.budgetUnlimited);
    CHECK(status.budgetBytes == 0);
    CHECK(status.baseBytes > 0);
    CHECK(status.ownerBytes > 0);
    CHECK(status.lookupsWithoutOwners > 0);
    CHECK(status.capacitySkips == 0);
    CHECK(status.sourceCapacityChecks == 0);
    CHECK(status.hits > 0);
    CHECK(rfl::json::write(driver->scopeLibraryStatus()).find("\"budgetUnlimited\":true") != std::string::npos);
}


TEST_CASE("Borrowed DPI routines keep their consumer export scope",
          "[scope-semantic][scope-dpi-export-frame]") {
    const bool outside = GENERATE(false, true);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"api_pkg"},
        .instances = std::vector<std::string>{"top.u"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    const std::string function = "function automatic int api(input int a); return a+1; endfunction ";
    files.write(files.root / "fixed.sv",
        "package api_pkg; " + (outside ? function : "") + "endpackage\nmodule stable; " +
        (outside ? "import api_pkg::*; " : function) +
        "export \"DPI-C\" function api; endmodule\n");
    const std::string user = "module top; stable u(); endmodule\n";
    files.write(files.root / "consumer.sv", user);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    for (int edit = 0; edit < 3; ++edit) {
        auto make = [&](bool native) {
            auto c = std::make_shared<ast::Compilation>(driver->options);
            REQUIRE(server::importTrustedUvm(*c, driver->sm, driver->options));
            if (native) c->setInstanceBodyReuseHooks({}, {});
            c->addSyntaxTree(syntax::SyntaxTree::fromText(
                "module top; stable u(); localparam int EDIT=" + std::to_string(edit) +
                "; endmodule\n", driver->sm, "export-consumer.sv", "", driver->options));
            (void)c->getSemanticDiagnostics();
            return c;
        };
        auto current = make(false), native = make(true);
        const auto diagnostics = DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics());
        INFO(diagnostics);
        CHECK(current->hasIssuedErrors() == outside);
        CHECK(diagnostics == DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics()));
        if (edit) CHECK(current->hasImportedInstanceBodies() == !outside);
        current->offerInstanceBodies(current);
    }
    CHECK((cache->status().hits > 0) == !outside);
    CHECK(cache->status().budgetUnlimited);
}

TEST_CASE("Disjoint cached specializations preserve native warning and package usage profiles",
          "[scope-semantic][scope-full-owner-profiles]") {
    const bool full = GENERATE(false, true);
    const bool overridden = GENERATE(false, true);
    const bool conditional = GENERATE(false, true);
    const bool earlyIndex = GENERATE(false, true);
    const bool namedAssertion = GENERATE(false, true);
    const bool externalClass = GENERATE(false, true);
    CAPTURE(full, overridden, conditional, earlyIndex, namedAssertion, externalClass);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"settings"},
        .modules = std::vector<std::string>{"counter"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --timescale 1ns/1ps --top top") +
             (full ? " --top zz_full_context -G Q=2" : "")}};
    std::string fixed = R"(
package settings;
  parameter int DEFAULT_W=4;
  parameter time DEFAULT_DELAY=2ns;
endpackage
module counter #(parameter int W=settings::DEFAULT_W,
                 parameter time DLY=settings::DEFAULT_DELAY);
  logic [W-1:0] unsigned_value;
  logic signed [W-1:0] signed_value;
  initial begin
    unsigned_value=1;
    signed_value=2;
    unsigned_value=unsigned_value + signed_value;
    #(DLY);
  end
endmodule
)";
    if (conditional) {
        const std::string original = "DLY=settings::DEFAULT_DELAY";
        fixed.replace(fixed.find(original), original.size(),
                      "DLY=1'b0 ? settings::DEFAULT_DELAY : 0");
    }
    if (namedAssertion) {
        fixed.insert(fixed.find("  initial begin"),
            "  logic clk;\n"
            "  Check_A: assert property (@(posedge clk) unsigned_value == signed_value);\n");
    }
    if (externalClass) {
        fixed.insert(0,
            "class trace_item #(int W=1);\n"
            "  int external_only;\n"
            "  function int decode(input logic [W-1:0] instruction);\n"
            "    case (instruction) 32'h12345678: return W; endcase\n"
            "    return 0;\n"
            "  endfunction\n"
            "endclass\n");
        fixed.insert(fixed.find("  initial begin"),
            "  trace_item #(W) item;\n"
            "  initial begin item=new(); unsigned_value=item.decode(0); end\n");
    }
    files.write(files.root / "fixed.sv", fixed);
    auto text = [&](int edit) {
        const std::string args = overridden ? ", .DLY(0)" : "";
        const std::string caller = externalClass && edit != 1
            ? "initial $display(\"%0d\", z_first.item.external_only); " : "";
        return "module top #(parameter Q=1); "
               "counter #(.W(4)" + args + ") z_first(); "
               "counter #(.W(16)" + args + ") a_other(); "
               "counter #(.W(4)" + args + ") m_duplicate(); "
               "localparam int EDIT=" + std::to_string(edit) + "; " + caller + "endmodule\n" +
               (full ? "module zz_full_context; endmodule\n" : "");
    };
    files.write(files.root / "consumer.sv", text(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    for (int edit = 0; edit < 3; ++edit) {
        auto make = [&](bool native) {
            auto c = std::make_shared<ast::Compilation>(driver->options);
            if (native) {
                // A complete ordinary parse, with no shared declaration owner:
                // shared-library usage itself is part of the contract under test.
                const auto userBuffer = driver->sm.assignText(text(edit));
                driver->sm.addLineDirective(SourceLocation(userBuffer.id, 0), 2,
                                            "profiles-consumer.sv", 0);
                const SourceBuffer buffers[] = {
                    driver->sm.readSource(files.root / "fixed.sv").value(), userBuffer};
                c->addSyntaxTree(syntax::SyntaxTree::fromBuffers(buffers, driver->sm, driver->options));
            }
            else {
                REQUIRE(server::importTrustedUvm(*c, driver->sm, driver->options));
                c->addSyntaxTree(syntax::SyntaxTree::fromText(
                    text(edit), driver->sm, "profiles-consumer.sv", "", driver->options));
            }
            if (earlyIndex) {
                InstanceIndexer instances;
                instances.reset(&c->getRoot());
            }
            (void)c->getSemanticDiagnostics();
            return c;
        };
        auto current = make(false), native = make(true);
        const auto actual = DiagnosticEngine::reportAll(driver->sm, current->getSemanticDiagnostics());
        const auto expected = DiagnosticEngine::reportAll(driver->sm, native->getSemanticDiagnostics());
        INFO("semantic current:\n" << actual << "\nNative:\n" << expected);
        CHECK_FALSE(current->hasIssuedErrors());
        CHECK(actual == expected);
        analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager am(options), nm(options);
        current->freeze(); am.analyze(*current); current->unfreeze();
        native->freeze(); nm.analyze(*native); native->unfreeze();
        auto actualFlow = am.getDiagnostics(), nativeFlow = nm.getDiagnostics();
        actualFlow.sort(driver->sm);
        nativeFlow.sort(driver->sm);
        const auto a = DiagnosticEngine::reportAll(driver->sm, actualFlow);
        const auto n = DiagnosticEngine::reportAll(driver->sm, nativeFlow);
        INFO("flow current:\n" << a << "\nNative:\n" << n);
        CHECK(diagnosticMessages(driver->sm, actualFlow) ==
              diagnosticMessages(driver->sm, nativeFlow));
        if (edit) CHECK(current->hasImportedInstanceBodies());
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().hits > 0);
    if (full) CHECK(cache->status().compactPublications == 0);
}

TEST_CASE("Assignment pattern type keys certify their original dependencies",
          "[scope-semantic][scope-assignment-type-keys]") {
    const bool full = GENERATE(false, true);
    const std::string mode = GENERATE("local", "fixed", "fixed-alias", "member", "external");
    const bool reusable = mode != "external";
    CAPTURE(full, mode);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"fixed_keys"},
        .instances = std::vector<std::string>{"top.u"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --top top") + (full ? " -G Q=2" : "")}};
    const auto key = mode == "fixed-alias" ? "key_t" : "pattern_key_t";
    const auto keyType = mode == "external" ? "type(mutable_keys::key)" :
                         mode == "fixed" ? "type(fixed_keys::key)" : "type(narrow)";
    const std::string keyDeclaration = mode == "member" || mode == "fixed-alias" ? "" :
        fmt::format("  typedef {} pattern_key_t;\n", keyType);
    const std::string setters = mode == "member" ? "first:32\'h5a, second:0" :
                                std::string(key) + ":32\'h5a, default:0";
    files.write(files.root / "fixed.sv", std::string(R"(
package fixed_keys; int key; typedef int key_t; endpackage
module stable(output logic[95:0] y);
  import fixed_keys::key_t;
  typedef struct packed {int first; longint second;} pair_t;
  int narrow;
)") + keyDeclaration + "  pair_t value='{" + setters + R"(};
  initial y=value;
endmodule
)");
    auto text = [](int edit) {
        return std::string("package mutable_keys; ") + (edit == 1 ? "longint" : "int") +
               " key; endpackage module top #(parameter Q=1); logic[95:0] y; stable u(.*); initial $display(y); endmodule\n";
    };
    files.write(files.root / "consumer.sv", text(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int edit=0; edit<3; ++edit) {
        auto make = [&](bool native) {
            auto c=std::make_shared<ast::Compilation>(driver->options);
            if (native) {
                const auto buffer=driver->sm.assignText(text(edit));
                driver->sm.addLineDirective(SourceLocation(buffer.id,0),2,"type-key-consumer.sv",0);
                const SourceBuffer buffers[]={driver->sm.readSource(files.root/"fixed.sv").value(),buffer};
                c->addSyntaxTree(syntax::SyntaxTree::fromBuffers(buffers,driver->sm,driver->options));
            }
            else {
                REQUIRE(server::importTrustedUvm(*c,driver->sm,driver->options));
                c->addSyntaxTree(syntax::SyntaxTree::fromText(text(edit),driver->sm,
                    "type-key-consumer.sv","",driver->options));
            }
            (void)c->getSemanticDiagnostics();
            return c;
        };
        auto current=make(false), native=make(true);
        const auto actual=DiagnosticEngine::reportAll(driver->sm,current->getSemanticDiagnostics());
        INFO(actual);
        CHECK_FALSE(current->hasIssuedErrors());
        CHECK(actual==DiagnosticEngine::reportAll(driver->sm,native->getSemanticDiagnostics()));
        const auto& body=current->getRoot().topInstances.front()->body.find("u")
                             ->as<ast::InstanceSymbol>().body;
        auto evaluate = [](const ast::InstanceBodySymbol& selected) {
            const auto value=selected.find("value");
            REQUIRE(value);
            const auto init=value->as<ast::VariableSymbol>().getInitializer();
            REQUIRE(init);
            ast::EvalContext context(ast::ASTContext(selected,ast::LookupLocation::max));
            return init->eval(context);
        };
        const auto& nativeBody=native->getRoot().topInstances.front()->body.find("u")
                                   ->as<ast::InstanceSymbol>().body;
        CHECK(evaluate(body)==evaluate(nativeBody));
        analysis::AnalysisOptions options{.flags=analysis::AnalysisFlags::CheckUnused};
        analysis::AnalysisManager am(options),nm(options);
        current->freeze();am.analyze(*current);current->unfreeze();
        native->freeze();nm.analyze(*native);native->unfreeze();
        CHECK(diagnosticMessages(driver->sm,am.getDiagnostics())==
              diagnosticMessages(driver->sm,nm.getDiagnostics()));
        if (!reusable) {
            std::string_view reason;
            CHECK_FALSE(current->prepareInstanceBodyReuse(body,&reason));
            CHECK_FALSE(reason.empty());
        }
        const bool imported = current->isImportedInstanceBody(body);
        current->offerInstanceBodies(current);
        const bool published = cache->status().publications > 0;
        std::string_view unexpectedDecline;
        if (reusable && ((edit && !imported) || !published))
            (void)current->prepareInstanceBodyReuse(body, &unexpectedDecline);
        CAPTURE(unexpectedDecline);
        if (edit) CHECK(imported == reusable);
        CHECK(published == reusable);
    }
    if (full) CHECK(cache->status().compactPublications==0);
}

TEST_CASE("Statement payloads close block declarations and timing dependencies",
          "[scope-semantic][scope-statement-field-closure]") {
    const std::string origin=GENERATE("local","fixed","mutable");
    const std::string form=GENERATE("unused-block-local","event-iff","repeat-event",
                                    "trigger-delay","wait","randcase","case-pattern");
    CAPTURE(origin,form);
    LibraryWorkspace files;
    const std::string control=origin=="local" ? "CONTROL" : "controls::VALUE";
    std::string body;
    if(form=="unused-block-local")
        body="initial begin : outer begin : inner int unused="+control+"; end end ";
    else if(form=="event-iff") body="always @(posedge clk iff "+control+") y=a; ";
    else if(form=="repeat-event") body="initial begin repeat ("+control+") @(posedge clk); y=a; end ";
    else if(form=="trigger-delay") body="event done; initial ->> #("+control+") done; ";
    else if(form=="wait") body="initial begin wait (a=="+control+") y=a; end ";
    else if(form=="randcase") body="initial randcase "+control+": y=a; 1: y=0; endcase ";
    else body="initial case(a) matches "+control+": y=1; default: y=0; endcase ";
    files.write(files.root/"fixed.sv",
        "module leaf(input int a,output int b); assign b=a+1; endmodule\n"
        "module stable(input logic clk,input int a,output int y,output int b); "
        "localparam int CONTROL=7; leaf safe_child(.*); "+body+"endmodule\n");
    if(origin=="fixed")
        files.write(files.root/"provider.sv","package controls; parameter int VALUE=7; endpackage\n");
    auto user=[&](int edit) {
        return (origin=="mutable" ? "package controls; parameter int VALUE="+
            std::to_string(edit==1 ? 8 : 7)+"; endpackage\n" : std::string{})+
            "module top; logic clk; int a,y,b; stable dut(.*); "+
            (edit==2 ? "initial missing_user=1; " : "")+"endmodule\n";
    };
    files.write(files.root/"consumer.sv",user(0));
    files.write(files.root/"design.f",std::string(origin=="fixed" ? "provider.sv\n" : "")+
        "fixed.sv\nconsumer.sv\n");
    struct Result {std::vector<std::string> semantic,flow;};
    std::vector<Result> expected;
    for(bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=origin=="fixed" ? std::vector<std::string>{"controls"} : std::vector<std::string>{},
            .instances=std::vector<std::string>{"top.dut"}};
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),"--single-unit --threads 1 --timescale 1ns/1ps --top top"}};
        Indexer indexer; ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                               files.root.string(),nullptr,true);
        REQUIRE(driver);
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,user(0),0,true);
        for(int edit=0;edit<4;++edit) {
            driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=user(edit)}}});
            driver->comp->prepareDiagnostics({});
            const auto& roots=driver->comp->getInstancesOfModule("top");
            REQUIRE(roots.size()==1);
            const auto& parent=roots.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
            const auto& leaf=parent.find("safe_child")->as<ast::InstanceSymbol>().body;
            auto& compilation=parent.getCompilation();
            const auto& diagnostics=compilation.getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm,diagnostics));
            CHECK(std::ranges::any_of(diagnostics,[](const auto& d) { return d.isError(); })==(edit==2));
            CHECK(compilation.isImportedInstanceBody(parent)==(enabled && origin!="mutable"));
            CHECK(compilation.isImportedInstanceBody(leaf)==enabled);
            Result result{diagnosticMessages(driver->sm,diagnostics),{}};
            analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
            analysis::AnalysisManager manager(opts);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            result.flow=diagnosticMessages(driver->sm,manager.getDiagnostics());
            if(enabled) {
                CHECK(result.semantic==expected.at(edit).semantic);
                CHECK(result.flow==expected.at(edit).flow);
            }
            else expected.push_back(std::move(result));
        }
    }
}

TEST_CASE("Class base constructor arguments close outside the ordinary member graph",
          "[scope-semantic][scope-class-base-call-closure]") {
    const std::string origin=GENERATE("local","fixed","mutable");
    const bool full=GENERATE(false,true);
    CAPTURE(origin,full);
    LibraryWorkspace files;
    const std::string control=origin=="local" ? "CONTROL" : "controls::VALUE";
    const std::string body="class Base; function new(input int p); endfunction endclass "
        "class Derived extends Base("+control+"); endclass Derived handle; initial handle=new; ";
    files.write(files.root/"fixed.sv",
        "module leaf(input int a,output int b); assign b=a+1; endmodule\n"
        "module stable(input logic clk,input int a,output int y,output int b); "
        "localparam int CONTROL=7; leaf safe_child(.*); "+body+"endmodule\n");
    if(origin=="fixed")
        files.write(files.root/"provider.sv","package controls; parameter int VALUE=7; endpackage\n");
    auto user=[&](int edit) {
        return (origin=="mutable" ? "package controls; parameter int VALUE="+
            std::to_string(edit==1 ? 8 : 7)+"; endpackage\n" : std::string{})+
            "module top #(parameter Q=1); logic clk; int a,y,b; stable dut(.*); "+
            (edit==2 ? "initial missing_user=1; " : "")+"endmodule\n";
    };
    files.write(files.root/"consumer.sv",user(0));
    files.write(files.root/"design.f",std::string(origin=="fixed" ? "provider.sv\n" : "")+
        "fixed.sv\nconsumer.sv\n");
    struct Result {std::vector<std::string> semantic,flow;};
    std::vector<Result> expected;
    for(bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=origin=="fixed" ? std::vector<std::string>{"controls"} : std::vector<std::string>{},
            .instances=std::vector<std::string>{"top.dut"}};
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),std::string("--single-unit --threads 1 --timescale 1ns/1ps --top top")+(full ? " -G Q=2" : "")}};
        Indexer indexer; ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                               files.root.string(),nullptr,true);
        REQUIRE(driver);
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,user(0),0,true);
        for(int edit=0;edit<4;++edit) {
            driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=user(edit)}}});
            driver->comp->prepareDiagnostics({});
            const auto& roots=driver->comp->getInstancesOfModule("top");
            REQUIRE(roots.size()==1);
            const auto& parent=roots.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
            const auto& leaf=parent.find("safe_child")->as<ast::InstanceSymbol>().body;
            auto& compilation=parent.getCompilation();
            const auto& diagnostics=compilation.getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm,diagnostics));
            CHECK(std::ranges::any_of(diagnostics,[](const auto& d) { return d.isError(); })==(edit==2));
            CHECK(compilation.isImportedInstanceBody(parent)==(enabled && origin!="mutable"));
            CHECK(compilation.isImportedInstanceBody(leaf)==enabled);
            Result result{diagnosticMessages(driver->sm,diagnostics),{}};
            analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
            analysis::AnalysisManager manager(opts);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            result.flow=diagnosticMessages(driver->sm,manager.getDiagnostics());
            if(enabled) {
                CHECK(result.semantic==expected.at(edit).semantic);
                CHECK(result.flow==expected.at(edit).flow);
            }
            else expected.push_back(std::move(result));
        }
    }
}

TEST_CASE("Coverage selector targets close their otherwise hidden symbol dependency",
          "[scope-semantic][scope-coverage-target-closure]") {
    const std::string origin=GENERATE("local","fixed","mutable","mutable-hierarchy");
    const bool full=GENERATE(false,true);
    const bool bin=GENERATE(false,true);
    CAPTURE(origin,full,bin);
    LibraryWorkspace files;
    const std::string target=std::string(origin=="local" ? "cp" : origin=="mutable-hierarchy" ? "top.cg.cp" : "controls::cg.cp")+(bin ? ".hit" : "");
    files.write(files.root/"fixed.sv",
        "module leaf(input int a,output int b); assign b=a+1; endmodule\n"
        "module stable(input logic clk,input int a,output int y,output int b); "
        "leaf safe_child(.*); assign y=a; covergroup own_group; cp: coverpoint a { bins hit={0}; } "
        "other: coverpoint a; cr: cross cp,other { bins pick=binsof("+target+"); } "
        "endgroup own_group cg=new; endmodule\n");
    if(origin=="fixed")
        files.write(files.root/"provider.sv","package controls; bit [6:0] value; "
            "covergroup ext; cp: coverpoint value { bins hit={0}; } endgroup ext cg=new; endpackage\n");
    auto user=[&](int edit) {
        return (origin=="mutable" ? "package controls; bit ["+std::to_string(edit==1 ? 7 : 6)+
                ":0] value; covergroup ext; cp: coverpoint value { bins hit={0}; } endgroup ext cg=new; endpackage\n" : std::string{})+
            "module top #(parameter Q=1); logic clk; int a,y,b; "+
            (origin=="mutable-hierarchy" ? "bit ["+std::to_string(edit==1 ? 7 : 6)+
                ":0] value; covergroup ext; cp: coverpoint value { bins hit={0}; } endgroup ext cg=new; " : std::string{})+
            "stable dut(.*); "+(edit==2 ? "initial missing_user=1; " : "")+"endmodule\n";
    };
    files.write(files.root/"consumer.sv",user(0));
    files.write(files.root/"design.f",std::string(origin=="fixed" ? "provider.sv\n" : "")+
        "fixed.sv\nconsumer.sv\n");
    struct Result {std::vector<std::string> semantic,flow; std::vector<uint64_t> widths;};
    std::vector<Result> expected;
    for(bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=origin=="fixed" ? std::vector<std::string>{"controls"} : std::vector<std::string>{},
            .instances=std::vector<std::string>{"top.dut"}};
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),std::string("--single-unit --threads 1 --timescale 1ns/1ps --top top")+(full ? " -G Q=2" : "")}};
        Indexer indexer; ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                               files.root.string(),nullptr,true);
        REQUIRE(driver);
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,user(0),0,true);
        for(int edit=0;edit<4;++edit) {
            driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=user(edit)}}});
            driver->comp->prepareDiagnostics({});
            const auto& roots=driver->comp->getInstancesOfModule("top");
            REQUIRE(roots.size()==1);
            const auto& parent=roots.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
            const auto& leaf=parent.find("safe_child")->as<ast::InstanceSymbol>().body;
            auto& compilation=parent.getCompilation();
            const auto& diagnostics=compilation.getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm,diagnostics));
            CHECK(std::ranges::any_of(diagnostics,[](const auto& d) { return d.isError(); })==(edit==2));
            CHECK(compilation.isImportedInstanceBody(parent)==(enabled && !origin.starts_with("mutable")));
            CHECK(compilation.isImportedInstanceBody(leaf)==enabled);
            if(!enabled && origin.starts_with("mutable")) {
                std::string_view reason;
                const bool certified=compilation.prepareInstanceBodyReuse(parent,&reason);
                INFO("direct certificate refusal: " << reason);
                CHECK_FALSE(certified);
            }
            Result result{diagnosticMessages(driver->sm,diagnostics),{}, {}};
            auto targets=ast::makeVisitor([&](auto& visitor,const ast::ConditionBinsSelectExpr& expr) {
                const auto& point=expr.target.kind==ast::SymbolKind::CoverageBin
                    ? expr.target.getParentScope()->asSymbol() : expr.target;
                if(point.kind==ast::SymbolKind::Coverpoint)
                    result.widths.push_back(point.as<ast::CoverpointSymbol>().getType().getBitWidth());
                visitor.visitDefault(expr);
            });
            parent.visit(targets);
            REQUIRE(result.widths.size()==1);
            CHECK(result.widths.front()==(origin=="local" ? 32 : origin.starts_with("mutable") && edit==1 ? 8 : 7));
            analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
            analysis::AnalysisManager manager(opts);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            result.flow=diagnosticMessages(driver->sm,manager.getDiagnostics());
            if(enabled) {
                CHECK(result.widths==expected.at(edit).widths);
                CHECK(result.semantic==expected.at(edit).semantic);
                CHECK(result.flow==expected.at(edit).flow);
            }
            else expected.push_back(std::move(result));
        }
    }
}

TEST_CASE("Class interface contracts close implemented and extended provider dependencies",
          "[scope-semantic][scope-class-interface-closure]") {
    const std::string origin=GENERATE("local","fixed","mutable");
    const bool full=GENERATE(false,true);
    const bool bridge=GENERATE(false,true);
    CAPTURE(origin,full,bridge);
    LibraryWorkspace files;
    auto contract=[](bool extra) {
        return std::string("interface class Contract; pure virtual function int value(); ")+
            (extra ? "pure virtual function int added(); " : "")+"endclass ";
    };
    const std::string provider=origin=="local" ? "Contract" : "controls::Contract";
    files.write(files.root/"fixed.sv",
        "module leaf(input int a,output int b); assign b=a+1; endmodule\n"
        "module stable(input logic clk,input int a,output int y,output int b); "
        "leaf safe_child(.*); assign y=a; "+(origin=="local" ? contract(false) : "")+
        (bridge ? "interface class Bridge extends "+provider+"; endclass " : "")+
        "class Impl implements "+(bridge ? "Bridge" : provider)+"; "
        "virtual function int value(); return 1; endfunction endclass "
        "Impl handle; initial handle=new; endmodule\n");
    if(origin=="fixed")
        files.write(files.root/"provider.sv","package controls; "+contract(false)+"endpackage\n");
    auto user=[&](int edit) {
        return (origin=="mutable" ? "package controls; "+contract(edit==1)+"endpackage\n" : std::string{})+
            "module top #(parameter Q=1); logic clk; int a,y,b; stable dut(.*); "+
            (edit==2 ? "initial missing_user=1; " : "")+"endmodule\n";
    };
    files.write(files.root/"consumer.sv",user(0));
    files.write(files.root/"design.f",std::string(origin=="fixed" ? "provider.sv\n" : "")+
        "fixed.sv\nconsumer.sv\n");
    struct Result {std::vector<std::string> semantic,flow;};
    std::vector<Result> expected;
    for(bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=origin=="fixed" ? std::vector<std::string>{"controls"} : std::vector<std::string>{},
            .instances=std::vector<std::string>{"top.dut"}};
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),std::string("--single-unit --threads 1 --timescale 1ns/1ps --top top")+(full ? " -G Q=2" : "")}};
        Indexer indexer; ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                               files.root.string(),nullptr,true);
        REQUIRE(driver);
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,user(0),0,true);
        for(int edit=0;edit<4;++edit) {
            driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=user(edit)}}});
            driver->comp->prepareDiagnostics({});
            const auto& roots=driver->comp->getInstancesOfModule("top");
            REQUIRE(roots.size()==1);
            const auto& parent=roots.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
            const auto& leaf=parent.find("safe_child")->as<ast::InstanceSymbol>().body;
            auto& compilation=parent.getCompilation();
            const auto& diagnostics=compilation.getSemanticDiagnostics();
            INFO(DiagnosticEngine::reportAll(driver->sm,diagnostics));
            CHECK(std::ranges::any_of(diagnostics,[](const auto& d) { return d.isError(); })==(edit==2 || (edit==1 && origin=="mutable")));
            CHECK(compilation.isImportedInstanceBody(parent)==(enabled && !origin.starts_with("mutable")));
            CHECK(compilation.isImportedInstanceBody(leaf)==enabled);
            if(!enabled && origin.starts_with("mutable")) {
                std::string_view reason;
                const bool certified=compilation.prepareInstanceBodyReuse(parent,&reason);
                INFO("direct certificate refusal: " << reason);
                CHECK_FALSE(certified);
            }
            Result result{diagnosticMessages(driver->sm,diagnostics),{}};
            analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                                  analysis::AnalysisFlags::CheckShadow};
            analysis::AnalysisManager manager(opts);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            result.flow=diagnosticMessages(driver->sm,manager.getDiagnostics());
            if(enabled) {
                CHECK(result.semantic==expected.at(edit).semantic);
                CHECK(result.flow==expected.at(edit).flow);
            }
            else expected.push_back(std::move(result));
        }
    }
}

TEST_CASE("Frozen pattern variables and loop metadata retain native semantics",
          "[scope-semantic][scope-pattern-loop-metadata]") {
    const bool full = GENERATE(false, true);
    const bool pattern = GENERATE(false, true);
    CAPTURE(full, pattern);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --top top") + (full ? " -G Q=2" : "")}};
    files.write(files.root / "fixed.sv", std::string(R"(
module stable(output int result);
  typedef struct packed {int first; int second;} pair_t;
  function automatic int sum(input pair_t value);
    int table_values[2][3];
    int total=0;
    foreach (table_values[i,j]) table_values[i][j]=i+j;
    foreach (table_values[,j]) total+=table_values[0][j];
    for (int unused=0; total<0; ) break;
)") + (pattern ? R"(
    if (value matches '{first:.v, second:.*}) total+=v;
    case (value) matches
      '{first:0, second:.v}: total+=v;
      default: total+=value.second;
    endcase
)" : "    total+=value.first+value.second;\n") + R"(
    return total;
  endfunction
  initial result=sum('{1,2});
endmodule
)");
    auto text = [](int edit) {
        return "module top #(parameter Q=1); int result; stable u(.*); "
               "initial $display(result); localparam EDIT=" + std::to_string(edit) +
               "; endmodule\n";
    };
    files.write(files.root / "consumer.sv", text(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    for (int edit=0; edit<3; ++edit) {
        auto make = [&](bool native) {
            auto c=std::make_shared<ast::Compilation>(driver->options);
            if (native) {
                const auto buffer=driver->sm.assignText(text(edit));
                driver->sm.addLineDirective(SourceLocation(buffer.id,0),2,"metadata-consumer.sv",0);
                const SourceBuffer buffers[]={driver->sm.readSource(files.root/"fixed.sv").value(),buffer};
                c->addSyntaxTree(syntax::SyntaxTree::fromBuffers(buffers,driver->sm,driver->options));
            }
            else {
                REQUIRE(server::importTrustedUvm(*c,driver->sm,driver->options));
                c->addSyntaxTree(syntax::SyntaxTree::fromText(text(edit),driver->sm,
                    "metadata-consumer.sv","",driver->options));
            }
            (void)c->getSemanticDiagnostics();
            return c;
        };
        auto current=make(false), native=make(true);
        const auto actual=DiagnosticEngine::reportAll(driver->sm,current->getSemanticDiagnostics());
        INFO(actual);
        CHECK_FALSE(current->hasIssuedErrors());
        CHECK(actual==DiagnosticEngine::reportAll(driver->sm,native->getSemanticDiagnostics()));
        analysis::AnalysisOptions options{.flags=analysis::AnalysisFlags::CheckUnused};
        analysis::AnalysisManager am(options),nm(options);
        current->freeze();am.analyze(*current);current->unfreeze();
        native->freeze();nm.analyze(*native);native->unfreeze();
        CHECK(diagnosticMessages(driver->sm,am.getDiagnostics())==
              diagnosticMessages(driver->sm,nm.getDiagnostics()));
        if (edit) CHECK(current->hasImportedInstanceBodies());
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().hits>0);
}

TEST_CASE("Complete body tracking preserves native warning text and instance counts",
          "[scope-semantic][scope-native-diagnostic-representative]") {
    const bool interfaceArray = GENERATE(false, true);
    const int externalAccess = GENERATE(0, 1, 2);
    CAPTURE(interfaceArray, externalAccess);
    std::string source = R"(
module leaf #(parameter int N=0);
    if (N != 0) begin : warn_g
        logic unused_signal;
        logic live;
        initial $display("%d", live);
        localparam bit loses_bits = 8'd255;
    end
endmodule
)";
    source += interfaceArray ? R"(
interface width_if #(parameter int WIDTH=2); endinterface
module mid(width_if bus[2]);
    if (bus[1].WIDTH == 3) begin : chosen
        leaf #(.N(1)) child();
    end
endmodule
module probe_top;
    width_if same[2]();
    width_if changed[2]();
    defparam changed[1].WIDTH=3;
    mid m1(same);
    mid m2(changed);
)"
                             : R"(
module mid;
    if ($sformatf("%m") == "probe_top.m2") begin : chosen
        leaf #(.N(1)) child();
    end
endmodule
module probe_top;
    mid m1();
    mid m2();
)";
    source += "    leaf #(.N(1)) expected();\n";
    if (externalAccess == 1)
        source += "    initial $display(\"%d\", m2.chosen.child.warn_g.live);\n";
    if (externalAccess == 2)
        source += "    initial m2.chosen.child.warn_g.live = 1'b1;\n";
    source += "endmodule\n";
    SourceManager sources;
    const auto tree = syntax::SyntaxTree::fromText(source, sources);
    ast::CompilationOptions options;
    options.topModules.emplace("probe_top");
    std::string nativeSemantics;
    std::string nativeDataflow;
    for (int tracking : {0, 1, 2, 3}) {
        CAPTURE(tracking);
        const bool complete = tracking == 1 || tracking == 2;
        ast::Compilation compilation(Bag{options});
        if (tracking == 1)
            compilation.enableInstanceBodyReferenceTracking(true);
        else if (tracking == 2)
            compilation.enableScopedInstanceBodyReferenceTracking({"probe_top.m2.chosen.child"});
        else if (tracking == 3)
            compilation.enableScopedInstanceBodyReferenceTracking({"probe_top.m1"});
        compilation.addSyntaxTree(tree);
        const auto semantics =
            DiagnosticEngine::reportAll(sources, compilation.getSemanticDiagnostics());
        const auto& top = compilation.getRoot().topInstances.front()->body;
        auto instance = [&](std::string_view name) -> const ast::InstanceSymbol& {
            const auto* member = top.find(name);
            REQUIRE(member);
            return member->as<ast::InstanceSymbol>();
        };
        const auto& alias = instance("m2");
        const auto& expected = instance("expected");
        CHECK(compilation.getCanonicalInstanceBody(alias) ==
              (externalAccess == 2 ? nullptr : &instance("m1").body));
        CHECK(compilation.getCanonicalInstanceBody(expected) == nullptr);
        CHECK(compilation.getDefinitionInstanceCount(expected.getDefinition()) ==
              (complete || externalAccess != 0 ? 2 : 1));
        CHECK(compilation.getDiagnosticDefinitionInstanceCount(expected.getDefinition()) ==
              (externalAccess != 0 ? 2 : 1));

        analysis::AnalysisManager analysis({.flags = analysis::AnalysisFlags::CheckUnused});
        compilation.freeze();
        analysis.analyze(compilation);
        compilation.unfreeze();
        const auto dataflow = DiagnosticEngine::reportAll(sources, analysis.getDiagnostics());
        if (tracking != 0) {
            CHECK(semantics == nativeSemantics);
            CHECK(dataflow == nativeDataflow);
            if (complete) {
                const auto* chosen = alias.body.find("chosen");
                REQUIRE(chosen);
                CHECK(chosen->as<ast::GenerateBlockSymbol>().find("child"));
            }
        }
        else {
            REQUIRE(semantics.find("changes value") != std::string::npos);
            REQUIRE(dataflow.find("unused_signal") != std::string::npos);
            nativeSemantics = semantics;
            nativeDataflow = dataflow;
        }
    }
}

TEST_CASE("Deferred instance binding preserves the native diagnostic occurrences",
          "[scope-semantic][scope-deferred-alias-occurrences]") {
    const int access = GENERATE(0, 1, 2);
    CAPTURE(access);
    SourceManager sources;
    auto fixed = std::make_shared<ast::Compilation>();
    fixed->addSyntaxTree(syntax::SyntaxTree::fromText(R"(
module leaf(input logic a, output logic b);
    logic unused_signal;
    logic live;
    assign b = a;
    initial $display("%d", live);
endmodule
module bridge(input logic a, output logic b);
    leaf child(a, b);
endmodule
module mid(input logic a, output logic b);
    bridge child(a, b);
endmodule
)", sources, "fixed.sv"));
    (void)fixed->getSemanticDiagnostics();
    ast::CompilationOptions options;
    options.topModules.emplace("top");
    std::string consumer = R"(
module top(input logic a, output logic [1:0] b);
    mid one(a, b[0]);
    mid two(a, b[1]);
)";
    if (access == 1)
        consumer += R"(initial $display("%d", two.child.child.live);)";
    else if (access == 2)
        consumer += "initial two.child.child.live = 1'b1;";
    consumer += "\nendmodule";
    auto tree = syntax::SyntaxTree::fromText(consumer, sources, "consumer.sv");
    std::string eagerSemantics, eagerDataflow;
    for (bool defer : {false, true}) {
        ast::Compilation compilation(Bag{options});
        for (auto name : {"leaf", "bridge", "mid"})
            compilation.importDefinition(fixed, name, sources);
        compilation.enableScopedInstanceBodyReferenceTracking(
            {"top"}, /*indexReferencesDuringBinding=*/false, /*deferAliasBinding=*/defer);
        compilation.addSyntaxTree(tree);
        const auto& diagnostics = compilation.getSemanticDiagnostics();
        const auto& top = compilation.getRoot().topInstances.front()->body;
        const auto& one = top.find<ast::InstanceSymbol>("one");
        const auto& two = top.find<ast::InstanceSymbol>("two");
        auto leaf = [](const ast::InstanceSymbol& instance) -> const ast::InstanceSymbol& {
            const auto& bridge = instance.body.find<ast::InstanceSymbol>("child");
            return bridge.body.find<ast::InstanceSymbol>("child");
        };
        const auto& definition = leaf(one).getDefinition();
        const size_t nativeCount = access ? 2 : 1;
        CHECK(compilation.getCanonicalInstanceBody(two) == (access == 2 ? nullptr : &one.body));
        CHECK(compilation.getDefinitionInstanceCount(definition) == (defer ? nativeCount : 2));
        CHECK(compilation.getDiagnosticDefinitionInstanceCount(definition) == nativeCount);
        REQUIRE(compilation.prepareInstanceBodyReuse(one.body));
        compilation.finishInstanceBodyAdmission();
        // A later navigation request can materialize an unretained alias.
        CHECK(&leaf(two).getDefinition() == &definition);
        CHECK(compilation.getDefinitionInstanceCount(definition) == 2);
        CHECK(compilation.getDiagnosticDefinitionInstanceCount(definition) == nativeCount);
        analysis::AnalysisManager analysis({.flags = analysis::AnalysisFlags::CheckUnused});
        compilation.freeze();
        analysis.analyze(compilation);
        compilation.unfreeze();
        const auto semantics = DiagnosticEngine::reportAll(sources, diagnostics);
        const auto dataflow = DiagnosticEngine::reportAll(sources, analysis.getDiagnostics());
        if (defer) {
            CHECK(semantics == eagerSemantics);
            CHECK(dataflow == eagerDataflow);
        }
        else {
            eagerSemantics = semantics;
            eagerDataflow = dataflow;
            REQUIRE(dataflow.find("unused_signal") != std::string::npos);
        }
    }
}

TEST_CASE("Imported fixed definitions preserve native instantiation metadata",
          "[scope-semantic][scope-dormant-discovery]") {
    const bool full = GENERATE(false, true);
    const bool active = GENERATE(false, true);
    const int hierarchyEffect = GENERATE(0, 1, 2);
    const bool hierarchicalWrite = hierarchyEffect != 0;
    CAPTURE(full, active, hierarchyEffect);
    LibraryWorkspace files;
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"settings"},
        .modules = std::vector<std::string>{"container"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),
         std::string("--single-unit --threads 1 --timescale 1ns/1ps --top top") +
         (full ? " -G Q=2" : "")}};
    std::string fixed = R"(
package settings;
  parameter time UNUSED_DELAY=2ns;
  parameter time INTRA_DELAY=3ns;
endpackage
module counter #(parameter W=4, parameter time DLY=0);
  logic [W-1:0] unsigned_value;
  logic signed [W-1:0] signed_value;
  logic delayed;
  always @(unsigned_value) delayed <= #(settings::INTRA_DELAY) unsigned_value[0];
  initial $display("%b", delayed);
  initial begin
    unsigned_value=1; signed_value=2;
    unsigned_value=unsigned_value+signed_value;
    #(DLY);
  end
endmodule
module container #(parameter W=4);
  if (1'b0) begin : g_dormant
    counter #(.W(16), .DLY(settings::UNUSED_DELAY)) unused();
  end
  counter #(.W(W)) u_real();
endmodule
)";
    if (active)
        fixed.replace(fixed.find("if (1'b0)"), std::string_view("if (1'b0)").size(), "if (1'b1)");
    if (hierarchicalWrite) {
        if (hierarchyEffect == 2) {
            const auto end = fixed.find("endmodule\nmodule container");
            REQUIRE(end != std::string::npos);
            fixed.insert(end,
                "  function automatic int poke();\n"
                "    unsigned_value=0; return 0;\n"
                "  endfunction\n");
        }
        const auto at = fixed.find("  counter #(.W(W)) u_real();");
        REQUIRE(at != std::string::npos);
        fixed.insert(at,
            std::string("  counter #(.W(W)) other();\n") +
            (hierarchyEffect == 1 ? "  initial u_real.unsigned_value=0;\n"
                                  : "  initial void'(u_real.poke());\n"));
    }
    auto user = [](int edit) {
        return "module top #(parameter Q=1); container #(.W(4)) a_first(); "
               "container #(.W(16)) z_other(); container #(.W(4)) m_duplicate(); "
               "localparam int EDIT=" + std::to_string(edit) + "; endmodule\n";
    };
    files.write(files.root / "fixed.sv", fixed);
    files.write(files.root / "consumer.sv", user(0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(indexer, client, config, {"design.f"},
                                                            files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    for (int edit = 0; edit < 3; ++edit) {
        auto make = [&](bool native) {
            auto c = std::make_shared<ast::Compilation>(driver->options);
            if (native) {
                const auto buffer = driver->sm.assignText(user(edit));
                driver->sm.addLineDirective(SourceLocation(buffer.id,0),2,"dormant-consumer.sv",0);
                const SourceBuffer buffers[] = {driver->sm.readSource(files.root / "fixed.sv").value(),buffer};
                c->addSyntaxTree(syntax::SyntaxTree::fromBuffers(buffers,driver->sm,driver->options));
            }
            else {
                REQUIRE(server::importTrustedUvm(*c,driver->sm,driver->options));
                c->addSyntaxTree(syntax::SyntaxTree::fromText(user(edit),driver->sm,
                    "dormant-consumer.sv","",driver->options));
            }
            (void)c->getSemanticDiagnostics();
            return c;
        };
        auto current=make(false), native=make(true);
        if (hierarchicalWrite && edit) {
            auto instance = [](ast::Compilation& c) -> const ast::InstanceBodySymbol& {
                const auto parent = c.getRoot().topInstances.front()->body.find("a_first");
                REQUIRE(parent);
                return parent->as<ast::InstanceSymbol>().body;
            };
            const auto& cachedParent = instance(*current);
            CHECK(current->isImportedInstanceBody(cachedParent));
            const auto cachedOther = cachedParent.find("u_real");
            const auto nativeOther = instance(*native).find("u_real");
            REQUIRE(cachedOther);
            REQUIRE(nativeOther);
            CHECK(bool(current->getCanonicalInstanceBody(cachedOther->as<ast::InstanceSymbol>())) ==
                  bool(native->getCanonicalInstanceBody(nativeOther->as<ast::InstanceSymbol>())));
        }
        const auto semantic=DiagnosticEngine::reportAll(driver->sm,current->getSemanticDiagnostics());
        const auto expected=DiagnosticEngine::reportAll(driver->sm,native->getSemanticDiagnostics());
        INFO("current:\n" << semantic << "\nNative:\n" << expected);
        CHECK(semantic==expected);
        auto usage = [](const ast::Compilation& c, std::string_view name) {
            const auto package = c.getPackage("settings");
            REQUIRE(package);
            const auto delay = package->find(name);
            REQUIRE(delay);
            REQUIRE(delay->getSyntax());
            return c.isReferenced(*delay->getSyntax());
        };
        for (const auto name : {"UNUSED_DELAY", "INTRA_DELAY"}) {
            CAPTURE(name);
            CHECK(usage(*current, name) == usage(*native, name));
        }
        analysis::AnalysisOptions options{.flags=analysis::AnalysisFlags::CheckUnused};
        analysis::AnalysisManager am(options),nm(options);
        current->freeze();am.analyze(*current);current->unfreeze();
        native->freeze();nm.analyze(*native);native->unfreeze();
        auto flowDiagnostics = am.getDiagnostics(), nativeDiagnostics = nm.getDiagnostics();
        flowDiagnostics.sort(driver->sm);
        nativeDiagnostics.sort(driver->sm);
        const auto flow=DiagnosticEngine::reportAll(driver->sm,flowDiagnostics);
        const auto wanted=DiagnosticEngine::reportAll(driver->sm,nativeDiagnostics);
        INFO("flow current:\n" << flow << "\nNative:\n" << wanted);
        CHECK(diagnosticMessages(driver->sm, flowDiagnostics) ==
              diagnosticMessages(driver->sm, nativeDiagnostics));
        current->offerInstanceBodies(current);
    }
    CHECK(cache->status().hits>0);
}

TEST_CASE("Independent fixed declarations isolate erroneous native unit bindings",
          "[scope-semantic][scope-unit-isolation]") {
    const std::string mode = GENERATE("independent", "wildcard-shadow", "explicit-unit",
                                      "deferred-unit", "macro-shared", "generic-qualifier", "member-name-collision", "opaque-name-collision");
    const bool packageSelected = GENERATE(false, true);
    CAPTURE(mode, packageSelected);
    LibraryWorkspace files;
    files.write(files.root / "native.sv",
                "task bad_helper(); endtask\n"
                "task bad_caller(); bad_helper(1); endtask\n"
                "parameter int WIDTH=9; parameter int UNIT_WIDTH=9;\n" +
                std::string(mode == "opaque-name-collision" ? "parameter int counter=7;\n" : ""));
    files.write(files.root / "fixed.sv",
                "module stable(input int a,output int y);\n`ifdef UNUSED_PROBE\n"
                "wire disabled;\n`endif\nassign y=a+1; endmodule\n");
    std::string package = "package stable_pkg; parameter int WIDTH=4; ";
    if (mode == "explicit-unit")
        package += "typedef logic[$unit::WIDTH-1:0] word_t; ";
    else if (mode == "deferred-unit")
        package += "class Deferred #(type T); logic[UNIT_WIDTH-1:0] field; endclass ";
    else
        package += "typedef logic[WIDTH-1:0] word_t; class Local; "
                   "localparam int VALUE=3; int counter; endclass localparam int N=Local::VALUE; ";
    if (mode == "opaque-name-collision") package += "localparam int COUNT=counter; ";
    if (mode == "generic-qualifier")
        package += "class Deferred #(type T); logic[T::VALUE-1:0] field; endclass "
                   "function process current_process(); return process::self(); endfunction ";
    package += "endpackage\n";
    if (mode == "macro-shared") package = "`define LIB_VALUE 0\n" + package;
    files.write(files.root / "package.sv", package);
    files.write(files.root / "imports.sv", mode == "wildcard-shadow"
                    ? "import stable_pkg::*;\n" : "\n");
    const std::string original =
        "module top; int a,y; stable dut(.*); localparam int EDIT=0; " +
        std::string(mode == "macro-shared" ? "localparam int SHARED_VALUE=`LIB_VALUE; " : "") +
        std::string(mode == "generic-qualifier"
            ? "stable_pkg::Deferred#(stable_pkg::Local) object; " : "") +
        "endmodule\n" + std::string((mode == "member-name-collision" || mode == "opaque-name-collision")
            ? "module counter; endmodule\n" : "");
    files.write(files.root / "consumer.sv", original);
    files.write(files.root / "design.f",
                "native.sv\nfixed.sv\npackage.sv\nimports.sv\nconsumer.sv\n");
    std::vector<std::string> expected;
    for (bool enabled : {false, true}) {
        Config config;
        config.flagsByFile = std::vector<Config::FlagSource>{
            {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
        config.experimentalScopeSemanticCache = enabled;
        config.semanticCacheUnlimited = true;
        config.frozenSources = Config::FrozenSourcesConfig{
            .packages = packageSelected ? std::vector<std::string>{"stable_pkg"}
                                        : std::vector<std::string>{},
            .modules = std::vector<std::string>{"stable"}};
        Indexer indexer;
        ClientHarness client;
        auto driver = server::ServerDriver::createFromFileLists(
            indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
        REQUIRE(driver);
        if (enabled) {
            INFO(rfl::json::write(driver->scopeLibraryStatus()));
            const auto setting = driver->options.get<server::TrustedUvmImport>();
            const bool refused = packageSelected &&
                (mode == "explicit-unit" || mode == "deferred-unit" || mode == "opaque-name-collision");
            CHECK(bool(setting) == !refused);
            if (setting) {
                const auto library = setting->library;
                CHECK(library->definitions == std::vector<std::string>{"stable"});
                CHECK(library->packages == (packageSelected
                    ? std::vector<std::string>{"stable_pkg"} : std::vector<std::string>{}));
                CHECK_FALSE(library->files.contains((files.root / "native.sv").generic_string()));
                CHECK_FALSE(library->files.contains((files.root / "consumer.sv").generic_string()));
            }
        }
        const auto uri = URI::fromFile(files.root / "consumer.sv");
        driver->openDocument(uri, original, 1, true);
        for (int edit = 0; edit < 3; ++edit) {
            auto text = original;
            if (edit) {
                text.replace(text.find("EDIT=0"), 6, fmt::format("EDIT={}", edit));
                if (edit == 1) text.insert(text.find("endmodule"), "initial missing_user=1; ");
                driver->onDocDidChange({.textDocument = {.version = edit + 1, .uri = uri},
                    .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{.text = text}}});
            }
            const auto& body = driver->comp->getInstancesOfModule("top").front()->body;
            const auto diagnostics = DiagnosticEngine::reportAll(
                driver->sm, body.getCompilation().getSemanticDiagnostics());
            CHECK(diagnostics.find("too many arguments") != std::string::npos);
            CHECK((diagnostics.find("missing_user") != std::string::npos) == (edit == 1));
            if (enabled) CHECK(diagnostics == expected.at(edit));
            else expected.push_back(diagnostics);
        }
    }
}

TEST_CASE("Isolated fixed RTL closes typed ports and package references beside native errors",
          "[scope-semantic][scope-unit-type-closure]") {
    const std::string mode=GENERATE("closed","unit-alias","mixed-provider","unit-wildcard","unit-explicit");
    CAPTURE(mode);
    LibraryWorkspace files;
    files.write(files.root / "native.sv", "task bad_helper(); endtask\n"
                "task bad_caller(); bad_helper(1); endtask\n" +
                std::string(mode=="unit-alias" ? "typedef logic[3:0] external_word_t;\n" : ""));
    files.write(files.root / "types.sv", "package stable_types; parameter int WIDTH=4; "
                "typedef logic[WIDTH-1:0] word_t; endpackage\n");
    files.write(files.root / "leaf.sv", "module typed_leaf #(parameter type T=logic) "
                "(input T x,output T y); assign y=x; endmodule\n");
    const std::string portType=mode=="unit-alias" ? "external_word_t" :
        mode=="mixed-provider" ? "mutable_types::word_t" : "word_t";
    const bool unitImport=mode=="unit-wildcard" || mode=="unit-explicit";
    files.write(files.root / "fixed.sv", std::string(unitImport
        ? (mode=="unit-wildcard" ? "import stable_types::*;\n" : "import stable_types::word_t;\n") : "") + fmt::format(
                "module typed_stable {1}"
                "(input {0} x,output {0} y); localparam int TYPE_BITS=$bits({0}); "
                "typed_leaf #(.T({0})) child(.*); endmodule\n",portType,
                unitImport ? "" : "import stable_types::*; "));
    const std::string original = std::string(mode=="mixed-provider"
        ? "package mutable_types; typedef logic[3:0] word_t; endpackage\n" : "") +
                "module top; stable_types::word_t x,y; "
                "typed_stable dut(.*); localparam int EDIT=0; endmodule\n";
    files.write(files.root / "consumer.sv", original);
    files.write(files.root / "design.f", "native.sv\ntypes.sv\nleaf.sv\nfixed.sv\nconsumer.sv\n");
    std::vector<std::string> expected;
    for (bool enabled : {false,true}) {
        Config config;
        config.flagsByFile = std::vector<Config::FlagSource>{
            {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=std::vector<std::string>{"stable_types"},
            .modules=std::vector<std::string>{"typed_stable"}};
        Indexer indexer;
        ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(
            indexer,client,config,{"design.f"},files.root.string(),nullptr,true);
        REQUIRE(driver);
        if (enabled) {
            INFO(rfl::json::write(driver->scopeLibraryStatus()));
            const auto setting=driver->options.get<server::TrustedUvmImport>();
            REQUIRE(setting);
            CHECK((std::ranges::find(setting->library->definitions,"typed_stable") !=
                    setting->library->definitions.end())==(mode=="closed" || unitImport));
            REQUIRE(std::ranges::find(setting->library->definitions,"typed_leaf") !=
                    setting->library->definitions.end());
            CHECK(setting->library->packages==std::vector<std::string>{"stable_types"});
            if (mode=="unit-alias" || mode=="mixed-provider") {
                const auto& report=*setting->library->preparationReport;
                const auto name=mode=="unit-alias" ? "external_word_t" : "mutable_types";
                CHECK(std::ranges::any_of(report.refusals,[&](const auto& refusal) {
                    return std::ranges::find(refusal.sampleBindings,name)!=refusal.sampleBindings.end();
                }));
                CHECK(report.bindings<=8);
            }
            CHECK_FALSE(setting->library->files.contains((files.root/"native.sv").generic_string()));
            CHECK_FALSE(setting->library->files.contains((files.root/"consumer.sv").generic_string()));
            if (unitImport) {
                auto library=setting->library;
                const auto& owned=library->compilation->getSyntaxTrees();
                REQUIRE(owned.size()==1);
                std::string_view refusal;
                CHECK(server::trustedLibraryNamespaceMatches(*library,driver->sm,owned,&refusal));
                const auto& members=owned.front()->root().as<syntax::CompilationUnitSyntax>().members;
                std::vector<const syntax::MemberSyntax*> noImports,firstUnit,secondUnit;
                for (auto member:members) {
                    if (member->kind!=syntax::SyntaxKind::PackageImportDeclaration) noImports.push_back(member);
                    if (member->kind==syntax::SyntaxKind::ModuleDeclaration &&
                        member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText()=="typed_stable")
                        secondUnit.push_back(member);
                    else firstUnit.push_back(member);
                }
                std::vector<std::shared_ptr<syntax::SyntaxTree>> current{
                    syntax::SyntaxTree::selectCompilationUnitMembers(owned.front(),noImports,true)};
                CHECK_FALSE(server::trustedLibraryNamespaceMatches(*library,driver->sm,current,&refusal));
                CHECK(refusal=="missing-current-unit-import");
                current={syntax::SyntaxTree::selectCompilationUnitMembers(owned.front(),firstUnit,true),
                         syntax::SyntaxTree::selectCompilationUnitMembers(owned.front(),secondUnit,true)};
                CHECK_FALSE(server::trustedLibraryNamespaceMatches(*library,driver->sm,current,&refusal));
                CHECK(refusal=="compilation-unit-context");
                for (bool changed:{false,true}) {
                    SourceManager sources;
                    std::vector<SourceBuffer> buffers;
                    for (const auto& name:{"types.sv","leaf.sv","fixed.sv"}) {
                        auto path=files.root/name;
                        std::ifstream input(path);
                        std::string text((std::istreambuf_iterator<char>(input)),{});
                        if (changed && std::string_view(name)=="fixed.sv")
                            text.replace(text.find("stable_types"),std::string_view("stable_types").size(),
                                         "changed_types");
                        buffers.push_back(sources.assignText(path.string(),text));
                    }
                    current={syntax::SyntaxTree::fromBuffers(buffers,sources,driver->options)};
                    CHECK(server::trustedLibraryNamespaceMatches(*library,sources,current,&refusal)==!changed);
                    if (changed) CHECK(refusal=="unit-import-syntax");
                }
            }
        }
        const auto uri=URI::fromFile(files.root/"consumer.sv");
        driver->openDocument(uri,original,1,true);
        for (int edit=0;edit<3;++edit) {
            if (edit) {
                auto text=original;
                text.replace(text.find("EDIT=0"),6,fmt::format("EDIT={}",edit));
                if (edit==1) text.insert(text.find("endmodule"),"initial missing_user=1; ");
                driver->onDocDidChange({.textDocument={.version=edit+1,.uri=uri},
                    .contentChanges={lsp::TextDocumentContentChangeWholeDocument{.text=text}}});
            }
            const auto& instances=driver->comp->getInstancesOfModule("typed_stable");
            REQUIRE(instances.size()==1);
            if (enabled && (mode=="closed" || unitImport))
                CHECK(driver->hasCompatibleTrustedNamespace());
            const auto& body=instances.front()->body;
            CHECK(body.find("x")->as<ast::ValueSymbol>().getType().getBitWidth()==4);
            CHECK(body.find("TYPE_BITS")->as<ast::ParameterSymbol>().getValue().integer().as<int>()==4);
            CHECK(body.find("child")->as<ast::InstanceSymbol>().body.find("x")
                ->as<ast::ValueSymbol>().getType().getBitWidth()==4);
            const auto diagnostics=DiagnosticEngine::reportAll(
                driver->sm,body.getCompilation().getSemanticDiagnostics());
            CHECK(diagnostics.find("too many arguments")!=std::string::npos);
            CHECK((diagnostics.find("missing_user")!=std::string::npos)==(edit==1));
            if (enabled) CHECK(diagnostics==expected.at(edit));
            else expected.push_back(diagnostics);
        }
    }
}

TEST_CASE("Isolated definition templates defer instance edges to current-frame certification",
          "[scope-semantic][scope-deferred-instance-closure]") {
    LibraryWorkspace files;
    files.write(files.root/"native.sv","task bad_helper(); endtask\n"
                "task bad_caller(); bad_helper(1); endtask\n");
    files.write(files.root/"types.sv","package stable_types; typedef logic[3:0] word_t; endpackage\n");
    files.write(files.root/"fixed.sv",R"(
module leaf(output wire [3:0] y); assign y=4'b1010; endmodule
module parent import stable_types::*; #(parameter bit USE_VENDOR=0)(output word_t y);
  wire [3:0] data;
  leaf good(.y(data));
  if (USE_VENDOR) begin: vendor_branch
    missing_vendor vendor();
  end
  assign y=data;
endmodule
)");
    auto source=[](bool active) {
        return fmt::format("module top; wire [3:0] y; parent #(.USE_VENDOR({})) u(.*); endmodule\n",
                           int(active));
    };
    files.write(files.root/"consumer.sv",source(false));
    files.write(files.root/"design.f","native.sv\ntypes.sv\nfixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache=true;
    config.semanticCacheUnlimited=true;
    config.flagsByFile=std::vector<Config::FlagSource>{
        {(files.root/"server.json").string(),"--single-unit --threads 1 --top top"}};
    config.frozenSources=Config::FrozenSourcesConfig{
        .packages=std::vector<std::string>{"stable_types"},
        .modules=std::vector<std::string>{"parent"}};
    Indexer indexer;
    ClientHarness client;
    auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                        files.root.string(),nullptr,true);
    REQUIRE(driver);
    auto setting=driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    auto library=setting->library;
    REQUIRE(std::ranges::find(library->definitions,"parent")!=library->definitions.end());
    auto cache=std::make_shared<server::ScopeBodyCache>(library,std::numeric_limits<size_t>::max(),
        std::vector<std::string>{},std::vector<std::string>{"top.u"});
    auto make=[&](bool active,bool native) {
        auto options=driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto compilation=std::make_shared<ast::Compilation>(options);
        if (native) {
            for (auto name:{"types.sv","fixed.sv"}) {
                auto tree=syntax::SyntaxTree::fromFile((files.root/name).string(),driver->sm,options);
                REQUIRE(tree);
                compilation->addSyntaxTree(*tree);
            }
        }
        else REQUIRE(server::importTrustedUvm(*compilation,driver->sm,options));
        auto error=syntax::SyntaxTree::fromFile((files.root/"native.sv").string(),driver->sm,options);
        REQUIRE(error);
        compilation->addSyntaxTree(*error);
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(source(active),driver->sm,
            "frame.sv","",options));
        return compilation;
    };
    int step=0;
    for (bool active:{false,false,true,true,false}) {
        CAPTURE(step,active);
        auto current=make(active,false);
        auto native=make(active,true);
        const auto expected=DiagnosticEngine::reportAll(driver->sm,native->getSemanticDiagnostics());
        CHECK(expected.find("too many arguments")!=std::string::npos);
        CHECK((expected.find("missing_vendor")!=std::string::npos)==active);
        CHECK(DiagnosticEngine::reportAll(driver->sm,current->getSemanticDiagnostics())==expected);
        const auto& body=current->getRoot().topInstances.front()->body.find("u")
            ->as<ast::InstanceSymbol>().body;
        CHECK(current->isImportedInstanceBody(body)==(!active && step>0));
        CHECK(body.find("y")->as<ast::ValueSymbol>().getType().getBitWidth()==4);
        current->offerInstanceBodies(current);
        ++step;
    }
    CHECK(cache->status().budgetUnlimited);
    CHECK(cache->status().capacitySkips==0);
}

TEST_CASE("Declaration and formal labels do not freeze unrelated global definitions",
          "[scope-semantic][scope-namespace-name-roles]") {
    LibraryWorkspace files;
    files.write(files.root / "unrelated.sv", "module unrelated; endmodule\n");
    files.write(files.root / "fixed.sv", R"(
module leaf #(parameter int unrelated=1)(input logic data, output wire y);
    assign y = data;
endmodule
module stable(input logic data, output wire y);
    leaf #(.unrelated(2)) unrelated(.data(data), .y(y));
endmodule
)");
    files.write(files.root / "consumer.sv", "module top; wire y; stable u(1'b0,y); endmodule\n");
    files.write(files.root / "design.f", "unrelated.sv\nfixed.sv\nconsumer.sv\n");
    Config config;
    config.build = "design.f";
    config.flags = "--single-unit --threads 1 --top top";
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"stable"}};
    files.write(files.root / ".slang/server.json", rfl::json::write(config));
    struct Harness : ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    Harness server(lsp::InitializeParams{
        .capabilities = {},
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(files.root),
                                                   .name = "namespace-name-roles"}}}});
    auto setting = server.m_driver->options.get<server::TrustedUvmImport>();
    INFO(rfl::json::write(server.m_driver->scopeLibraryStatus()));
    REQUIRE(setting);
    CHECK(setting->library->projectedDefinitions);
    CHECK_FALSE(setting->library->files.contains((files.root / "unrelated.sv").generic_string()));
    CHECK(std::ranges::find(setting->library->definitions, "unrelated") ==
          setting->library->definitions.end());

    auto doc = server.openFile("consumer.sv");
    server.m_driver->runPendingDiagnostics();
    doc.replaceAll("module top; wire y; stable u(1'b1,y); endmodule\n");
    doc.publishChanges();
    const auto& instances = server.m_driver->comp->getInstancesOfModule("stable");
    REQUIRE(instances.size() == 1);
    const auto& body = instances.front()->body;
    CHECK(body.getCompilation().isImportedInstanceBody(body));
}

TEST_CASE("Bound package locals can coexist with a native design unit of the same name",
          "[scope-semantic][scope-namespace-local-binding]") {
    const bool deferredInstance = GENERATE(false, true);
    CAPTURE(deferredInstance);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", std::string(R"(
package stable_pkg;
    class Word;
        extern function bit low(input logic [7:0] data);
    endclass
    function bit Word::low(input logic [7:0] data);
        logic [7:0] shadow;
        shadow = data;
        return shadow[0];
    endfunction
endpackage
module stable(input logic data, output wire y);
    assign y = data;
)") + (deferredInstance ? "if (1'b0) shadow skipped();\n" : "") + "endmodule\n");
    files.write(files.root / "native.sv", deferredInstance
        ? "interface channel; endinterface\nmodule shadow(channel port); endmodule\n"
        : "module shadow; endmodule\n");
    const std::string original = "module top; wire y; stable u(1'b0,y); endmodule\n";
    files.write(files.root / "consumer.sv", original);
    files.write(files.root / "fixed.f", "fixed.sv\n");
    files.write(files.root / "design.f", "-C fixed.f\nnative.sv\nconsumer.sv\n");
    Config config;
    config.build = "design.f";
    config.flags = "--threads 1 --top top";
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable_pkg"},
        .modules = std::vector<std::string>{"stable"}};
    files.write(files.root / ".slang/server.json", rfl::json::write(config));
    struct Harness : ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    Harness server(lsp::InitializeParams{
        .capabilities = {},
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(files.root),
                                                   .name = "namespace-local-binding"}}}});
    auto doc = server.openFile("consumer.sv");
    INFO(rfl::json::write(server.m_driver->scopeLibraryStatus()));
    auto setting = server.m_driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    REQUIRE(setting->library->projectedDefinitions);
    CHECK(server.m_driver->hasCompatibleTrustedNamespace());
    server.m_driver->runPendingDiagnostics();

    doc.replaceAll(original + "package shadow; endpackage\n");
    doc.publishChanges();
    CHECK_FALSE(server.m_driver->hasCompatibleTrustedNamespace());
    doc.replaceAll(original);
    doc.publishChanges();
    CHECK(server.m_driver->hasCompatibleTrustedNamespace());
    const auto& instances = server.m_driver->comp->getInstancesOfModule("stable");
    REQUIRE(instances.size() == 1);
    const auto& body = instances.front()->body;
    CHECK(body.getCompilation().isImportedInstanceBody(body));
}

TEST_CASE("Deferred instance names cannot hide other lookups from repeated macro arguments",
          "[scope-semantic][scope-deferred-instance-namespace]") {
    const bool eagerUse=GENERATE(false,true);
    LibraryWorkspace files;
    files.write(files.root/"native.sv","task bad_helper(); endtask\n"
                "task bad_caller(); bad_helper(1); endtask\n");
    files.write(files.root/"types.sv","package stable_types; endpackage\n");
    files.write(files.root/"fixed.sv",std::string(
        "`define BOTH(N) if(USE) begin: vendor_branch N child(); end ") +
        (eagerUse ? "class Deferred #(type T); static function int value(); return N.VALUE; endfunction endclass" : "") +
        "\nmodule parent #(parameter bit USE=0); `BOTH(missing_vendor) endmodule\n");
    files.write(files.root/"consumer.sv","module top; parent u(); endmodule\n");
    files.write(files.root/"design.f","native.sv\ntypes.sv\nfixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache=true;
    config.semanticCacheUnlimited=true;
    config.flagsByFile=std::vector<Config::FlagSource>{
        {(files.root/"server.json").string(),"--single-unit --threads 1 --top top"}};
    config.frozenSources=Config::FrozenSourcesConfig{
        .packages=std::vector<std::string>{"stable_types"},
        .modules=std::vector<std::string>{"parent"}};
    Indexer indexer;
    ClientHarness client;
    auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                        files.root.string(),nullptr,true);
    REQUIRE(driver);
    auto setting=driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library=setting->library;
    CHECK(std::ranges::binary_search(library->deferredDefinitionNames,"missing_vendor")==!eagerUse);
    const auto tree=syntax::SyntaxTree::fromText(
        "module missing_vendor; localparam int VALUE=7; endmodule\n",driver->sm);
    const std::shared_ptr<syntax::SyntaxTree> current[]={tree};
    std::string_view refusal;
    CHECK(server::trustedLibraryNamespaceMatches(*library,driver->sm,current,&refusal)==!eagerUse);
    if (eagerUse) CHECK(refusal=="unclosed-global-name");
}

TEST_CASE("An unproven definition lookup leaves an independent RTL child reusable",
          "[scope-semantic][scope-selective-namespace]") {
    const bool eagerUse = GENERATE(false, true);
    CAPTURE(eagerUse);
    LibraryWorkspace files;
    files.write(files.root / "native.sv", R"(
localparam int outside=7;
module vendor; localparam int VALUE=$unit::outside; endmodule
task bad_helper(); endtask
task bad_caller(); bad_helper(1); endtask
)");
    files.write(files.root / "types.sv",
                "package stable_types; function int vendor(); return 7; endfunction endpackage\n");
    files.write(files.root / "leaf.sv", R"(
module stable_leaf(input logic data, output wire y);
    assign y = data;
endmodule
)");
    files.write(files.root / "parent.sv", std::string(R"(
module parent(input logic data, output wire y);
    stable_leaf leaf(data, y);
    if (1'b0) vendor skipped();
)") + (eagerUse ? R"(
    class Deferred #(type T);
        static function int value(); return vendor.VALUE; endfunction
    endclass
)" : "") + "endmodule\n");
    const std::string edited = "module top; wire y; parent u(1'b1,y); endmodule\n";
    files.write(files.root / "consumer.sv",
                "module top; wire y; parent u(1'b0,y); endmodule\n");
    files.write(files.root / "design.f", "native.sv\ntypes.sv\nleaf.sv\nparent.sv\nconsumer.sv\n");
    Config config;
    config.build = "design.f";
    config.flags = "--single-unit --threads 1 --top top";
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .packages = std::vector<std::string>{"stable_types"},
        .modules = std::vector<std::string>{"parent"}};
    files.write(files.root / ".slang/server.json", rfl::json::write(config));
    struct Harness : ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    Harness server(lsp::InitializeParams{
        .capabilities = {},
        .workspaceFolders = {{lsp::WorkspaceFolder{.uri = URI::fromFile(files.root),
                                                   .name = "selective-namespace"}}}});
    auto doc = server.openFile("consumer.sv");
    INFO(rfl::json::write(server.m_driver->scopeLibraryStatus()));
    auto setting = server.m_driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    const auto expectedDefinitions = eagerUse ? std::vector<std::string>{"stable_leaf"}
        : std::vector<std::string>{"stable_leaf", "parent"};
    CHECK(setting->library->definitions == expectedDefinitions);
    CHECK(server.m_driver->hasCompatibleTrustedNamespace());
    server.m_driver->runPendingDiagnostics();
    doc.replaceAll(edited);
    doc.publishChanges();
    auto parent = server.m_driver->comp->getInstancesOfModule("parent");
    auto leaf = server.m_driver->comp->getInstancesOfModule("stable_leaf");
    REQUIRE(parent.size() == 1);
    REQUIRE(leaf.size() == 1);
    CHECK(parent.front()->body.getCompilation().isImportedInstanceBody(parent.front()->body) ==
          !eagerUse);
    // Import views belong to the current compilation. A child retained under
    // an imported parent still reports its original semantic owner.
    CHECK(parent.front()->body.getCompilation().isImportedInstanceBody(leaf.front()->body));
    CHECK(&parent.front()->body.find("leaf")->as<ast::InstanceSymbol>().body == &leaf.front()->body);

    files.write(files.root / "consumer.sv", edited);
    config.experimentalScopeSemanticCache = false;
    Indexer indexer;
    ClientHarness client;
    auto native = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(native);
    const auto nativeParents = native->comp->getInstancesOfModule("parent");
    REQUIRE(nativeParents.size() == 1);
    const auto expected = DiagnosticEngine::reportAll(
        native->sm, nativeParents.front()->body.getCompilation().getSemanticDiagnostics());
    CHECK(expected.find("too many arguments") != std::string::npos);
    CHECK(DiagnosticEngine::reportAll(
        server.m_driver->sm, parent.front()->body.getCompilation().getSemanticDiagnostics()) == expected);
}

TEST_CASE("Fixed RTL closes included compilation-unit class and enum type providers",
          "[scope-semantic][scope-unit-type-providers]") {
    LibraryWorkspace files;
    files.write(files.root/"native.sv","task bad_helper(); endtask\n"
                "task bad_caller(); bad_helper(1); endtask\n");
    files.write(files.root/"types.sv","package stable_types; endpackage\n");
    files.write(files.root/"types.svh",R"(
function automatic logic[63:0] keep(input logic[63:0] value); return value; endfunction
typedef enum logic[1:0] {Idle,Busy} state_t;
class Trace #(type T=logic);
  T data;
  function new(T x); data=x; endfunction
  function T get(); return T'(keep(data)); endfunction
endclass
)");
    files.write(files.root/"fixed.sv",R"(
`include "types.svh"
module parent #(parameter int W=4)(input logic[W-1:0] x,output logic[W-1:0] y);
  Trace#(logic[W-1:0]) handle;
  state_t state=Idle;
  initial begin handle=new(x); y=handle.get(); end
endmodule
)");
    auto source=[](int width) {
        return fmt::format("module top; logic[{}:0] x,y; parent #(.W({})) u(.*); endmodule\n",
                           width-1,width);
    };
    files.write(files.root/"consumer.sv",source(4));
    files.write(files.root/"design.f","native.sv\ntypes.sv\nfixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache=true;
    config.semanticCacheUnlimited=true;
    config.flagsByFile=std::vector<Config::FlagSource>{
        {(files.root/"server.json").string(),"--single-unit --threads 1 --top top"}};
    config.frozenSources=Config::FrozenSourcesConfig{
        .packages=std::vector<std::string>{"stable_types"},
        .modules=std::vector<std::string>{"parent"}};
    Indexer indexer;
    ClientHarness client;
    auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                        files.root.string(),nullptr,true);
    REQUIRE(driver);
    auto setting=driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    INFO(rfl::json::write(driver->scopeLibraryStatus()));
    auto library=setting->library;
    REQUIRE(std::ranges::find(library->definitions,"parent")!=library->definitions.end());
    REQUIRE(library->hasUnitDeclarations);
    CHECK_FALSE(library->files.contains((files.root/"native.sv").generic_string()));
    auto cache=std::make_shared<server::ScopeBodyCache>(library,std::numeric_limits<size_t>::max(),
        std::vector<std::string>{},std::vector<std::string>{"top.u"});
    auto make=[&](int width,bool native) {
        auto options=driver->options;
        options.set(server::ScopeBodyImport{cache});
        auto result=std::make_shared<ast::Compilation>(options);
        if (native) {
            for (auto name:{"types.sv","fixed.sv"}) {
                auto tree=syntax::SyntaxTree::fromFile((files.root/name).string(),driver->sm,options);
                REQUIRE(tree);
                result->addSyntaxTree(*tree);
            }
        }
        else REQUIRE(server::importTrustedUvm(*result,driver->sm,options));
        result->addSyntaxTree(syntax::SyntaxTree::fromText(source(width),driver->sm,"frame.sv","",options));
        return result;
    };
    int step=0;
    for (int width:{4,4,8,8,4}) {
        CAPTURE(width,step);
        auto current=make(width,false),native=make(width,true);
        CHECK(DiagnosticEngine::reportAll(driver->sm,current->getSemanticDiagnostics())==
              DiagnosticEngine::reportAll(driver->sm,native->getSemanticDiagnostics()));
        analysis::AnalysisOptions analysisOptions{.flags=analysis::AnalysisFlags::CheckUnused |
                                                       analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actualFlow(analysisOptions),expectedFlow(analysisOptions);
        current->freeze(); actualFlow.analyze(*current); current->unfreeze();
        native->freeze(); expectedFlow.analyze(*native); native->unfreeze();
        CHECK(DiagnosticEngine::reportAll(driver->sm,actualFlow.getDiagnostics())==
              DiagnosticEngine::reportAll(driver->sm,expectedFlow.getDiagnostics()));
        const auto& body=current->getRoot().topInstances.front()->body.find("u")
            ->as<ast::InstanceSymbol>().body;
        CHECK(current->isImportedInstanceBody(body)==(step==1 || step==3 || step==4));
        const auto& type=body.find("handle")->as<ast::ValueSymbol>().getType().getCanonicalType();
        CHECK(type.as<ast::ClassType>().find("data")->as<ast::ValueSymbol>().getType().getBitWidth()==unsigned(width));
        current->offerInstanceBodies(current);
        ++step;
    }
}

TEST_CASE("Fixed CU providers preserve before-use diagnostics and compilation-unit isolation",
          "[scope-semantic][scope-unit-provider-order]") {
    const bool separateUnits=GENERATE(false,true);
    const bool before=GENERATE(false,true);
    CAPTURE(separateUnits,before);
    LibraryWorkspace files;
    files.write(files.root/"native.sv","task bad_helper(); endtask\n"
                "task bad_caller(); bad_helper(1); endtask\n");
    files.write(files.root/"types.sv","package stable_types; endpackage\n");
    files.write(files.root/"fixed.sv","typedef enum logic[1:0] {Idle,Busy} state_t;\n"
                "class Trace; int value; endclass\nmodule parent; endmodule\n");
    files.write(files.root/"consumer.sv","Trace handle; state_t state=Idle;\n"
                "module top; parent u(); endmodule\n");
    const std::vector<std::string> order=before
        ? std::vector<std::string>{"native.sv","types.sv","consumer.sv","fixed.sv"}
        : std::vector<std::string>{"native.sv","types.sv","fixed.sv","consumer.sv"};
    std::string list;
    for (const auto& name:order) list+=name+"\n";
    files.write(files.root/"design.f",list);
    Config config;
    config.experimentalScopeSemanticCache=true;
    config.semanticCacheUnlimited=true;
    config.flagsByFile=std::vector<Config::FlagSource>{{(files.root/"server.json").string(),
        separateUnits ? "--threads 1 --top top" : "--single-unit --threads 1 --top top"}};
    config.frozenSources=Config::FrozenSourcesConfig{
        .packages=std::vector<std::string>{"stable_types"},
        .modules=std::vector<std::string>{"parent"}};
    Indexer indexer;
    ClientHarness client;
    auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                        files.root.string(),nullptr,true);
    REQUIRE(driver);
    auto setting=driver->options.get<server::TrustedUvmImport>();
    REQUIRE(setting);
    auto library=setting->library;
    CHECK(library->hasUnitDeclarations==!separateUnits);
    const auto actual=DiagnosticEngine::reportAll(driver->sm,
        driver->comp->getInstancesOfModule("top").front()->body.getCompilation().getSemanticDiagnostics());
    auto nativeConfig=config;
    nativeConfig.experimentalScopeSemanticCache=false;
    Indexer nativeIndexer;
    ClientHarness nativeClient;
    auto native=server::ServerDriver::createFromFileLists(nativeIndexer,nativeClient,nativeConfig,
        {"design.f"},files.root.string(),nullptr,true);
    REQUIRE(native);
    const auto expected=DiagnosticEngine::reportAll(native->sm,
        native->comp->getInstancesOfModule("top").front()->body.getCompilation().getSemanticDiagnostics());
    INFO(expected);
    CHECK(actual==expected);
    CHECK((expected.find("Trace")!=std::string::npos)==(before || separateUnits));
    if (!separateUnits) {
        // Exercise the native importer's positional path directly; server
        // namespace rejection alone must not conceal a broken SDK import.
        std::vector<SourceBuffer> buffers;
        for (const auto& name:order) {
            auto loaded=driver->sm.readSource(files.root/name);
            REQUIRE(loaded);
            buffers.push_back(*loaded);
        }
        auto tree=syntax::SyntaxTree::fromBuffers(buffers,driver->sm,driver->options);
        auto current=std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*current,driver->sm,driver->options));
        current->addSyntaxTree(tree,true);
        CHECK(DiagnosticEngine::reportAll(driver->sm,current->getSemanticDiagnostics())==expected);
    }
}

TEST_CASE("Selective CU providers keep forward pairs extern methods and outside helpers native",
          "[scope-semantic][scope-unit-provider-boundaries]") {
    const std::string mode=GENERATE("closed","forward","extern","outside-helper");
    CAPTURE(mode);
    LibraryWorkspace files;
    files.write(files.root/"native.sv","task bad_helper(); endtask\n"
                "task bad_caller(); bad_helper(1); endtask\n");
    files.write(files.root/"types.sv","package stable_types; endpackage\n");
    files.write(files.root/"helper.sv",mode=="outside-helper"
        ? "function int helper(); return 3; endfunction\n" : "\n");
    std::string fixed=mode=="forward" ? "typedef class Trace;\n" : "";
    if (mode=="closed") fixed+="function int helper(); return 3; endfunction\n";
    fixed+="class Trace; ";
    if (mode=="extern") fixed+="extern function int get(); endclass\nfunction int Trace::get(); return 3; endfunction\n";
    else fixed+="function int get(); return "+std::string(mode=="forward" ? "3" : "helper()")+"; endfunction endclass\n";
    fixed+="module leaf; endmodule\nmodule parent; Trace handle; leaf child(); endmodule\n";
    files.write(files.root/"fixed.sv",fixed);
    files.write(files.root/"consumer.sv","module top; parent u(); endmodule\n");
    files.write(files.root/"design.f","native.sv\ntypes.sv\nhelper.sv\nfixed.sv\nconsumer.sv\n");
    std::string expected;
    for (bool enabled:{false,true}) {
        Config config;
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.flagsByFile=std::vector<Config::FlagSource>{
            {(files.root/"server.json").string(),"--single-unit --threads 1 --top top"}};
        config.frozenSources=Config::FrozenSourcesConfig{
            .packages=std::vector<std::string>{"stable_types"},
            .modules=std::vector<std::string>{"parent"}};
        Indexer indexer;
        ClientHarness client;
        auto driver=server::ServerDriver::createFromFileLists(indexer,client,config,{"design.f"},
                                                            files.root.string(),nullptr,true);
        REQUIRE(driver);
        if (enabled) {
            const auto setting=driver->options.get<server::TrustedUvmImport>();
            REQUIRE(setting);
            const auto library=setting->library;
            INFO(rfl::json::write(driver->scopeLibraryStatus()));
            CHECK((std::ranges::find(library->definitions,"parent")!=library->definitions.end())==(mode=="closed"));
            CHECK(std::ranges::find(library->definitions,"leaf")!=library->definitions.end());
            CHECK_FALSE(library->files.contains((files.root/"helper.sv").generic_string()));
            if (mode!="closed") {
                const auto category=mode=="forward" ? "forward-unit-type-context" :
                    mode=="extern" ? "external-unit-method-context" : "unit-provider-root-context";
                CHECK(std::ranges::any_of(library->preparationReport->refusals,[&](const auto& row) {
                    return row.category==category;
                }));
            }
        }
        const auto& body=driver->comp->getInstancesOfModule("top").front()->body;
        const auto diagnostics=DiagnosticEngine::reportAll(driver->sm,body.getCompilation().getSemanticDiagnostics());
        if (enabled) CHECK(diagnostics==expected);
        else expected=diagnostics;
    }
}


TEST_CASE("Fixed declaration witnesses tolerate relocated external parser-state directives",
          "[scope-semantic][scope-relocated-directive]") {
    const std::string directive = GENERATE(std::string("`resetall\n"),
        std::string("`default_nettype wire\n"), std::string("`timescale 1ns/1ps\n"),
        std::string("`unconnected_drive pull0\n"), std::string("`nounconnected_drive\n"),
        std::string("`celldefine\n"), std::string("`endcelldefine\n"),
        std::string("`define UNUSED 1\n"), std::string("`line 100 \"logical.sv\" 0\n"));
    CAPTURE(directive);
    const bool allowRelocation = !directive.starts_with("`define") &&
                                 !directive.starts_with("`line");
    LibraryWorkspace files;
    const std::string original = "module editable; function automatic int f(input int x); "
        "return x+1; endfunction endmodule\n" + directive;
    files.write(files.root/"editable.sv",original);
    files.write(files.root/"fixed.sv",
        "module stable(output wire y); assign y=1'b1; endmodule\n");
    files.write(files.root/"consumer.sv","module top; wire y; stable dut(.*); endmodule\n");
    files.write(files.root/"design.f","editable.sv\nfixed.sv\nconsumer.sv\n");
    struct Harness:ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::string> expected;
    for (bool enabled:{false,true}) {
        Config config;
        config.build="design.f";
        config.flags="--single-unit --threads 1 --top top";
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{.modules=std::vector<std::string>{"stable"}};
        files.write(files.root/".slang/server.json",rfl::json::write(config));
        Harness server(lsp::InitializeParams{.capabilities={},.workspaceFolders={{lsp::WorkspaceFolder{
            .uri=URI::fromFile(files.root),.name="external-directive-relocation"}}}});
        auto doc=server.openFile("editable.sv");
        for (int edit=0;edit<5;++edit) {
            auto text=original;
            if (edit) text.insert(text.find("return"),edit,'\n');
            if (edit==2)
                text.insert(text.rfind(directive),"\n");
            if (edit==3) {
                // Changed external directive text still rejects the old witness.
                auto at=text.rfind(directive);
                text.replace(at,directive.size(),directive=="`resetall\n"
                    ? "`default_nettype none\n" : "`resetall\n");
            }
            if (edit==4)
                text.insert(text.rfind(directive),"// changed leading comment\n");
            doc.replaceAll(text);doc.publishChanges();
            const auto& instances=server.m_driver->comp->getInstancesOfModule("stable");
            REQUIRE(instances.size()==1);
            auto& compilation=instances.front()->body.getCompilation();
            const bool expectImport=enabled && (edit==0 || (edit<3 && allowRelocation));
            CHECK(compilation.isImportedInstanceBody(instances.front()->body)==expectImport);
            auto diagnostics=DiagnosticEngine::reportAll(server.m_driver->sm,
                compilation.getSemanticDiagnostics());
            analysis::AnalysisOptions flowOptions{.flags=analysis::AnalysisFlags::CheckUnused};
            analysis::AnalysisManager manager(flowOptions);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            diagnostics+=DiagnosticEngine::reportAll(server.m_driver->sm,manager.getDiagnostics());
            if (enabled) CHECK(diagnostics==expected.at(edit));
            else expected.push_back(diagnostics);
        }
    }
}



TEST_CASE("Stable included providers do not freeze separate editable include siblings",
          "[scope-semantic][scope-include-file-footprint]") {
    const std::string mode=GENERATE(std::string("plain"),std::string("macro"),
                                    std::string("type"),std::string("wrapper-macro"),std::string("mixed-file"));
    const bool selectInstance=GENERATE(false,true);
    CAPTURE(mode,selectInstance);
    LibraryWorkspace files;
    const bool wrapperMacro=mode=="wrapper-macro";
    const bool macro=mode=="macro" || wrapperMacro,typed=mode=="type",mixed=mode=="mixed-file";
    const std::string editable="class editable; function int f(input int x); "
        "return x+1; endfunction endclass\n";
    const std::string fixed="module stable(output "+std::string(typed ? "stable_types::bit_t" : "wire")+
        " y); assign y="+(macro ? "`FIXED_VALUE" : "1'b1")+"; endmodule\n";
    const std::string original=mixed ? fixed+"package env_pkg; "+editable+"endpackage\n" : editable;
    const auto target=mixed ? "fixed.sv" : "editable.svh";
    files.write(files.root/"fixed.sv",mixed ? original : fixed);
    if (!mixed) files.write(files.root/target,original);
    files.write(files.root/"controls.svh","`define FIXED_VALUE 1'b1\n");
    files.write(files.root/"types.svh","package stable_types; typedef logic bit_t; endpackage\n");
    const std::string rootText=std::string(wrapperMacro ? "`define FIXED_VALUE 1'b1\n" :
        macro ? "`include \"controls.svh\"\n" : "")+
        (typed ? "`include \"types.svh\"\n" : "")+"`include \"fixed.sv\"\n"+
        (mixed ? "" : "package env_pkg;\n`include \"editable.svh\"\nendpackage\n")+
        "module top; wire y; stable dut(.*); endmodule\n";
    files.write(files.root/"root.sv",rootText);
    files.write(files.root/"design.f","root.sv\n");
    struct Harness:ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::string> expected;
    for (bool enabled:{false,true}) {
        Config config;
        config.build="design.f";
        config.flags="--single-unit --threads 1 --top top";
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=selectInstance
            ? Config::FrozenSourcesConfig{.instances=std::vector<std::string>{"top.dut"}}
            : Config::FrozenSourcesConfig{.modules=std::vector<std::string>{"stable"}};
        files.write(files.root/".slang/server.json",rfl::json::write(config));
        Harness server(lsp::InitializeParams{.capabilities={},.workspaceFolders={{lsp::WorkspaceFolder{
            .uri=URI::fromFile(files.root),.name="include-file-footprint"}}}});
        auto doc=server.openFile(target);
        if (enabled) {
            auto setting=server.m_driver->options.get<server::TrustedUvmImport>();
            REQUIRE(setting);
            auto library=setting->library;
            CHECK(library->files.contains((files.root/"fixed.sv").generic_string()));
            CHECK(library->files.contains((files.root/target).generic_string())==mixed);
            if (macro) CHECK(library->files.contains((files.root/
                (wrapperMacro ? "root.sv" : "controls.svh")).generic_string()));
            if (typed) CHECK(library->files.contains((files.root/"types.svh").generic_string()));
        }
        const ast::Compilation* fixedModel = nullptr;
        if (enabled && mixed) {
            const auto& instances = server.m_driver->comp->getInstancesOfModule("stable");
            REQUIRE(instances.size() == 1);
            fixedModel = &instances.front()->body.getCompilation();
        }
        for (int edit=1;edit<=2;++edit) {
            auto text=original;
            text.replace(text.find("x+1"),3,edit==1 ? "x+2" : "x+missing_user");
            doc.replaceAll(text);
            doc.publishChanges();
            const auto& instances=server.m_driver->comp->getInstancesOfModule("stable");
            REQUIRE(instances.size()==1);
            auto& compilation=instances.front()->body.getCompilation();
            if (fixedModel) {
                CHECK(&compilation == fixedModel);
                CHECK(server.m_driver->editorText(doc.m_uri).starts_with(text));
                CHECK_THROWS_AS(server.m_driver->requireFixedScopeQueryCoordinates(doc.m_uri),
                                lsp::RequestFailed);
                continue;
            }
            CHECK(compilation.isImportedInstanceBody(instances.front()->body)==enabled);
            auto diagnostics=DiagnosticEngine::reportAll(server.m_driver->sm,
                compilation.getSemanticDiagnostics());
            CHECK((diagnostics.find("missing_user")!=std::string::npos)==(edit==2));
            analysis::AnalysisOptions flowOptions{.flags=analysis::AnalysisFlags::CheckUnused};
            analysis::AnalysisManager manager(flowOptions);
            compilation.freeze();manager.analyze(compilation);compilation.unfreeze();
            diagnostics+=DiagnosticEngine::reportAll(server.m_driver->sm,manager.getDiagnostics());
            if (enabled) CHECK(diagnostics==expected.at(edit-1));
            else expected.push_back(diagnostics);
        }
        if (enabled && !mixed && (macro || typed)) {
            auto dependency=server.openFile(wrapperMacro ? "root.sv" : macro ? "controls.svh" : "types.svh");
            auto changedDependency=wrapperMacro ? rootText : macro ? "`define FIXED_VALUE 1'b0\n" :
                "package stable_types; typedef logic [1:0] bit_t; endpackage\n";
            if (wrapperMacro) changedDependency.replace(changedDependency.find("1'b1"),4,"1'b0");
            dependency.replaceAll(changedDependency);
            dependency.publishChanges();
            CHECK(server.m_driver->editorText(dependency.m_uri).starts_with(changedDependency));
            CHECK_THROWS_AS(server.m_driver->requireFixedScopeQueryCoordinates(dependency.m_uri),
                            lsp::RequestFailed);
        }
    }
}


TEST_CASE("Shared macro files preserve independent compilation-unit provider identities",
          "[scope-semantic][scope-shared-macro-units]") {
    const bool nominal=GENERATE(false,true);
    CAPTURE(nominal);
    LibraryWorkspace files;
    files.write(files.root/"shared.svh",std::string("`define VALUE 1'b1\n")+
        (nominal ? "typedef enum logic {OFF,ON} shared_t;\n" : ""));
    for (const auto& name:{"a","b"})
        files.write(files.root/(std::string(name)+".sv"),
            "`include \"shared.svh\"\nmodule stable_"+std::string(name)+"(output "+
            (nominal ? "shared_t" : "wire")+" y); assign y="+
            (nominal ? "shared_t'(`VALUE)" : "`VALUE")+"; endmodule\n");
    const std::string source="module top; wire a,b; stable_a u1(a); stable_b u2(b); "
        "function int f(input int x); return x+1; endfunction endmodule\n";
    files.write(files.root/"consumer.sv",source);
    files.write(files.root/"design.f","a.sv\nb.sv\nconsumer.sv\n");
    struct Harness:ServerHarness {
        using server::SlangServer::m_driver;
        using ServerHarness::ServerHarness;
    };
    std::vector<std::string> expected;
    for (bool enabled:{false,true}) {
        Config config;
        config.build="design.f";
        config.flags="--threads 1 --top top";
        config.experimentalScopeSemanticCache=enabled;
        config.semanticCacheUnlimited=true;
        config.frozenSources=Config::FrozenSourcesConfig{
            .modules=std::vector<std::string>{"stable_a","stable_b"}};
        files.write(files.root/".slang/server.json",rfl::json::write(config));
        Harness server(lsp::InitializeParams{.capabilities={},.workspaceFolders={{lsp::WorkspaceFolder{
            .uri=URI::fromFile(files.root),.name="shared-macro-units"}}}});
        auto doc=server.openFile("consumer.sv");
        for (int edit=1;edit<=2;++edit) {
            auto text=source;text.replace(text.find("x+1"),3,edit==1 ? "x+2" : "x+missing_user");
            doc.replaceAll(text);doc.publishChanges();
            std::string diagnostics;
            for (const auto& name:{"stable_a","stable_b"}) {
                const auto& instances=server.m_driver->comp->getInstancesOfModule(name);
                REQUIRE(instances.size()==1);
                auto& compilation=instances.front()->body.getCompilation();
                CHECK(compilation.isImportedInstanceBody(instances.front()->body)==(enabled && !nominal));
                diagnostics=DiagnosticEngine::reportAll(server.m_driver->sm,
                    compilation.getSemanticDiagnostics());
            }
            CHECK((diagnostics.find("missing_user")!=std::string::npos)==(edit==2));
            if (enabled) CHECK(diagnostics==expected.at(edit-1));
            else expected.push_back(diagnostics);
        }
        if (enabled && !nominal) {
            auto setting=server.m_driver->options.get<server::TrustedUvmImport>();
            REQUIRE(setting);
            CHECK(setting->library->files.contains((files.root/"shared.svh").generic_string()));
            auto macro=server.openFile("shared.svh");
            macro.replaceAll("`define VALUE 1'b0\n");
            macro.publishChanges();
            CHECK(server.m_driver->editorText(macro.m_uri).starts_with("`define VALUE 1'b0\n"));
            CHECK_THROWS_AS(server.m_driver->requireFixedScopeQueryCoordinates(macro.m_uri),
                            lsp::RequestFailed);
        }
    }
}

TEST_CASE("Fixed unit declarations at the same path and offset preserve provider order",
          "[scope-semantic][scope-unit-type-closure]") {
    const auto path = (fs::temp_directory_path() / "namespace-shared-header.svh").string();
    constexpr std::string_view first = "typedef int FirstType;\n";
    constexpr std::string_view second = "typedef int OtherType;\n";
    SourceManager providerSources;
    server::TrustedUvmLibrary library;
    library.packages.clear();
    library.projectedDefinitions = true;
    library.hasUnitDeclarations = true;
    library.compilation = std::make_shared<ast::Compilation>();
    for (auto text : {first, second}) {
        auto buffer = providerSources.assignQueryText(path, text);
        library.compilation->addSyntaxTree(syntax::SyntaxTree::fromBuffer(buffer, providerSources));
    }

    SourceManager sources;
    const std::pair<std::string_view, std::string_view> cases[] = {
        {second, "unit-type-syntax"},
        {first, "missing-current-unit-type"},
    };
    for (const auto& [text, reason] : cases) {
        auto buffer = sources.assignQueryText(path, text);
        const auto tree = syntax::SyntaxTree::fromBuffer(buffer, sources);
        std::string_view refusal;
        CHECK_FALSE(server::trustedLibraryNamespaceMatches(
            library, sources, std::span{&tree, 1}, &refusal));
        CHECK(refusal == reason);
    }
}

TEST_CASE("Missing fixed unit declarations use the outermost include entry",
          "[scope-semantic][scope-unit-type-closure]") {
    LibraryWorkspace files;
    const auto root = files.root / "fixed-root.sv";
    const auto header = files.root / "fixed-inner.svh";
    files.write(root, "`include \"fixed-outer.svh\"\n");
    files.write(files.root / "fixed-outer.svh", "`include \"fixed-inner.svh\"\n");
    files.write(header, "typedef int fixed_word;\ntypedef int other_word;\n");
    SourceManager providerSources;
    auto providerTree = syntax::SyntaxTree::fromFile(root.string(), providerSources);
    REQUIRE(providerTree);
    server::TrustedUvmLibrary library;
    library.packages.clear();
    library.projectedDefinitions = true;
    library.hasUnitDeclarations = true;
    library.compilation = std::make_shared<ast::Compilation>();
    library.compilation->addSyntaxTree(*providerTree);

    for (const auto& path : {root, header, files.root / "unrelated.sv"}) {
        CAPTURE(path.string());
        SourceManager sources;
        const auto text = sources.assignQueryText(path.string(), "// declarations removed\n");
        const auto tree = syntax::SyntaxTree::fromBuffer(text, sources);
        std::string_view refusal;
        const bool expected = path != root && path != header;
        CHECK(server::trustedLibraryNamespaceMatches(
            library, sources, std::span{&tree, 1}, &refusal) == expected);
        CHECK(refusal == (expected ? "" : "missing-current-unit-type"));
    }
}

TEST_CASE("Fixed RTL macro locations check invocation and origin across multiple tokens",
          "[scope-semantic][scope-namespace-witness-macros]") {
    const auto root = fs::temp_directory_path();
    const std::string macros =
        "`define TERMS 2 + 3 + 4\n`define VALUES(t) (`TERMS + t)\n"
        "`define JOIN(a,b) a``b\n"
        "module macro_prefix; endmodule\n";
    const std::string leaf = "module leaf; localparam int P = `VALUES(6) + `JOIN(1,7); endmodule\n";
    auto parse = [&](SourceManager& sources, std::string_view definitions, std::string_view body) {
        const SourceBuffer buffers[] = {
            sources.assignText((root / "namespace-macro-prefix.svh").string(), definitions),
            sources.assignText((root / "namespace-macro-leaf.sv").string(), body),
        };
        return syntax::SyntaxTree::fromBuffers(buffers, sources);
    };
    SourceManager providerSources;
    server::TrustedUvmLibrary library;
    library.packages.clear();
    library.definitions = {"leaf"};
    library.projectedDefinitions = true;
    library.compilation = std::make_shared<ast::Compilation>();
    const auto providerTree = parse(providerSources, macros, leaf);
    library.compilation->addSyntaxTree(providerTree);
    bool hasArgument = false;
    bool hasNonzeroOffset = false;
    auto checkProjection = [&](auto&& self, const syntax::SyntaxNode& node) -> void {
        for (size_t i = 0; i < node.getChildCount(); ++i) {
            if (const auto* child = node.childNode(i)) {
                self(self, *child);
            }
            else if (auto token = node.childToken(i); token &&
                     providerSources.isMacroLoc(token.location())) {
                const auto location = token.location();
                const SourceLocation base(location.buffer(), 0);
                hasArgument |= providerSources.isMacroArgLoc(location);
                hasNonzeroOffset |= location.offset() != 0;
                CHECK(providerSources.getFullyOriginalLoc(base) + location.offset() ==
                      providerSources.getFullyOriginalLoc(location));
            }
        }
    };
    checkProjection(checkProjection, providerTree->root());
    CHECK(hasArgument);
    CHECK(hasNonzeroOffset);

    for (const auto mode : {"unchanged"sv, "invocation"sv, "origin"sv}) {
        CAPTURE(mode);
        auto definitions = macros;
        auto body = leaf;
        if (mode == "invocation")
            body.insert(body.find("`VALUES"), 1, ' ');
        else if (mode == "origin")
            definitions.insert(0, 1, '\n');
        SourceManager sources;
        const auto tree = parse(sources, definitions, body);
        std::string_view refusal;
        CHECK(server::trustedLibraryNamespaceMatches(
            library, sources, std::span{&tree, 1}, &refusal) == (mode == "unchanged"));
        CHECK(refusal == (mode == "unchanged" ? "" : "projected-syntax"));
    }
}

TEST_CASE("Unchanged RTL units reuse syntax comparisons across refused namespace proofs",
          "[scope-semantic][scope-namespace-witness-partial]") {
    const auto root = fs::temp_directory_path();
    auto parse = [&](SourceManager& sources, std::string_view name, std::string_view text) {
        auto buffer = sources.assignQueryText((root / name).string(), text);
        return syntax::SyntaxTree::fromBuffer(buffer, sources);
    };
    constexpr std::string_view first =
        "typedef int fixed_word;\nmodule first; localparam fixed_word P=1; endmodule\n";
    constexpr std::string_view second = "module second; localparam int P=2; endmodule\n";
    constexpr std::string_view changed = "module second; localparam int P=3; endmodule\n";
    SourceManager providerSources;
    auto library = std::make_shared<server::TrustedUvmLibrary>();
    library->packages.clear();
    library->definitions = {"first", "second"};
    library->projectedDefinitions = true;
    library->hasUnitDeclarations = true;
    library->compilation = std::make_shared<ast::Compilation>();
    library->compilation->addSyntaxTree(parse(providerSources, "first.sv", first));
    library->compilation->addSyntaxTree(parse(providerSources, "second.sv", second));

    auto sources = std::make_shared<SourceManager>();
    const server::TrustedUvmImport setting{library, sources};
    std::vector trees{parse(*sources, "first.sv", first), parse(*sources, "second.sv", changed)};
    std::string_view refusal;
    CHECK_FALSE(server::cachedTrustedLibraryNamespaceMatches(setting, *sources, trees, &refusal));
    CHECK(refusal == "projected-syntax");
    CHECK(library->projectedSyntaxReuseCount.load() == 0);
    {
        auto cache = std::make_shared<server::ScopeBodyCache>(
            library, std::numeric_limits<size_t>::max(), std::vector<std::string>{},
            std::vector<std::string>{"first"});
        REQUIRE(cache->wantsInitialModel());
        Bag options;
        options.set(setting);
        options.set(server::ScopeBodyImport{cache, sources});
        // The refusal bypasses isolated setup even when the cache still wants
        // its initial owner and this source manager has no immutable prefix.
        server::ServerCompilationAnalysis fallback(options, trees, *sources, {}, false, sources);
        CHECK(fallback.libraryImportStatus().witnessFailure == "projected-syntax");
        CHECK(fallback.compilation.getSourceManager() == sources.get());
        CHECK(std::ranges::equal(fallback.compilation.getSyntaxTrees(), trees));
        CHECK(cache->status().publications == 0);
    }
    std::weak_ptr<syntax::SyntaxTree> retired = trees.back();
    trees.back() = parse(*sources, "second.sv", second);
    REQUIRE(retired.expired());
    CHECK(server::cachedTrustedLibraryNamespaceMatches(setting, *sources, trees, &refusal));
    CHECK(refusal.empty());
    CHECK(library->projectedSyntaxReuseCount.load() == 2);

    trees.push_back(trees.front());
    CHECK_FALSE(server::cachedTrustedLibraryNamespaceMatches(setting, *sources, trees, &refusal));
    CHECK(refusal == "duplicate-projected-definition");
    CHECK(library->projectedSyntaxReuseCount.load() == 6);
}

TEST_CASE("Namespace witnesses reuse exact live inputs and release retired source owners",
          "[scope-semantic][scope-namespace-witness-lifetime]") {
    const std::string body = "module leaf; localparam int P=4; endmodule\n";
    const std::string fixed = "`default_nettype wire\n" + body;
    const auto path = (fs::temp_directory_path()/"namespace-witness-leaf.sv").string();
    auto provider = std::make_shared<SourceManager>();
    auto providerTree = syntax::SyntaxTree::fromBuffer(provider->assignText(path, fixed), *provider);
    auto library = std::make_shared<server::TrustedUvmLibrary>();
    library->packages.clear();
    library->definitions = {"leaf"};
    library->projectedDefinitions = true;
    library->compilation = std::make_shared<ast::Compilation>();
    library->compilation->retainSourceOwner(provider);
    library->compilation->addSyntaxTree(providerTree);
    REQUIRE(library->compilation->tryGetDefinition("leaf", library->compilation->getRoot()).definition);

    auto sources = std::make_shared<SourceManager>();
    auto tree = syntax::SyntaxTree::fromBuffer(sources->assignText(path, fixed), *sources);
    server::TrustedUvmImport setting{library, sources};
    auto check = [&](const std::shared_ptr<syntax::SyntaxTree>& input, bool expected,
                     std::string_view reason = {}) {
        const std::shared_ptr<syntax::SyntaxTree> trees[] = {input};
        std::string_view refusal;
        CHECK(server::cachedTrustedLibraryNamespaceMatches(setting, *sources, trees, &refusal) ==
              expected);
        CHECK(refusal == reason);
    };
    check(tree, true);
    const auto builds = library->namespaceWitnessBuilds.load();
    const auto hits = library->namespaceWitnessHits.load();
    check(tree, true);
    CHECK(library->namespaceWitnessBuilds.load() == builds);
    CHECK(library->namespaceWitnessHits.load() == hits + 1);
    // Reusing the same pathname and source owner does not authenticate new
    // syntax, shifted locations, parser settings, or an absent declaration.
    const std::pair<std::string, std::string_view> changes[] = {
        {"`default_nettype wire\nmodule leaf; localparam int P=8; endmodule\n", "projected-syntax"},
        {" " + fixed, "projected-syntax"},
        {"`default_nettype none\n" + body, "parser-context"},
        {"// no definition\n", "missing-current-definition"},
    };
    for (const auto& [text, reason] : changes) {
        auto changed = syntax::SyntaxTree::fromBuffer(sources->assignQueryText(path, text), *sources);
        check(changed, false, reason);
        const auto count = library->namespaceWitnessBuilds.load();
        check(changed, false, reason);
        CHECK(library->namespaceWitnessBuilds.load() == count);
    }
    // No owning source lease means no reusable proof, even with the same tree.
    setting.sourceOwner.reset();
    const auto cachedHits = library->namespaceWitnessHits.load();
    check(tree, true);
    CHECK(library->namespaceWitnessHits.load() == cachedHits);
    setting.sourceOwner = sources;
    std::weak_ptr<SourceManager> weakSources = sources;
    std::weak_ptr<syntax::SyntaxTree> weakTree = tree;
    tree.reset();
    sources.reset();
    CHECK(weakSources.expired());
    CHECK(weakTree.expired());

    // Several simultaneously live views cannot make bookkeeping grow without
    // bound. These are weak proof records, independent of semantic retention.
    std::vector<std::shared_ptr<SourceManager>> owners;
    std::vector<std::shared_ptr<syntax::SyntaxTree>> views;
    for (int i = 0; i < 12; ++i) {
        sources = std::make_shared<SourceManager>();
        tree = syntax::SyntaxTree::fromBuffer(sources->assignText(path, fixed), *sources);
        setting.sourceOwner = sources;
        check(tree, true);
        owners.push_back(sources);
        views.push_back(tree);
        CHECK(library->namespaceWitnesses.size() <= 8);
    }
}


TEST_CASE("Fragmented frozen hierarchies plan one forest and preserve exact refusal contexts",
          "[scope-semantic][scope-forest-startup]") {
    const int leafCount = GENERATE(8, 32, 128);
    CAPTURE(leafCount);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", fmt::format(R"(
module leaf #(parameter int N=0)(input int a, output int y);
  int unused_value;
  wire [31:0] internal_value;
  if (N % 2) begin:g
    int value;
    assign value=a+N;
    assign internal_value=value;
  end else begin:g
    int value;
    assign value=a-N;
    assign internal_value=value;
  end
  assign y=internal_value;
endmodule
module stable #(parameter bit ASSERT_FORMALS=1)(input logic clk, input int a,
                                                output wire [31:0] y[{}]);
  if (ASSERT_FORMALS) begin:unsupported
    sequence s(bit b); b; endsequence
    assert property(@(posedge clk) s(a[0]));
  end
  for (genvar i=0;i<{};i++) begin:children
    leaf #(.N(i)) u(.a(a),.y(y[i]));
  end
endmodule
)", leafCount, leafCount));
    auto source = [leafCount](bool formals, int edit) {
        return fmt::format("module top; logic clk; int a; wire [31:0] y[{}]; "
                           "stable #(.ASSERT_FORMALS({})) dut(.*); localparam int EDIT={}; "
                           "endmodule\n", leafCount, formals ? 1 : 0, edit);
    };
    files.write(files.root / "consumer.sv", source(true, 0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.dut"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    CHECK(cache->status().ownerBuilds == 0);
    CHECK(cache->status().compactPublications == 0);
    CHECK(cache->status().retainedRoots.size() == size_t(leafCount));
    REQUIRE(cache->status().admissionRecords > 0);
    CHECK(cache->status().directRefusalProofsReused > 0);
    auto make = [&](bool formals, int edit, bool native) {
        auto result = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*result, driver->sm, driver->options));
        if (native)
            result->setInstanceBodyReuseHooks({}, {});
        result->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(formals, edit), driver->sm, "forest-consumer.sv", "", driver->options));
        (void)result->getSemanticDiagnostics();
        return result;
    };
    for (int edit=0;edit<4;++edit) {
        auto current=make(true,edit,false), native=make(true,edit,true);
        CHECK(current->getImportedInstanceBodyPaths().size() == size_t(leafCount));
        CHECK(diagnosticMessages(driver->sm,current->getSemanticDiagnostics()) ==
              diagnosticMessages(driver->sm,native->getSemanticDiagnostics()));
        analysis::AnalysisOptions opts{.flags=analysis::AnalysisFlags::CheckUnused |
                                              analysis::AnalysisFlags::CheckShadow};
        analysis::AnalysisManager actual(opts), expected(opts);
        current->freeze(); actual.analyze(*current); current->unfreeze();
        native->freeze(); expected.analyze(*native); native->unfreeze();
        CHECK(diagnosticMessages(driver->sm,actual.getDiagnostics()) ==
              diagnosticMessages(driver->sm,expected.getDiagnostics()));
        std::weak_ptr<ast::Compilation> old=current;
        current->offerInstanceBodies(current);
        CHECK(cache->status().ownerBuilds == 0);
        current.reset();
        CHECK(old.expired());
    }
    // A different parameter context can close the parent and must still promote.
    auto changed=make(false,4,false);
    changed->offerInstanceBodies(changed);
    CHECK(cache->status().ownerBuilds > 0);
    changed.reset();
    auto reused=make(false,5,false), native=make(false,5,true);
    CHECK(reused->getImportedInstanceBodyPaths() == std::vector<std::string>{"top.dut"});
    CHECK(diagnosticMessages(driver->sm,reused->getSemanticDiagnostics()) ==
          diagnosticMessages(driver->sm,native->getSemanticDiagnostics()));

    // With no initial owner, the full publication compares every independently
    // closed root against a different native forest. Unrelated instances must
    // add one path construction each, rather than another scan per root.
    auto indexedCache = std::make_shared<server::ScopeBodyCache>(
        driver->options.get<server::TrustedUvmImport>()->library,
        std::numeric_limits<size_t>::max(), std::vector<std::string>{},
        std::vector<std::string>{"top.dut"});
    auto indexedOptions = driver->options;
    indexedOptions.set(server::ScopeBodyImport{indexedCache});
    auto indexed = std::make_shared<ast::Compilation>(indexedOptions);
    REQUIRE(server::importTrustedUvm(*indexed, driver->sm, indexedOptions));
    indexed->addSyntaxTree(syntax::SyntaxTree::fromText(
        source(true, 6), driver->sm, "forest-consumer.sv", "", indexedOptions));
    auto expected = make(true, 6, true);
    CHECK(diagnosticMessages(driver->sm, indexed->getSemanticDiagnostics()) ==
          diagnosticMessages(driver->sm, expected->getSemanticDiagnostics()));
    indexed->offerInstanceBodies(indexed);
    const auto work = indexedCache->status();
    CHECK(work.ownerBuilds == 1);
    CHECK(work.retainedRoots.size() == size_t(leafCount));
    CHECK(work.publicationPathsIndexed == size_t(leafCount + 2));
    CHECK(work.publicationPathLookups == size_t(leafCount));
    CHECK(work.admissionRecords > 0);
    CHECK(work.directRefusalProofsReused == 0);
    fmt::print("SCOPE_PUBLICATION_INDEX roots={} pathsIndexed={} pathLookups={} owners={}\n",
               leafCount, work.publicationPathsIndexed, work.publicationPathLookups, work.owners);
}

TEST_CASE("Initial publication retains children that match the current bind context",
          "[scope-semantic][scope-publication-bind-frontier]") {
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", R"(
module leaf(input int a, output int y); assign y=a+1; endmodule
module call_wrapper(input int a, output int y);
  int middle;
  leaf inner(a,middle);
  function automatic int add_one(input int value);
    return value+1;
  endfunction
  assign y=add_one(middle);
endmodule
module affected; endmodule
module stable(input int a, output int y);
  call_wrapper wrapped(a,y);
  affected changed();
endmodule
)");
    auto source = [](bool withBind, int edit) {
        return fmt::format("module observer; endmodule\n"
                           "module top; int a,y; stable dut(a,y); "
                           "localparam int EDIT={}; endmodule\n{}",
                           edit, withBind ? "bind top.dut.changed observer bound_observer();\n" : "");
    };
    files.write(files.root / "consumer.sv", source(true, 0));
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.dut"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    const auto initial = cache->status();
    const std::vector<std::string> closedChild{"top.dut.wrapped.inner"};
    CHECK(initial.retainedRoots == closedChild);
    CHECK(initial.owners == 1);
    CHECK(initial.ownerBuilds == 0);
    auto make = [&](bool withBind, int edit, bool native) {
        auto compilation = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*compilation, driver->sm, driver->options));
        if (native)
            compilation->setInstanceBodyReuseHooks({}, {});
        compilation->addSyntaxTree(syntax::SyntaxTree::fromText(
            source(withBind, edit), driver->sm, "frontier-consumer.sv", "", driver->options));
        (void)compilation->getSemanticDiagnostics();
        return compilation;
    };
    for (int edit : {1, 2}) {
        CAPTURE(edit);
        auto current = make(true, edit, false), native = make(true, edit, true);
        CHECK(current->getImportedInstanceBodyPaths() == closedChild);
        const auto& dut = current->getRoot().topInstances.front()->body.find("dut")
                              ->as<ast::InstanceSymbol>().body;
        CHECK(dut.find("changed")->as<ast::InstanceSymbol>().body.find("bound_observer"));
        CHECK(diagnosticMessages(driver->sm, current->getSemanticDiagnostics()) ==
              diagnosticMessages(driver->sm, native->getSemanticDiagnostics()));
        current->offerInstanceBodies(current);
        CHECK(cache->status().ownerBuilds == initial.ownerBuilds);
        CHECK(cache->status().ownerBytes == initial.ownerBytes);
    }
    // A genuine change to the bind context still allows promotion of a new
    // valid parent. The old refusal is not remembered across this change.
    auto changed = make(false, 3, false);
    changed->offerInstanceBodies(changed);
    auto reused = make(false, 4, false), native = make(false, 4, true);
    CHECK(reused->getImportedInstanceBodyPaths() == std::vector<std::string>{"top.dut"});
    CHECK(diagnosticMessages(driver->sm, reused->getSemanticDiagnostics()) ==
          diagnosticMessages(driver->sm, native->getSemanticDiagnostics()));
}

TEST_CASE("An assertion with formal ports only blocks its actual active ancestors",
          "[scope-semantic][scope-assertion-port-refusal]") {
    SourceManager sources;
    auto fixed = std::make_shared<ast::Compilation>();
    fixed->addSyntaxTree(syntax::SyntaxTree::fromText(R"(
module blocked;
    logic clk;
    if (1) begin : active_assertions
        property p(logic ready); @(posedge clk) ready; endproperty
    end
endmodule
module closed;
    if (0) begin : inactive_assertions
        logic clk;
        property p(logic ready); @(posedge clk) ready; endproperty
    end
endmodule
module wrapper;
    blocked bad_branch();
    closed good_branch();
    for (genvar i = 0; i < 1; i++) begin : generated
        blocked branches[1:0]();
    end
endmodule
module top;
    wrapper dut();
endmodule
)", sources));
    REQUIRE(fixed->getSemanticDiagnostics().empty());
    ast::CompilationOptions options;
    options.topModules.emplace("top");
    auto compilation = std::make_shared<ast::Compilation>(Bag{options});
    for (auto definition : {"blocked", "closed", "wrapper", "top"})
        compilation->importDefinition(fixed, definition, sources);
    compilation->enableScopedInstanceBodyReferenceTracking({"top"});
    const auto& root = compilation->getRoot();
    REQUIRE(root.topInstances.size() == 1);
    const auto& top = root.topInstances.front()->body;
    const auto& wrapper = top.find<ast::InstanceSymbol>("dut").body;
    const auto& blocked = wrapper.find<ast::InstanceSymbol>("bad_branch").body;
    const auto& closed = wrapper.find<ast::InstanceSymbol>("good_branch").body;
    CHECK_FALSE(compilation->hasFatalErrors());
    CHECK_FALSE(compilation->hasBoundAssertionPortRefusal(top));
    (void)compilation->getSemanticDiagnostics();
    CHECK(compilation->hasBoundAssertionPortRefusal(top));
    CHECK(compilation->hasBoundAssertionPortRefusal(wrapper));
    CHECK(compilation->hasBoundAssertionPortRefusal(blocked));
    CHECK_FALSE(compilation->hasBoundAssertionPortRefusal(closed));
    const auto& generated = wrapper.find<ast::GenerateBlockArraySymbol>("generated");
    REQUIRE(generated.entries.size() == 1);
    const auto& branches = generated.entries.front()->find<ast::InstanceArraySymbol>("branches");
    REQUIRE(branches.elements.size() == 2);
    for (const auto* entry : branches.elements)
        CHECK(compilation->hasBoundAssertionPortRefusal(entry->as<ast::InstanceSymbol>().body));

    std::string_view reason;
    CHECK_FALSE(compilation->prepareInstanceBodyReuse(top, &reason));
    CHECK(reason == "assertion-formal-ports");
    CHECK(compilation->getBodyReuseIndexStats().assertionPortRefusalHits == 0);
    CHECK_FALSE(compilation->prepareInstanceBodyReuse(wrapper, &reason));
    CHECK(reason == "assertion-formal-ports");
    CHECK_FALSE(compilation->prepareInstanceBodyReuse(blocked, &reason));
    CHECK(reason == "assertion-formal-ports");
    CHECK(compilation->getBodyReuseIndexStats().assertionPortRefusalHits == 2);
    CHECK(compilation->prepareInstanceBodyReuse(closed, &reason));
    CHECK(reason.empty());
    CHECK(compilation->getBodyReuseIndexStats().assertionPortRefusalHits == 2);
    compilation->releaseInstanceBodyAdmissionIndexes();
    CHECK_FALSE(compilation->hasBoundAssertionPortRefusal(top));
}

TEST_CASE("First definition bind reuses unchanged children of a retained instance",
          "[scope-semantic][scope-first-definition-bind]") {
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", R"(
module leaf(input int a, output int y); assign y=a+1; endmodule
module stable(input int a, output int y); leaf child(a,y); endmodule
)");
    const std::string initial = "module observer; endmodule\n"
                                "module top; int a,y; stable dut(a,y); endmodule\n";
    files.write(files.root / "consumer.sv", initial);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.dut"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto* setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    CHECK(cache->status().owners == 1);
    CHECK(cache->status().retainedRoots == std::vector<std::string>{"top.dut", "top.dut.child"});

    const auto make = [&](std::string_view childBind, bool native) {
        auto model = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*model, driver->sm, driver->options));
        if (native)
            model->setInstanceBodyReuseHooks({}, {});
        std::string text = initial + "bind stable observer parent_probe();\n";
        text += childBind;
        model->addSyntaxTree(syntax::SyntaxTree::fromText(
            text, driver->sm, "first-bind.sv", "", driver->options));
        (void)model->getSemanticDiagnostics();
        return model;
    };
    for (std::string_view childBind : {"", "bind leaf observer child_probe();\n",
                                      "bind top.dut.child observer child_probe();\n"}) {
        CAPTURE(childBind);
        const auto current = make(childBind, false);
        const auto native = make(childBind, true);
        const auto& dut = current->getRoot().topInstances.front()->body
                              .find<ast::InstanceSymbol>("dut").body;
        CHECK(dut.find("parent_probe"));
        const auto& child = dut.find<ast::InstanceSymbol>("child").body;
        CHECK((child.find("child_probe") == nullptr) == childBind.empty());
        if (childBind.empty()) {
            CHECK(current->getImportedInstanceBodyPaths() ==
                  std::vector<std::string>{"top.dut.child"});
        }
        else {
            CHECK(current->getImportedInstanceBodyPaths().empty());
        }
        CHECK(diagnosticMessages(driver->sm, current->getSemanticDiagnostics()) ==
              diagnosticMessages(driver->sm, native->getSemanticDiagnostics()));
    }
    CHECK(cache->status().owners == 1);
}

TEST_CASE("Frozen bind fallback reuses routing for the exact original syntax",
          "[scope-semantic][background][diagnostics]") {
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", R"(
module leaf(input int a, output int y); assign y=a+1; endmodule
module stable(input int a, output int y); leaf child(a,y); endmodule
)");
    const std::string top = "module top; int a,y; stable dut(a,y); endmodule\n";
    const std::string sibling = "module observer; endmodule\n";
    files.write(files.root / "consumer.sv", top);
    files.write(files.root / "observer.sv", sibling);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\nobserver.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.experimentalCooperativeAnalysis = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.dut"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    REQUIRE(driver->comp);
    const auto consumer = URI::fromFile(files.root / "consumer.sv");
    const auto other = URI::fromFile(files.root / "observer.sv");
    driver->openDocument(consumer, top, 1, true);
    driver->openDocument(other, sibling, 1, true);
    driver->runPendingDiagnostics();
    const auto* scopeImport = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(scopeImport);
    const auto scopeCache = scopeImport->cache.lock();
    REQUIRE(scopeCache);
    REQUIRE(scopeCache->status().owners > 0);
    size_t coverageScans = 0, publicationScans = 0, rootBuilds = 0;
    auto edit = [&](const URI& uri, const std::string& text) {
        driver->onDocDidChange(
            {.textDocument = {.version = 2, .uri = uri},
             .contentChanges = {lsp::TextDocumentContentChangeWholeDocument{text}}});
    };
    edit(other, "module observer; missing_probe_type value; endmodule\n");
    edit(consumer, top + "bind stable observer probe();\n");
    lsp::RequestContext ctx("background/diagnostics", std::nullopt);
    ctx.setCheckpointObserverForTesting([&](std::string_view phase) {
        if (phase == "before full-design source coverage")
            ++coverageScans;
        else if (phase == "before scanning full-design diagnostic sources")
            ++publicationScans;
        else if (phase == "before full-model root binding")
            ++rootBuilds;
    });
    driver->runPendingDiagnostics(ctx);
    CHECK_FALSE(driver->hasPendingDiagnostics());
    CHECK(driver->docs.at(consumer)->textMatches(top + "bind stable observer probe();\n"));
    CHECK(client.diagnosticVersions.at(consumer) == 2);
    CHECK(client.diagnosticVersions.at(other) == 2);
    auto model = driver->comp->createActiveDesignContext({}).retainCompilation();
    CHECK(model->getSourceManager() != &driver->sm);
    CHECK(coverageScans == 0);
    CHECK(publicationScans == 0);
    CHECK(rootBuilds == 1);
    CHECK(std::ranges::any_of(client.getDiagnostics(other), [](const auto& diagnostic) {
        return diagnostic.message.find("missing_probe_type") != std::string::npos;
    }));
}

TEST_CASE("Frozen nominal port types retain their forest and diagnose changed callers",
          "[scope-semantic][scope-forest-type-closure]") {
    const bool namedSource = GENERATE(false, true);
    CAPTURE(namedSource);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", R"(
module leaf(input int a, output int y); assign y=a+1; endmodule
module stable #(parameter type T=logic)(input T a, output T y);
  for(genvar i=0;i<12;i++) begin:g
    wire [31:0] v;
    leaf u(.a(int'(a)),.y(v));
  end
  assign y=a;
endmodule
)");
    auto source=[](int width) {
        return fmt::format("module top; typedef struct packed {{logic [{}:0] value;}} word_t; "
                           "word_t a,y; stable #(.T(word_t)) dut(.*); endmodule\n",width-1);
    };
    files.write(files.root / "consumer.sv",source(8));
    files.write(files.root / "design.f","fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache=true;
    config.semanticCacheUnlimited=true;
    config.frozenSources=Config::FrozenSourcesConfig{
        .instances=std::vector<std::string>{"top.dut"}};
    config.flagsByFile=std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(),"--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver=server::ServerDriver::createFromFileLists(
        indexer,client,config,{"design.f"},files.root.string(),nullptr,true);
    REQUIRE(driver);
    auto cache=driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    auto expectedRoots = std::vector<std::string>{"top.dut"};
    for (int i = 0; i < 12; ++i)
        expectedRoots.push_back(fmt::format("top.dut.g[{}].u", i));
    std::ranges::sort(expectedRoots);
    CHECK(cache->status().retainedRoots == expectedRoots);
    CHECK(cache->status().compactPublications==0);
    CHECK(cache->status().ownerBuilds==0);
    auto make=[&](int width,bool native) {
        auto result=std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*result,driver->sm,driver->options));
        if(native) result->setInstanceBodyReuseHooks({},{});
        if (namedSource) {
            auto original = driver->sm.readSource(files.root / "consumer.sv");
            REQUIRE(original);
            SmallVector<char> bytes;
            for (auto character : source(width))
                bytes.push_back(character);
            bytes.push_back('\0');
            auto buffer = driver->sm.replaceBuffer(original->id, std::move(bytes));
            result->addSyntaxTree(syntax::SyntaxTree::fromBuffer(buffer, driver->sm, driver->options));
        }
        else
            result->addSyntaxTree(syntax::SyntaxTree::fromText(
                source(width),driver->sm,(files.root / "consumer.sv").string(),"",driver->options));
        (void)result->getSemanticDiagnostics();
        return result;
    };
    for(int width:{8,16,8}) {
        auto current=make(width,false),native=make(width,true);
        const auto expectedImport = std::vector<std::string>{"top.dut"};
        CHECK(current->getImportedInstanceBodyPaths() == expectedImport);
        current->offerInstanceBodies(current);
        auto reused=make(width,false);
        CHECK(reused->getImportedInstanceBodyPaths() == expectedImport);
        const auto& body =
            reused->getRoot().topInstances.front()->body.find("dut")->as<ast::InstanceSymbol>().body;
        CHECK(body.find("T")->as<ast::TypeParameterSymbol>().targetType.getType().getBitWidth() == 8);
        const auto diagnostics = diagnosticMessages(driver->sm, reused->getSemanticDiagnostics());
        if (width == 8) {
            CHECK(diagnostics == diagnosticMessages(driver->sm, native->getSemanticDiagnostics()));
        }
        else {
            CHECK(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
                return diagnostic.starts_with("consumer.sv:") &&
                       diagnostic.find("connects to value of inequivalent type") != std::string::npos;
            }));
        }
    }
}

TEST_CASE("A fallback forest preserves a later separately closed type context",
          "[scope-semantic][scope-fallback-forest]") {
    const bool direct = GENERATE(false, true);
    CAPTURE(direct);
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv", R"(
module leaf; int unused_value; endmodule
module stable;
  for (genvar i=0; i<12; i++) begin:g
    leaf u();
  end
endmodule
module typed #(parameter type T=logic)(input T a, output T y);
  assign y=a;
endmodule
)");
    // Change the selected type without changing the bytes that declare either
    // nominal type. A compact owner can project those declaration locations.
    const auto consumer = files.root / "consumer.sv";
    files.write(consumer, R"(
module top;
  stable dut();
  typedef enum bit {Off=0, On=1} first_t;
  typedef enum bit {LOW=1, HIGH=0} second_t;
  `SCOPE_WORD a,y;
  typed #(.T(`SCOPE_WORD)) late(.*);
endmodule
module observer; endmodule
)");
    const auto edits = files.root / "edits.sv";
    const std::string original = "`define SCOPE_WORD first_t\n";
    const std::string changed = "`define SCOPE_WORD second_t\nbind stable observer bound();\n";
    files.write(edits, original);
    files.write(files.root / "design.f", "fixed.sv\nedits.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .modules = std::vector<std::string>{"typed"},
        .instances = std::vector<std::string>{"top.dut"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    const auto setting = driver->options.get<server::ScopeBodyImport>();
    REQUIRE(setting);
    auto cache = setting->cache.lock();
    REQUIRE(cache);
    const auto initial = cache->status();
    REQUIRE(initial.retainedRoots == std::vector<std::string>{"top.dut", "top.late"});
    auto makeTree = [&](bool edited) {
        const auto& version = edited ? changed : original;
        const auto source = driver->sm.readSource(edits);
        REQUIRE(source);
        const auto target = driver->sm.readSource(consumer);
        REQUIRE(target);
        SmallVector<char> bytes(version.begin(), version.end());
        bytes.push_back('\0');
        auto buffer = driver->sm.replaceBuffer(source->id, std::move(bytes));
        return syntax::SyntaxTree::fromBuffers(
            std::array{buffer, *target}, driver->sm, driver->options);
    };
    auto make = [&](bool edited, bool native) {
        auto model = std::make_shared<ast::Compilation>(driver->options);
        REQUIRE(server::importTrustedUvm(*model, driver->sm, driver->options));
        if (native)
            model->setInstanceBodyReuseHooks({}, {});
        model->addSyntaxTree(makeTree(edited));
        (void)model->getSemanticDiagnostics();
        return model;
    };

    if (direct) {
        auto tree = makeTree(true);
        server::ServerCompilationAnalysis edited(driver->options, {tree}, driver->sm, {}, false,
                                                  driver->driver.getSourceOwner());
        auto diagnostics = edited.getAnalysisManager().getDiagnostics();
        REQUIRE(edited.compilation.getImportedInstanceBodyPaths().empty());
        const auto* sources = edited.compilation.getSourceManager();
        REQUIRE(sources);
        auto native = make(true, true);
        CHECK(diagnosticMessages(*sources, edited.compilation.getSemanticDiagnostics()) ==
              diagnosticMessages(driver->sm, native->getSemanticDiagnostics()));
        analysis::AnalysisManager reference(
            driver->options.getOrDefault<analysis::AnalysisOptions>());
        native->freeze();
        reference.analyze(*native);
        native->unfreeze();
        CHECK(diagnosticMessages(*sources, diagnostics) ==
              diagnosticMessages(driver->sm, reference.getDiagnostics()));
    }
    else {
        auto edited = make(true, false);
        REQUIRE(edited->getImportedInstanceBodyPaths().empty());
        edited->offerInstanceBodies(edited);
    }
    const auto published = cache->status();
    // The typed module still admits variants when the newly bound instance falls back.
    CHECK(published.owners == initial.owners + 2);
    CHECK(published.ownerBuilds == initial.ownerBuilds + 10);
    CHECK(published.compactPublications == initial.compactPublications + 1);

    auto resumed = make(true, false);
    auto native = make(true, true);
    const auto borrowed = resumed->getImportedInstanceBodyPaths();
    CHECK(borrowed.size() == 13);
    CHECK(std::ranges::find(borrowed, "top.late") != borrowed.end());
    CHECK(std::ranges::find(borrowed, "top.dut") == borrowed.end());
    CHECK(diagnosticMessages(driver->sm, resumed->getSemanticDiagnostics()) ==
          diagnosticMessages(driver->sm, native->getSemanticDiagnostics()));
    auto restored = make(false, false);
    CHECK(restored->getImportedInstanceBodyPaths() == initial.retainedRoots);
}

TEST_CASE("Initial top-level forests retain semantics without the editing wrapper",
          "[scope-semantic][scope-direct-initial-owner]") {
    const int leaves = GENERATE(1, 8);
    CAPTURE(leaves);
    LibraryWorkspace files;
    std::string fixed = R"(
module leaf #(parameter int N=1)(input logic [N-1:0] a, output logic [N-1:0] y);
 assign y=a+1;
endmodule
module top;
 logic clk;
 sequence s(bit b); b; endsequence
 assert property(@(posedge clk) s(clk));
 for(genvar i=1;i<=8;i++) begin:g
   logic [i-1:0] a,y;
   leaf #(.N(i)) u(.*);
 end
endmodule
)";
    fixed.replace(fixed.find("i<=8"), 4, fmt::format("i<={}", leaves));
    files.write(files.root / "fixed.sv", fixed);
    files.write(files.root / "consumer.sv",
                "module consumer; function int value(int x); return x+1; endfunction endmodule\n");
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache=true;
    config.semanticCacheUnlimited=true;
    config.frozenSources=Config::FrozenSourcesConfig{
        .instances=std::vector<std::string>{"top"}};
    config.flagsByFile=std::vector<Config::FlagSource>{
        {(files.root/"server.json").string(),"--single-unit --threads 1 --top top --top consumer"}};
    Indexer indexer;
    ClientHarness client;
    auto driver=server::ServerDriver::createFromFileLists(
        indexer,client,config,{"design.f"},files.root.string(),nullptr,true);
    REQUIRE(driver);
    driver->comp->prepareDiagnostics({});
    auto cache=driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    CHECK(cache->status().ownerBuilds==0);
    CHECK(cache->status().owners==1);
    CHECK(cache->status().retainedRoots.size()==size_t(leaves));
    std::weak_ptr<const void> editingSources=driver->driver.getSourceOwner();
    std::weak_ptr<const ast::Compilation> editingModel;
    {
        const std::vector<std::string_view> names{"top"};
        auto context=driver->comp->createActiveDesignContext(names);
        auto model=context.retainCompilation();
        CHECK(model->getSourceManager()!=&driver->sm);
        editingModel=model;
    }
    driver.reset();
    CHECK(editingModel.expired());
    CHECK(editingSources.expired());
    CHECK(cache->status().owners==1);
    CHECK(cache->status().retainedRoots.size()==size_t(leaves));
}

TEST_CASE("Scoped reference collection preserves unnamed generate certification",
          "[scope-semantic][scope-selected-reference-index]") {
    SourceManager sources;
    auto definitions = std::make_shared<ast::Compilation>();
    definitions->addSyntaxTree(syntax::SyntaxTree::fromText(R"(
module stable(input logic a, output logic y);
    logic internal_value;
    assign internal_value = a;
    assign y = internal_value;
endmodule
)", sources));
    REQUIRE(definitions->getSemanticDiagnostics().empty());

    ast::Compilation compilation;
    compilation.importDefinition(definitions, "stable", sources);
    compilation.enableScopedInstanceBodyReferenceTracking({"top.dut"}, true);
    compilation.addSyntaxTree(syntax::SyntaxTree::fromText(R"(
module top;
    logic a, first_result;
    stable dut(a, first_result);
    if (1) begin
        logic second_result;
        stable peer(a, second_result);
    end
endmodule
)", sources));
    const auto& diagnostics = compilation.getSemanticDiagnostics();
    INFO(DiagnosticEngine::reportAll(sources, diagnostics));
    REQUIRE_FALSE(std::ranges::any_of(diagnostics, [](const auto& diagnostic) {
        return diagnostic.isError();
    }));
    const auto& top = compilation.getRoot().topInstances.front()->body;
    auto dut = top.find("dut");
    REQUIRE(dut);
    REQUIRE(compilation.prepareInstanceBodyReuse(dut->as<ast::InstanceSymbol>().body));
    auto branches = top.membersOfType<ast::GenerateBlockSymbol>();
    REQUIRE(branches.begin() != branches.end());
    const auto& branch = *branches.begin();
    CHECK(branch.isUnnamed);
    auto peer = branch.find("peer");
    REQUIRE(peer);
    std::string_view refusal;
    const bool prepared = compilation.prepareInstanceBodyReuse(peer->as<ast::InstanceSymbol>().body,
                                                               &refusal);
    INFO(refusal);
    CHECK(prepared);
}

TEST_CASE("Diagnostic representatives agree with complete occurrence tracking",
          "[scope-semantic][scope-direct-diagnostic-representative]") {
    SourceManager sources;
    auto tree=syntax::SyntaxTree::fromText(R"(
module leaf #(parameter int N=1)(input logic [N-1:0] a, output logic [N-1:0] y);
 localparam int OFFSET=1;
 assign y=a+OFFSET;
endmodule
module top;
 leaf #(.N(8)) z(.a('0),.y());
 leaf #(.N(2)) a(.a('0),.y());
 leaf #(.N(4)) m(.a('0),.y());
 leaf #(.N(2)) repeated(.a('0),.y());
endmodule
)",sources);
    std::vector<std::string> expected;
    for(bool complete:{false,true}) {
        ast::Compilation compilation;
        if(complete) compilation.enableInstanceBodyReferenceTracking(true);
        compilation.addSyntaxTree(tree);
        DiagnosticEngine formatter(sources);
        std::vector<std::string> messages;
        for(const auto& diagnostic:compilation.getSemanticDiagnostics()) {
            auto message=formatter.formatMessage(diagnostic);
            if(message.find("arithmetic between operands")!=std::string::npos)
                messages.push_back(std::move(message));
        }
        REQUIRE_FALSE(messages.empty());
        if(complete) CHECK(messages==expected);
        else expected=std::move(messages);
    }
}

TEST_CASE("Compact fallback releases the isolated initial source identity lease",
          "[scope-semantic][scope-initial-compact-lifetime]") {
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv",
                "module stable #(parameter type T=logic)(input T a, output T y); "
                "assign y=a; endmodule\n");
    const std::string source = "module top; typedef struct packed {logic[3:0] value;} word_t; "
                               "word_t a,y; stable #(.T(word_t)) dut(.*); endmodule\n";
    files.write(files.root / "consumer.sv", source);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.dut"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto library = driver->options.get<server::TrustedUvmImport>()->library;
    auto* bindingSources = &driver->sm;
    auto sources = std::make_shared<SourceManager>();
    sources->inheritImmutablePrefix(library->sources);
    std::weak_ptr<SourceManager> retiredSources = sources;
    auto cache = std::make_shared<server::ScopeBodyCache>(
        library, std::numeric_limits<size_t>::max(), std::vector<std::string>{},
        std::vector<std::string>{"top.dut"});
    auto parseOptions = driver->options;
    auto options = parseOptions;
    auto compilationOptions = options.getOrDefault<ast::CompilationOptions>();
    compilationOptions.topModules.clear();
    compilationOptions.topModules.emplace("top");
    options.set(compilationOptions);
    parseOptions.set(compilationOptions);
    auto initialIdentities = std::make_shared<
        std::pair<std::shared_ptr<SourceManager>, std::shared_ptr<server::TrustedUvmLibrary>>>(
            sources, library);
    std::weak_ptr<const void> retired = initialIdentities;
    options.set(server::ScopeBodyImport{cache, initialIdentities, true});
    auto trusted = *options.get<server::TrustedUvmImport>();
    trusted.sourceOwner = initialIdentities;
    options.set(trusted);
    auto original = std::make_shared<ast::Compilation>(options);
    original->enableInstanceBodyReferenceTracking(true);
    REQUIRE(server::importTrustedUvm(*original, *bindingSources, options));
    auto buffer = bindingSources->readSource(files.root / "consumer.sv");
    REQUIRE(buffer);
    original->addSyntaxTree(syntax::SyntaxTree::fromBuffer(*buffer, *bindingSources, parseOptions));
    (void)original->getSemanticDiagnostics();
    options.set(server::ScopeBodyImport{cache});
    initialIdentities.reset();
    CHECK_FALSE(retired.expired());
    // A previously certified boundary cannot acquire new type provenance.
    // Exercise the compact lifetime path even when direct retention supports
    // this type on a freshly analyzed graph.
    const auto& originalTop = original->getRoot().topInstances.front()->body;
    REQUIRE_FALSE(original->prepareInstanceBodyReuse(
        originalTop.find("dut")->as<ast::InstanceSymbol>().body));
    original->offerInstanceBodies(original);
    REQUIRE(cache->status().compactPublications == 1);
    REQUIRE(cache->status().retainedRoots == std::vector<std::string>{"top.dut"});
    original.reset();
    sources.reset();
    CHECK(retired.expired());
    CHECK(retiredSources.expired());
    driver.reset();
    sources = std::make_shared<SourceManager>();
    sources->inheritImmutablePrefix(library->sources);
    auto nextIdentities = std::make_shared<
        std::pair<std::shared_ptr<SourceManager>, std::shared_ptr<server::TrustedUvmLibrary>>>(
            sources, library);
    trusted.sourceOwner = nextIdentities;
    options.set(trusted);
    auto reused = std::make_shared<ast::Compilation>(options);
    REQUIRE(server::importTrustedUvm(*reused, *sources, options));
    auto nextBuffer = sources->readSource(files.root / "consumer.sv");
    REQUIRE(nextBuffer);
    reused->addSyntaxTree(syntax::SyntaxTree::fromBuffer(*nextBuffer, *sources, parseOptions));
    const auto& diagnostics = reused->getSemanticDiagnostics();
    CHECK_FALSE(std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }));
    CHECK(reused->getImportedInstanceBodyPaths() == std::vector<std::string>{"top.dut"});
    const auto& body = reused->getRoot().topInstances.front()->body.find("dut")
                           ->as<ast::InstanceSymbol>().body;
    CHECK(body.find("a")->as<ast::ValueSymbol>().getType().getBitWidth() == 4);
}

TEST_CASE("Retained reference profiles include keys and usage added after the first proof",
          "[scope-semantic][scope-reference-index-growth]") {
    const bool releaseIndex = GENERATE(false, true);
    CAPTURE(releaseIndex);
    SourceManager sources;
    ast::CompilationOptions fixedOptions;
    fixedOptions.flags |= ast::CompilationFlags::PackageAnalysis;
    auto library = std::make_shared<ast::Compilation>(Bag(fixedOptions));
    library->addSyntaxTree(syntax::SyntaxTree::fromText(R"(
module child; int late, local_late; endmodule
module stable(input int a, output int y);
 int late, updated;
 child c();
 assign y=a+updated;
endmodule
)", sources));
    (void)library->getSemanticDiagnostics();
    auto original = std::make_shared<ast::Compilation>();
    original->enableInstanceBodyReferenceTracking(true);
    for (auto name : {"child", "stable"})
        original->importDefinition(library, name, sources);
    original->addSyntaxTree(syntax::SyntaxTree::fromText(
        "module owner_top; stable a(1,); stable b(2,); stable c(3,); endmodule", sources));
    (void)original->getSemanticDiagnostics();
    const auto& top = original->getRoot().topInstances.front()->body;
    const auto& first = top.find("a")->as<ast::InstanceSymbol>().body;
    const auto& second = top.find("b")->as<ast::InstanceSymbol>().body;
    const auto& unprepared = top.find("c")->as<ast::InstanceSymbol>().body;
    REQUIRE(original->prepareInstanceBodyReuse(first));
    if (releaseIndex) {
        const auto indexedBytes = original->getInstanceBodyReuseMemoryUsage();
        original->releaseInstanceBodyAdmissionIndexes();
        CHECK(original->getInstanceBodyReuseMemoryUsage() < indexedBytes);
        REQUIRE(original->prepareInstanceBodyReuse(first));
    }
    const auto* late = second.find("late");
    const auto* updated = second.find("updated");
    const auto& child = second.find("c")->as<ast::InstanceSymbol>().body;
    const auto* childLate = child.find("late");
    const auto* childLocal = child.find("local_late");
    REQUIRE(late);
    REQUIRE(updated);
    REQUIRE(childLate);
    REQUIRE(childLocal);
    original->noteReference(*late, false, &second);
    original->noteReference(*updated, true, &second);
    original->noteReference(*childLate, false, &second);
    original->noteReference(*childLocal, false, &child);
    REQUIRE(original->prepareInstanceBodyReuse(second));
    const auto admissionBytes = original->getInstanceBodyAdmissionWorkBytes();
    REQUIRE(admissionBytes > 0);
    const auto beforeFinish = original->getInstanceBodyReuseMemoryUsage();
    original->finishInstanceBodyAdmission();
    CHECK(original->getInstanceBodyAdmissionWorkBytes() == 0);
    CHECK(original->getInstanceBodyReuseMemoryUsage() <= beforeFinish - admissionBytes);
    std::string_view reason;
    CHECK_FALSE(original->prepareInstanceBodyReuse(unprepared, &reason));
    CHECK(reason == "body-admission-closed");
    CHECK(original->prepareInstanceBodyReuse(second));
    // Native usage still records additional facts. A published certificate
    // keeps its original subtree profile and no admission buffers regrow.
    original->noteReference(*late, true, &second);
    CHECK(original->isReferenced(*late->getSyntax()).second);
    CHECK(original->getInstanceBodyAdmissionWorkBytes() == 0);
    auto current = std::make_shared<ast::Compilation>();
    for (auto name : {"child", "stable"})
        current->importDefinition(library, name, sources);
    bool imported = false;
    current->setInstanceBodyReuseHooks([&](ast::Compilation& target,
                                          ast::InstanceBodySymbol& body) {
        if (body.getDefinition().name == "stable") {
            imported = target.tryImportInstanceBody(original, second, body);
            REQUIRE(imported);
        }
    }, {});
    current->addSyntaxTree(syntax::SyntaxTree::fromText(
        "module owner_top; stable b(1,); endmodule", sources));
    (void)current->getSemanticDiagnostics();
    REQUIRE(imported);
    const auto usage = current->getReferenceUsageExcludingBodies({});
    REQUIRE(usage);
    for (auto symbol : {late, updated, childLate, childLocal}) {
        REQUIRE(symbol->getSyntax());
        const auto found = usage->find(symbol->getSyntax());
        REQUIRE(found != usage->end());
        CHECK(found->second.first);
        if (symbol == updated)
            CHECK(found->second.second);
        if (symbol == late)
            CHECK_FALSE(found->second.second);
    }
    auto* unscoped = original->emplace<ast::HierarchicalReference>();
    unscoped->target = late;
    original->noteHierarchicalAssignment(*unscoped, nullptr);
    CHECK_FALSE(original->prepareInstanceBodyReuse(second, &reason));
    CHECK(reason == "unscoped-hierarchical-effect");
    CHECK(original->getInstanceBodyAdmissionWorkBytes() == 0);
}

TEST_CASE("Retained native location proofs survive append and pinned replacement only",
          "[scope-semantic][retained-source-context]") {
    SourceManager sources;
    sources.captureImmutablePrefix({});
    const std::string text = "module top; endmodule\n";
    const auto native = sources.assignText("native.sv", text);
    const std::vector ids{native.id};
    auto pins = sources.retainBuffers(ids);
    auto retained = sources.forkRetainedNamespace(ids);
    REQUIRE(sources.sharesRetainedSourcePrefix(*retained, ids));
    const auto query = sources.assignQueryText("query.sv", "private body");
    CHECK(sources.sharesRetainedSourcePrefix(*retained, ids));
    CHECK_FALSE(sources.sharesRetainedSourcePrefix(*retained, std::vector{query.id}));
    SmallVector<char> changed;
    for (auto c : std::string("module replacement; endmodule\n"))
        changed.push_back(c);
    sources.replaceBuffer(native.id, std::move(changed));
    CHECK(sources.sharesRetainedSourcePrefix(*retained, ids));
    CHECK(retained->getSourceText(native.id).substr(0, text.size()) == text);
    SourceManager unrelated;
    unrelated.captureImmutablePrefix({});
    unrelated.assignText("native.sv", text);
    CHECK_FALSE(unrelated.sharesRetainedSourcePrefix(*retained, ids));
    sources.addLineDirective(SourceLocation(native.id, 0), 77, "changed.sv", 0);
    CHECK_FALSE(sources.sharesRetainedSourcePrefix(*retained, ids));
}

TEST_CASE("Detached body diagnostics require an exact retained native source prefix",
          "[scope-semantic][retained-source-context]") {
    auto editingSources = std::make_shared<SourceManager>();
    auto& sources = *editingSources;
    sources.captureImmutablePrefix({});
    auto tree = syntax::SyntaxTree::fromText(
        "module top; function automatic int work(input int x); return x+1; "
        "endfunction endmodule", sources);
    auto retained = sources.forkRetainedNamespace(tree->getSourceBufferIds());
    auto owner = std::make_shared<ast::Compilation>();
    owner->retainSourceOwner(retained);
    owner->addSyntaxTree(syntax::SyntaxTree::sharedPrefixView(tree, *retained));
    (void)owner->getSemanticDiagnostics();
    auto mini = syntax::SyntaxTree::fromText(
        "function automatic int work(input int x); return x+2; endfunction", sources);
    ast::Compilation unleased;
    CHECK_THROWS_AS(unleased.setBodyQueryContext(owner, mini), std::invalid_argument);
    ast::Compilation detached;
    detached.retainSourceOwner(editingSources);
    REQUIRE_NOTHROW(detached.setBodyQueryContext(owner, mini));
    CHECK(&detached.getRoot() == &owner->getRoot());
    auto unrelated = std::make_shared<SourceManager>();
    auto unrelatedMini = syntax::SyntaxTree::fromText(
        "function automatic int work(input int x); return x+2; endfunction", *unrelated);
    ast::Compilation wrong;
    wrong.retainSourceOwner(unrelated);
    CHECK_THROWS_AS(wrong.setBodyQueryContext(owner, unrelatedMini), std::invalid_argument);
    sources.addLineDirective(SourceLocation(tree->getSourceBufferIds().front(), 0),
                             99, "changed.sv", 0);
    ast::Compilation changed;
    changed.retainSourceOwner(editingSources);
    CHECK_THROWS_AS(changed.setBodyQueryContext(owner, mini), std::invalid_argument);
}

TEST_CASE("Imported body procedure replay preserves fresh consumer driver checks",
          "[scope-semantic][imported-body-flow]") {
    const bool packageCall = GENERATE(false, true);
    const bool generateArray = GENERATE(false, true);
    const bool nested = GENERATE(false, true);
    CAPTURE(packageCall, generateArray, nested);
    const auto width = generateArray ? "[9:0]" : "";
    const auto output = generateArray ? "y[i]" : "y";
    SourceManager sources;
    ast::CompilationOptions libraryOptions;
    libraryOptions.flags |= ast::CompilationFlags::PackageAnalysis;
    auto library = std::make_shared<ast::Compilation>(libraryOptions);
    library->addSyntaxTree(syntax::SyntaxTree::fromText(
        fmt::format("package fixed; function automatic logic transform(input logic x); "
                    "return x; endfunction endpackage "
                    "module {}(input logic clk, input logic en, output logic {} y); "
                    "{} always_ff @(posedge clk) if(en) {} <= {}; {} endmodule {}",
                    nested ? "inner" : "stable", width,
                    generateArray ? "for (genvar i=0; i<10; i++) begin:g" : "",
                    output, packageCall ? "fixed::transform(en)" : "1'b1",
                    generateArray ? "end" : "",
                    nested ? fmt::format("module stable(input logic clk,en, output wire {} y); "
                                         "inner u_inner(.*); endmodule", width)
                           : std::string{}), sources));
    (void)library->getSemanticDiagnostics();
    auto source = [&](bool extra) {
        const auto conflict = generateArray ? "y[0]" : "y";
        return fmt::format("module top; logic clk,en; logic {} y; stable dut(.*); {} endmodule",
                           width, extra ? fmt::format("always_ff @(posedge clk) {} <= 1'b0;",
                                                      conflict)
                                        : std::string{});
    };
    auto importFixed = [&](ast::Compilation& compilation) {
        compilation.importPackage(library, "fixed", sources);
        compilation.importDefinition(library, "stable", sources);
        if (nested)
            compilation.importDefinition(library, "inner", sources);
    };
    auto original = std::make_shared<ast::Compilation>();
    original->enableInstanceBodyReferenceTracking(true);
    importFixed(*original);
    original->addSyntaxTree(syntax::SyntaxTree::fromText(source(false), sources));
    (void)original->getSemanticDiagnostics();
    const auto& retained = original->getRoot().topInstances.front()->body
                               .find("dut")->as<ast::InstanceSymbol>().body;
    REQUIRE(original->prepareInstanceBodyReuse(retained));
    analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::RetainProcedureSummaries};
    auto baseline = std::make_shared<analysis::AnalysisManager>(options);
    original->freeze(); baseline->analyze(*original); original->unfreeze();
    for (bool extra : {false, true}) {
        INFO(extra);
        auto current = std::make_shared<ast::Compilation>();
        importFixed(*current);
        bool imported = false;
        current->setInstanceBodyReuseHooks([&](ast::Compilation& target,
                                              ast::InstanceBodySymbol& body) {
            if (body.getDefinition().name == "stable")
                imported = target.tryImportInstanceBody(original, retained, body);
        }, {});
        current->addSyntaxTree(syntax::SyntaxTree::fromText(source(extra), sources));
        (void)current->getSemanticDiagnostics();
        REQUIRE(imported);
        analysis::AnalysisManager replay(options), ordinary(options);
        size_t setupCheckpoints = 0;
        replay.setCheckpoint([&] { ++setupCheckpoints; });
        replay.setImportedBodyProcedureReuse(baseline);
        CHECK(setupCheckpoints == 1);
        ordinary.setProcedureReuse(baseline);
        current->freeze();
        CHECK_THROWS_AS(ordinary.analyze(*current), std::invalid_argument);
        analysis::AnalysisManager overrides(options);
        overrides.setImportedBodyProcedureReuse(baseline);
        overrides.setReferenceUsageProvider([](const syntax::SyntaxNode&) {
            return std::optional<std::pair<bool, bool>>{};
        });
        CHECK_THROWS_AS(overrides.analyze(*current), std::invalid_argument);
        replay.analyze(*current);
        current->unfreeze();
        if (packageCall)
            CHECK(replay.getProcedureReuseCounts().first == 0);
        else
            CHECK(replay.getProcedureReuseCounts().first >= (generateArray ? 10u : 1u));
        if (nested) {
            const auto& scope = retained.find("u_inner")->as<ast::InstanceSymbol>().body;
            const auto* priorScope = baseline->getAnalyzedScope(scope);
            REQUIRE(priorScope);
            REQUIRE(replay.getAnalyzedScope(scope));
            CHECK((replay.getAnalyzedScope(scope) == priorScope) == !packageCall);
        }
        auto native = std::make_shared<ast::Compilation>();
        importFixed(*native);
        native->addSyntaxTree(syntax::SyntaxTree::fromText(source(extra), sources));
        (void)native->getSemanticDiagnostics();
        analysis::AnalysisManager expected(options);
        native->freeze(); expected.analyze(*native); native->unfreeze();
        CHECK(diagnosticMessages(sources, replay.getDiagnostics()) ==
              diagnosticMessages(sources, expected.getDiagnostics()));
        if (extra)
            CHECK_FALSE(expected.getDiagnostics().empty());
        analysis::AnalysisManager unproved(options);
        unproved.setImportedBodyProcedureReuse(baseline);
        native->freeze();
        CHECK_THROWS_AS(unproved.analyze(*native), std::invalid_argument);
        native->unfreeze();
    }
}

TEST_CASE("Scoped procedure snapshots outlive the original analysis manager",
          "[scope-semantic][scope-procedure-snapshot]") {
    SourceManager sources;
    ast::CompilationOptions libraryOptions;
    libraryOptions.flags |= ast::CompilationFlags::PackageAnalysis;
    auto library = std::make_shared<ast::Compilation>(libraryOptions);
    library->addSyntaxTree(syntax::SyntaxTree::fromText(R"(
module stable(input logic clk, en, output logic [3:0] y);
    always_ff @(posedge clk) if (en) y[1 +: 2] <= 2'b01;
endmodule
)", sources, "snapshot-provider.sv"));
    (void)library->getSemanticDiagnostics();
    const auto consumer = [](bool conflictingDriver) {
        auto text = std::string(R"(
module top;
    logic clk, en;
    logic [3:0] y;
    stable dut(.*);
    wire [255:0] unrelated;
    for (genvar i = 0; i < 256; i++) begin : g
        assign unrelated[i] = en;
    end
)");
        if (conflictingDriver)
            text += "    always_ff @(posedge clk) y[2] <= 1'b0;\n";
        return text + "endmodule\n";
    };
    auto owner = std::make_shared<ast::Compilation>();
    owner->enableScopedInstanceBodyReferenceTracking({"top.dut"});
    owner->importDefinition(library, "stable", sources);
    owner->addSyntaxTree(syntax::SyntaxTree::fromText(consumer(false), sources));
    (void)owner->getSemanticDiagnostics();
    const auto& ownerTop = owner->getRoot().topInstances.front()->body;
    const auto& retained = ownerTop.find<ast::InstanceSymbol>("dut").body;
    REQUIRE(owner->prepareInstanceBodyReuse(retained));

    analysis::AnalysisOptions options{.flags = analysis::AnalysisFlags::RetainProcedureSummaries};
    auto original = std::make_shared<analysis::AnalysisManager>(options);
    owner->freeze();
    original->analyze(*owner);
    owner->unfreeze();
    const auto fullBytes = original->getStats().memoryUsage;
    const ast::InstanceBodySymbol* dense = &ownerTop;
    CHECK_FALSE(original->makeImportedBodyProcedureSnapshot({&dense, 1}, fullBytes));
    const auto* originalScope = original->getAnalyzedScope(retained);
    REQUIRE(originalScope);
    REQUIRE(originalScope->procedures.size() == 1);
    const auto originalDrivers = originalScope->procedures.front().getDrivers();
    REQUIRE(originalDrivers.size() == 1);
    const auto* driver = originalDrivers.front();
    const auto bounds = driver->getBounds();
    const auto* selected = &retained;
    CHECK_FALSE(original->makeImportedBodyProcedureSnapshot({&selected, 1}, fullBytes, fullBytes));
    auto snapshot = original->makeImportedBodyProcedureSnapshot({&selected, 1}, fullBytes);
    REQUIRE(snapshot);
    CHECK(snapshot->getStats().memoryUsage < fullBytes);
    CHECK_FALSE(snapshot->getAnalyzedScope(ownerTop));
    std::weak_ptr discarded = original;
    original.reset();
    CHECK(discarded.expired());
    const auto* keptScope = snapshot->getAnalyzedScope(retained);
    REQUIRE(keptScope);
    REQUIRE(keptScope->procedures.size() == 1);
    REQUIRE(keptScope->procedures.front().getDrivers().size() == 1);
    CHECK(keptScope->procedures.front().getDrivers().front() == driver);
    CHECK(driver->getBounds() == bounds);

    auto current = std::make_shared<ast::Compilation>();
    current->importDefinition(library, "stable", sources);
    bool imported = false;
    current->setInstanceBodyReuseHooks([&](ast::Compilation& target,
                                          ast::InstanceBodySymbol& body) {
        if (body.getDefinition().name == "stable")
            imported = target.tryImportInstanceBody(owner, retained, body);
    }, {});
    const auto edited = syntax::SyntaxTree::fromText(consumer(true), sources);
    current->addSyntaxTree(edited);
    (void)current->getSemanticDiagnostics();
    REQUIRE(imported);
    analysis::AnalysisManager replay(options);
    CHECK_THROWS_AS(replay.setProcedureReuse(snapshot), std::invalid_argument);
    replay.setImportedBodyProcedureReuse(snapshot);
    current->freeze();
    replay.analyze(*current);
    current->unfreeze();
    CHECK(replay.getProcedureReuseCounts().first == 1);

    ast::Compilation native;
    native.importDefinition(library, "stable", sources);
    native.addSyntaxTree(edited);
    (void)native.getSemanticDiagnostics();
    analysis::AnalysisManager expected(options);
    native.freeze();
    expected.analyze(native);
    native.unfreeze();
    REQUIRE_FALSE(expected.getDiagnostics().empty());
    CHECK(diagnosticMessages(sources, replay.getDiagnostics()) ==
          diagnosticMessages(sources, expected.getDiagnostics()));
}

TEST_CASE("Native closed type provenance retains objects and rejects contextual types atomically",
          "[scope-semantic][scope-native-type-context]") {
    SourceManager sources;
    auto tree = syntax::SyntaxTree::fromText(R"(
module fixed #(parameter type T=logic)(input T a, output T y); assign y=a; endmodule
module top;
 typedef enum logic [1:0] {Idle, Busy} state_t;
 typedef struct packed {state_t state; logic [3:0] data;} word_t;
 typedef word_t words_t [2];
 typedef struct {word_t data; string text;} open_t;
 class context_t; typedef logic [3:0] nested_t; endclass
 word_t a,y;
 fixed #(.T(word_t)) dut(.*);
endmodule
)", sources, "native-types.sv");
    ast::Compilation compilation;
    compilation.addSyntaxTree(tree);
    (void)compilation.getSemanticDiagnostics();
    REQUIRE(compilation.getRoot().topInstances.size() == 1);
    const auto& top = compilation.getRoot().topInstances.front()->body;
    const auto& body = top.find("dut")->as<ast::InstanceSymbol>().body;
    const auto& word = top.find("word_t")->as<ast::Type>();
    const auto* canonical = &word.getCanonicalType();
    CHECK_FALSE(compilation.isFixedInstanceBodyTypeArgument(word, body));
    REQUIRE(compilation.retainInstanceBodyTypeDependency(word));
    CHECK(compilation.isFixedInstanceBodyTypeArgument(word, body));
    CHECK(&word.getCanonicalType() == canonical);
    REQUIRE(compilation.retainInstanceBodyTypeDependency(top.find("words_t")->as<ast::Type>()));
    CHECK_FALSE(compilation.retainInstanceBodyTypeDependency(top.find("open_t")->as<ast::Type>()));
    const auto& context = top.find("context_t")->as<ast::ClassType>();
    CHECK_FALSE(compilation.retainInstanceBodyTypeDependency(context.find("nested_t")->as<ast::Type>()));
    (void)compilation.prepareInstanceBodyReuse(body);
    CHECK_FALSE(compilation.retainInstanceBodyTypeDependency(word));
}

TEST_CASE("Frozen flow snapshot release preserves active readers without retaining a generation chain",
          "[scope-semantic][imported-body-flow]") {
    LibraryWorkspace files;
    files.write(files.root / "fixed.sv",
                "module stable(input logic a, output logic y); always_comb y=a; endmodule\n");
    const std::string text = "module top; logic a,y; stable dut(.*); endmodule\n";
    files.write(files.root / "consumer.sv", text);
    files.write(files.root / "design.f", "fixed.sv\nconsumer.sv\n");
    Config config;
    config.experimentalScopeSemanticCache = true;
    config.semanticCacheUnlimited = true;
    config.frozenSources = Config::FrozenSourcesConfig{
        .instances = std::vector<std::string>{"top.dut"}};
    config.flagsByFile = std::vector<Config::FlagSource>{
        {(files.root / "server.json").string(), "--single-unit --threads 1 --top top"}};
    Indexer indexer;
    ClientHarness client;
    auto driver = server::ServerDriver::createFromFileLists(
        indexer, client, config, {"design.f"}, files.root.string(), nullptr, true);
    REQUIRE(driver);
    auto cache = driver->options.get<server::ScopeBodyImport>()->cache.lock();
    REQUIRE(cache);
    REQUIRE(cache->status().analysisBytes > 0);
    {
        const auto before = cache->status();
        auto tree = syntax::SyntaxTree::fromText(
            "module stable(input logic a, output logic y); assign y=~a; endmodule\n" + text,
            driver->sm, "replacement.sv", "", driver->options);
        server::ServerCompilationAnalysis fallback(
            driver->options, {tree}, driver->sm, {}, false, driver->driver.getSourceOwner());
        CHECK(fallback.libraryImportStatus().witnessFailure == "provider-path-conflict");
        auto& diagnostics = fallback.getAnalysisManager();
        CHECK(&fallback.getAnalysisManager() == &diagnostics);
        CHECK_FALSE(fallback.compilation.hasImportedInstanceBodies());
        const auto after = cache->status();
        CHECK(after.analysisHits == before.analysisHits);
        CHECK(after.analysisBytes == before.analysisBytes);
        CHECK(after.publications == before.publications);
    }
    auto current = std::make_shared<ast::Compilation>(driver->options);
    REQUIRE(server::importTrustedUvm(*current, driver->sm, driver->options));
    current->addSyntaxTree(syntax::SyntaxTree::fromText(text, driver->sm, "next.sv", "",
                                                       driver->options));
    (void)current->getSemanticDiagnostics();
    REQUIRE(current->hasImportedInstanceBodies());
    auto lease = cache->analysisFor(*current);
    REQUIRE(lease);
    const auto bytes = cache->status().analysisBytes;
    std::weak_ptr<const analysis::AnalysisManager> weak = lease;
    REQUIRE(cache->releaseAnalysisSnapshots());
    CHECK(cache->status().analysisBytes == 0);
    CHECK(cache->status().pinnedBytes >= bytes);
    {
        analysis::AnalysisManager replay(lease->getOptions());
        replay.setImportedBodyProcedureReuse(lease);
        current->freeze(); replay.analyze(*current); current->unfreeze();
        CHECK(replay.getProcedureReuseCounts().first > 0);
    }
    lease.reset();
    CHECK(weak.expired());
    CHECK(cache->status().pinnedBytes == 0);
}
