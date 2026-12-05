//------------------------------------------------------------------------------
// ServerDriver.h
// Server driver class for processing syntax trees with indexing support
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once
#include "Config.h"
#include "ServerDiagClient.h"
#include "SlangLspClient.h"
#include "ast/ServerCompilation.h"
#include "codeactions/CodeActionDispatch.h"
#include "completions/CompletionDispatch.h"
#include "diagnostics/DiagnosticWorker.h"
#include "document/DefinitionInfo.h"
#include "document/FrozenSourceRegistry.h"
#include "lsp/RequestContext.h"
#include "lsp/URI.h"
#include "util/SourceContextHints.h"
#include "util/SourceStorageRegistry.h"
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

#include "slang/driver/Driver.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"
#include "slang/util/FlatMap.h"

namespace isolated_diagnostics {
struct Result;
}

namespace server {
using namespace slang;
struct DocumentAnalysisInputs;
class DocumentEditTransaction;

/// @brief Manages the document handles, which include open and referenced symbols/documents.
/// Syntax trees and options are used to build one, after flags are processed via a slang driver.
/// Compilations can be created either from a document (using the index to populate) or the existing
/// options passed in a filelist
class ServerDriver {
    friend class MethodScopeOverlay;
    friend class BodyDiagnosticCache;
    friend class SlangDoc;
    std::shared_ptr<driver::Driver> m_driverOwner;
    std::shared_ptr<SourceStorageRegistry> m_sourceRegistry;
    struct RenameEdits {
        std::string_view name;
        std::string_view spelling;
        std::vector<std::pair<lsp::Location, std::string>> connections;
    };
    bool m_stagedRetirement = false;
    static std::unique_ptr<ServerDriver> isolateFixedProviderSources(
        std::unique_ptr<ServerDriver> prepared, const std::vector<std::string>& buildfiles,
        std::optional<std::string_view> workspaceFolder, const ServerDriver* editorOverlays,
        bool requireValidConfig, const lsp::RequestContext* retirementContext);

public:
    /// Create an explore driver; failed loads return null when requireValidConfig is set.
    static std::unique_ptr<ServerDriver> createForExplore(
        Indexer& indexer, SlangLspClient& client, const Config& config,
        std::optional<std::string_view> workspaceFolder = std::nullopt,
        const ServerDriver* oldDriver = nullptr, bool requireValidConfig = false,
        bool deferOpenDiagnostics = false, const lsp::RequestContext* retirementContext = nullptr);

    /// Create a build driver; failed loads return null when requireValidConfig is set.
    static std::unique_ptr<ServerDriver> createFromFileLists(
        Indexer& indexer, SlangLspClient& client, const Config& config,
        std::vector<std::string> buildfiles,
        std::optional<std::string_view> workspaceFolder = std::nullopt,
        const ServerDriver* oldDriver = nullptr, bool requireValidConfig = false,
        bool deferOpenDiagnostics = false, const lsp::RequestContext* retirementContext = nullptr);
    /// Mapping of URI to SlangDoc, which may hold a shallow analysis of the document
    std::unordered_map<URI, std::shared_ptr<SlangDoc>> docs;

    // Owned by the Slang Driver
    SourceManager& sm;
    DiagnosticEngine& diagEngine;
    SlangLspClient& client;

    driver::Driver& driver;

    /// Options parsed from the flags on creation
    Bag options;

    // References m_client, receives diags from the engine
    std::shared_ptr<ServerDiagClient> diagClient;
    // The current compilation, if one has been created
    std::unique_ptr<ServerCompilation> comp;

    CompletionDispatch completions;
    CodeActionDispatch codeActions;

    /// Release disposable models before constructing a replacement at a quiescent boundary.
    void prepareForContextRetirement(bool releaseFullAnalysisCaches = false);
    /// Latest editor text retained outside the retiring source namespace.
    void deferDocumentChanges(const lsp::DidChangeTextDocumentParams& params);
    void deferDocumentOpen(const lsp::DidOpenTextDocumentParams& params);
    void deferDocumentSave(const lsp::DidSaveTextDocumentParams& params);
    void flushDeferredSaveIndexes(const lsp::RequestContext& ctx);
    bool hasDeferredSaveIndexes() const { return !m_deferredSaveIndexes.empty(); }
    std::string_view editorText(const URI& uri) const;
    std::optional<int> editorVersion(const URI& uri) const;
    size_t deferredEditorBytes() const;
    bool retainFixedScopeOpen(const URI&, std::string_view text, int version);
    bool retainFixedScopeChanges(const lsp::DidChangeTextDocumentParams&);
    bool retainFixedScopeSave(const lsp::DidSaveTextDocumentParams&);
    void requireFixedScopeQueryCoordinates(const URI&) const;
    SourceStorageRegistry::Usage sourceStorageUsage() { return m_sourceRegistry->usage(sm); }

    bool isUvmPrefixCacheEnabled() const {
        return (m_config.experimentalUvmPrefixCache.value() ||
                m_config.experimentalUvmSemanticCache.value()) &&
               (!m_config.experimentalFrozenSources.value() || m_frozenWitnessUsable);
    }
    rfl::Generic trustedUvmStatus() const;
    rfl::Generic scopeLibraryStatus() const;
    bool hasStaleSyntaxPrefixInputs() const { return m_syntaxInputFailure.has_value(); }
    // A document requesting bundled native replay still validates the completed
    // tree's UVM macro contract before offering it to optional prefix consumers.
    std::shared_ptr<syntax::SyntaxTree> resumeScopeLibrary(
        std::span<const std::filesystem::path> paths, std::span<const SourceBuffer> buffers,
        const Bag& options, bool nativeReplay, const lsp::RequestContext& ctx = {},
        bool frozenFallback = false, bool* usedNativeUvmArchive = nullptr);
    bool isTrustedScopeSource(const std::filesystem::path& path) const;
    void invalidateUvmParseCache();
    bool isTrustedUvmSource(const std::filesystem::path& path) const;
    void preserveTrustedUvmForRetirement(bool enabled = true) { m_preserveTrustedUvm = enabled; }
    bool isFrozenSourcesEnabled() const { return m_config.experimentalFrozenSources.value(); }
    bool isCooperativeAnalysisEnabled() const {
        return m_config.experimentalCooperativeAnalysis.value();
    }
    std::optional<std::string> frozenInputWitnessFailure(
        slang::function_ref<void()> checkCancelled = {},
        SourceManager::RecordedLookupProof* lookupProof = nullptr) const;
    /// Only call after the complete current-input witness succeeds in this dispatch.
    void noteSuccessfulFrozenInputWitness(const lsp::RequestContext& ctx,
                                          SourceManager::RecordedLookupProof lookupProof) {
        ctx.recordInputWitness(m_snapshotOwner, m_snapshotRevision);
        m_frozenLookupProof = lookupProof;
        m_frozenLookupProofRequest = ctx.id();
    }
    std::shared_ptr<syntax::SyntaxTree> resumeFrozenSources(
        std::span<const std::filesystem::path> paths, std::span<const SourceBuffer> buffers,
        const Bag& options, bool nativeReplay, const syntax::SyntaxTree* previousUnit,
        const lsp::RequestContext& ctx);
    rfl::Generic frozenSourcesStatus() const;
    void refreshFrozenSources();
    void setFrozenWitnessFailure(const std::optional<std::string>& reason);
    void updateFrozenSourcePlans(std::span<const std::filesystem::path> paths,
                                 const std::shared_ptr<syntax::SyntaxTree>& tree);
    std::shared_ptr<syntax::SyntaxTree> getFrozenIndependentTree(std::string_view path,
                                                                 const Bag& options);

    /// @brief Destructor
    ~ServerDriver() {
        // Clear diags from this driver
        if (diagClient->publishesOnDestruction())
            diagClient->clearAndPush();
        docs.clear(); // Release document owners before the SDK Driver / SourceManager.
    };

    /// @brief Gets a document by URI, creating it if it doesn't exist
    void openDocument(const URI& uri, const std::string_view text,
                      std::optional<int> version = std::nullopt,
                      bool deferConfiguredDiagnostics = false);

    /// @brief Close a document and remove it from the open docs set
    void closeDocument(const URI& uri);

    /// @brief Reload a document from disk, used when external tools modify open files
    void reloadDocument(const URI& uri);

    uint64_t getDependencyIndexRevision() const { return m_indexer.getRevision(); }

    // Carries the first sequential target's graph across a failed isolation
    // attempt. Sequential diagnostics recheck its document and source state.
    struct SequentialDiagnosticInputs {
        std::shared_ptr<const DocumentAnalysisInputs> graph;
        const SlangDoc* document = nullptr;
        uint64_t snapshotRevision = 0;
        uint64_t ownerEpoch = 0;
        size_t sourceEntries = 0;
    };
    struct DiagnosticSnapshot {
        std::shared_ptr<const void> owner;
        uint64_t revision;
        uint64_t indexRevision;
        uint64_t diagnosticGeneration;
        // Foreground cancellation is advisory. Publication still checks every input.
        std::optional<size_t> schedulingSourceEntries;
        std::vector<BufferID> buffers;
        DiagnosticJobMetadata metadata;
        std::shared_ptr<const diagnostic_snapshot::Input> input;
        std::optional<DiagnosticSourceReplacement> sourceReplacement;
        SequentialDiagnosticInputs sequential;
    };
    std::optional<DiagnosticSnapshot> captureDiagnosticSnapshot(
        const lsp::RequestContext& ctx, SequentialDiagnosticInputs* sequential = nullptr,
        bool pinSourceBytes = false);
    bool isDiagnosticSnapshotCurrent(const DiagnosticSnapshot&) const;
    bool shouldCancelDiagnosticSnapshot(DiagnosticSnapshot&) const;
    enum class DiagnosticSnapshotOutcome { Obsolete, Published, Failed };
    DiagnosticSnapshotOutcome finishDiagnosticSnapshot(const DiagnosticSnapshot&,
                                                        isolated_diagnostics::Result&,
                                                        const lsp::RequestContext&);
    void commitDiagnosticSnapshot(const DiagnosticSnapshot&, DiagnosticJobOutput,
                                  const lsp::RequestContext& ctx);

    bool hasPendingDiagnostics() const { return !m_pendingIncludedDiagnostics.empty(); }
    void runPendingDiagnostics(const lsp::RequestContext& ctx = {},
                               const SequentialDiagnosticInputs* sequential = nullptr);
    // DTOs have already passed their complete proof; only transport waits for
    // the current query response. No compiler state is retained here.
    void publishCertifiedLocalDiagnostics(const URI&, bool deferTransport);
    void publishCertifiedLocalInactiveRegions(const URI&, std::vector<lsp::Range>,
                                              bool deferTransport);
    void flushCertifiedLocalDiagnostics();
    bool hasCertifiedLocalDiagnostics() const { return m_certifiedLocalPublication.has_value(); }

    void onDocDidChange(const lsp::DidChangeTextDocumentParams& params,
                        const lsp::RequestContext& ctx = {},
                        DocumentEditTransaction* transaction = nullptr);

    /// @brief Update the index and refresh relevant diagnostics after a document is saved
    void onDocDidSave(SlangDoc& doc, bool deferPendingDiagnostics = false);

    /// @brief Checks if a document is open
    bool isDocumentOpen(const URI& uri);

    /// @brief Handle workspace file change notifications from the file watcher
    /// Reloads disk-backed dependencies before analysis, preserving editor-owned buffers.
    void onWorkspaceDidChangeWatchedFiles(const lsp::DidChangeWatchedFilesParams& params);

    std::shared_ptr<SlangDoc> getDocument(const URI& uri);
    std::shared_ptr<SlangDoc> tryGetDocument(const URI& uri);

    /// Record the active instance for the module reached by `instPath`, then invalidate
    /// every open document's cached analysis so subsequent hovers/gotos see the new
    /// selection. Refreshes client-side code lenses and inlay hints.
    bool setActiveInstance(std::string_view hierPath, const lsp::RequestContext& ctx = {});

    /// Load nearest indexed dependencies, recursing through packages and interfaces.
    /// When fullHierarchy is set, also recurse through instantiated modules.
    std::vector<std::shared_ptr<syntax::SyntaxTree>> getDependentTrees(
        std::shared_ptr<syntax::SyntaxTree> tree, bool fullHierarchy = false,
        const lsp::RequestContext& ctx = {});

    /// Infer include paths for this syntax tree only, then refresh its include relationships.
    std::shared_ptr<syntax::SyntaxTree> parseShallowTree(SourceBuffer buffer, Bag& documentOptions,
                                                         const lsp::RequestContext& ctx = {});

    /// Identifies a file's selected enclosing source and occurrence within that source.
    struct IncludeContextSelection {
        /// File whose analysis should use this context.
        URI uri;
        /// Root source containing the include, possibly through other headers.
        URI source;
        /// Zero-based occurrence of this file in the root source's include list.
        size_t occurrence = 0;
    };

    /// A parsed include occurrence and the source that owns its compilation.
    struct IncludeContext {
        /// Root document providing the compilation and preprocessor context.
        std::shared_ptr<SlangDoc> source;
        /// Buffer for this particular include occurrence.
        BufferID buffer;
        /// Immediate include directive, used for navigation.
        lsp::Location location;
        /// Stable ordinal among this file's occurrences in the root source.
        size_t occurrence;
    };

    /// Find active include occurrences, with the selected context first.
    /// selectedOnly stops after finding a usable context for document analysis.
    std::vector<IncludeContext> getIncludeContexts(const std::filesystem::path& path,
                                                   bool selectedOnly = false,
                                                   const lsp::RequestContext& ctx = {});

    /// Select a validated include occurrence and refresh open documents and annotations.
    bool setIncludeContext(const IncludeContextSelection& selection,
                           const lsp::RequestContext& ctx = {});

    struct PackageIncludeContext {
        std::shared_ptr<syntax::SyntaxTree> tree;
        BufferID buffer;
        bool configuredUnitDeclaration = false;
    };
    std::optional<PackageIncludeContext> trustedLibrarySourceContext(const URI& uri) const;
    /// Current configured declarations must not replace a fixed global namespace.
    bool hasCompatibleTrustedNamespace() const;

    /// Find an already-known including root without parsing the rest of the workspace.
    std::optional<PackageIncludeContext> getIncludeContext(
        const URI& uri, const syntax::SyntaxTree* previous = nullptr,
        const lsp::RequestContext& ctx = {});

    bool isPackageContextDeferred(const URI& uri) const;
    bool hasExplicitContextError(const URI& uri) const;
    void requireExplicitContext(const URI& uri) const;
    void issueExplicitContextDiagnostics(const URI& uri);
    bool isPackageOnlyContext(const URI& uri) const;
    /// Query-only package views; full diagnostic snapshot mode remains unchanged.
    bool isPackageQueryContext(const URI& uri) const;
    void updatePackageContextKind(const URI& uri, const std::shared_ptr<syntax::SyntaxTree>& tree);
    uint64_t getExplicitContextRevision(const URI& uri) const;
    bool hasConfiguredCompilationInputs() const {
        return m_config.compilationFilelist.value().has_value() ||
               m_config.uvm.value().has_value() || !m_configuredUnits.empty();
    }
    bool hasSourceContextHints() const { return !m_explicitContexts.empty(); }
    uint64_t getContextInputRevision() const { return m_snapshotRevision; }
    std::vector<std::filesystem::path> getContextWatchPaths() const;
    std::shared_ptr<const std::vector<std::filesystem::path>> getContextWatchCatalogue() const;
    bool configuredInputLoadFailed() const { return m_nativeInputsFailed; }
    // Returns true when the document's cached native syntax was checked and is current.
    bool refreshNativeCompilationUnit(SlangDoc& document, const lsp::RequestContext& ctx);
    std::optional<std::vector<std::shared_ptr<SlangDoc>>> getNativeDesignCompilationUnits(
        const lsp::RequestContext& ctx, bool& cachedTreesValidated);
    bool isUvmConfigurationInput(const std::filesystem::path& path) const;
    uint64_t getOwnerDiscoveryAttemptCount() const { return m_ownerDiscoveryAttempts; }
    const SemanticDiagnosticBatch::Statistics& getSemanticDiagnosticBatchStatistics() const {
        return m_semanticDiagnosticStatistics;
    }
    void refreshOpenIncludeContexts();

    /// Ordered preprocessing sources for an exploration document. Macro-header
    /// documents themselves are parsed normally, including nested preinclude files.
    std::vector<SourceBuffer> getExplorePreincludeBuffers(BufferID target);
    bool hasExplorePreincludes() const {
        return !comp && !m_config.explorePreincludeFiles.value().empty();
    }
    bool isExplorePreinclude(const URI& uri) const;
    void issueExplorePreincludeDiagnostics(BufferID target);

    std::vector<std::shared_ptr<syntax::SyntaxTree>> getDependentTrees(
        std::shared_ptr<syntax::SyntaxTree> tree, const URI* target,
        const lsp::RequestContext& ctx = {});

    std::vector<std::string> getModulesInFile(const std::string& path);

    /// @brief Gets definition information for a symbol at an LSP position, used for
    /// hovers and definitions
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @return Optional definition information
    std::optional<DefinitionInfo> getDefinitionInfoAt(
        const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx = {},
        std::shared_ptr<ShallowAnalysis> analysis = {});

    std::optional<lsp::SignatureHelp> getDocSignatureHelp(
        const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx,
        std::shared_ptr<ShallowAnalysis> analysis = {});

    /// @brief Gets hover information for a symbol at an LSP position
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @return Optional hover information, or nullopt if none available
    std::optional<lsp::Hover> getDocHover(
        const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx = {},
        std::optional<Config::HoverConfig::MacroView> macroView = {},
        std::shared_ptr<ShallowAnalysis> analysis = {});

    /// @brief Gets highlight positions for a symbol and all its references in a document
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @return Optional highlight information, or nullopt if no symbol found
    std::optional<std::vector<lsp::DocumentHighlight>> getDocDocumentHighlight(
        const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx = {});

    /// @brief Gets all references to a symbol in a document
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @param includeDeclaration Whether to include the declaration in results
    /// @return Optional vector of locations, or nullopt if no symbol found
    std::optional<std::vector<lsp::Location>> getDocReferences(const URI& uri,
                                                               const lsp::Position& position,
                                                               bool includeDeclaration,
                                                               const lsp::RequestContext& ctx = {},
                                                               RenameEdits* rename = nullptr);

    std::vector<lsp::CallHierarchyItem> getCallableHierarchyItems(
        const URI& uri, const lsp::Position& position, const lsp::RequestContext& ctx);
    std::vector<lsp::CallHierarchyIncomingCall> getCallableHierarchyIncoming(
        const lsp::CallHierarchyItem& item, const lsp::RequestContext& ctx);
    std::vector<lsp::CallHierarchyOutgoingCall> getCallableHierarchyOutgoing(
        const lsp::CallHierarchyItem& item, const lsp::RequestContext& ctx);

    /// @brief Renames a symbol in a document
    /// @param uri The URI of the document
    /// @param position The LSP position to query
    /// @param newName The new name for the symbol
    /// @return Optional workspace edit with all rename changes, or nullopt if no symbol found
    std::optional<lsp::WorkspaceEdit> getDocRename(const URI& uri, const lsp::Position& position,
                                                   std::string_view newName,
                                                   const lsp::RequestContext& ctx = {});

    static std::unique_ptr<ServerDriver> createFromTop(
        Indexer& indexer, SlangLspClient& client, const Config& config, const URI& topUri,
        std::optional<std::string_view> workspaceFolder, const ServerDriver* oldDriver,
        bool requireValidConfig = false, bool deferOpenDiagnostics = false,
        const lsp::RequestContext* retirementContext = nullptr);

    /// @brief Constructs a new ServerDriver instance by creating and configuring a driver
    /// internally
    /// @param indexer Reference to an indexer for symbol/macro indexing
    /// @param client Reference to the slang client for error reporting
    /// @param config Reference to the configuration object
    /// @param buildfiles List of build files to process
    /// @param requireValidConfig Log load errors without sending them to the editor.
    ServerDriver(Indexer& indexer, SlangLspClient& client, const Config& config,
                 std::vector<std::string> buildfiles,
                 std::optional<std::string_view> workspaceFolder, bool requireValidConfig = false,
                 const ServerDriver* overlays = nullptr,
                 const lsp::RequestContext* retirementContext = nullptr,
                 bool borrowInitialLibraries = false, const ServerDriver* editorOverlays = nullptr,
                 bool reuseInitialSources = false);

    size_t getWsRelativePathOffset(std::string_view path) const {
        return path.starts_with(m_workspacePathPrefix) ? m_workspacePathPrefix.size() : 0;
    }

    /// When true (default in `SLANG_DEBUG` builds), `getDocHover` returns a synthetic
    /// `**Token:** ...` hover for tokens with no resolved definition. Tests turn this off so
    /// goldens don't diverge between Debug and Release builds.
    static bool s_debugHoversEnabled;

private:
    bool hasCurrentDiagnosticSnapshotGeneration(const DiagnosticSnapshot&) const;
    void publishDiagnosticSnapshot(const DiagnosticSnapshot&, DiagnosticJobOutput,
                                   const lsp::RequestContext&);
    std::vector<std::filesystem::path> collectContextWatchPathInputs() const;
    mutable std::vector<std::filesystem::path> m_contextWatchRawPaths;
    mutable std::shared_ptr<const std::vector<std::filesystem::path>> m_contextWatchCatalogue;
    SemanticDiagnosticBatch::Statistics m_semanticDiagnosticStatistics;

    // This syntax-only probe discovers nested macro headers; no compilation is built.
    // Actual document trees parse the preincludes again and own all expanded tokens.
    std::shared_ptr<syntax::SyntaxTree> m_explorePreincludeTree;
    flat_hash_set<URI> m_explorePreincludeUris;
    flat_hash_set<std::string> m_reportedPreincludeFailures;
    uint64_t m_explorePreincludeRevision = 0;
    std::optional<uint64_t> m_publishedPreincludeRevision;
    flat_hash_set<URI> m_publishedPreincludeUris;

    /// Reference to the indexer for module/macro indexing
    Indexer& m_indexer;

    /// Configuration owned by this driver, including while a replacement is being validated.
    Config m_config;
    std::unique_ptr<FrozenSourceRegistry> m_frozenSources;
    FrozenSourcePlans m_frozenPlans;
    FrozenSourcePlanner m_frozenPlanner;
    std::vector<std::weak_ptr<syntax::SyntaxTree>> m_frozenPlanTrees;
    std::vector<std::string> m_frozenInstanceModules;
    std::map<std::vector<std::filesystem::path>, std::string> m_frozenDeclinedUnits;
    std::set<std::string> m_frozenAllowedPaths;
    bool m_frozenWitnessUsable = true;
    bool m_captureFrozenNativeSeed = false;
    bool m_batchFrozenPlanUpdates = false;
    void replanFrozenSources(std::span<const std::shared_ptr<syntax::SyntaxTree>> trees);
    void updateFrozenAllowedPaths(std::span<const std::shared_ptr<syntax::SyntaxTree>> trees);
    struct FrozenCommandInput {
        std::filesystem::path path;
        std::string bytes;
        std::error_code error;
    };
    std::vector<FrozenCommandInput> m_frozenCommandInputs;
    void configureFrozenSources(std::span<const std::shared_ptr<syntax::SyntaxTree>> trees);
    void configureFrozenInstances(const lsp::RequestContext& ctx = {});

    /// Whether config flags, command files, and source files loaded successfully.
    bool m_configLoaded = false;

    std::string m_workspacePathPrefix;

    /// Parse config flags and build files, load sources, create documents
    bool parseAndLoadSources(const std::vector<std::string>& buildfiles, bool requireValidConfig,
                             const ServerDriver* libraryInputs = nullptr,
                             bool reuseInitialSources = false,
                             std::span<const std::filesystem::path> uvmEditorPaths = {});

    /// Drop analysis state derived from the active design and refresh client-side annotations.
    void invalidateAnalysesAndRefreshClient();

    std::optional<DefinitionInfo> getMacroDefinitionInfo(const ShallowAnalysis& analysis,
                                                         const parsing::Token& token,
                                                         const syntax::SyntaxNode& referenceSyntax,
                                                         const lsp::RequestContext& ctx);
    std::optional<DefinitionInfo> traceNestedMacroDefinitions(const ShallowAnalysis& analysis,
                                                               const parsing::Token& token,
                                                               const lsp::RequestContext& ctx);
    std::optional<PackageIncludeContext> getMacroTraceContext(const ShallowAnalysis& analysis,
                                                              const lsp::RequestContext& ctx);

    /// Set of URIs for documents that are explicitly opened by the client
    flat_hash_set<URI> m_openDocs;
    struct DeferredEditorText {
        SmallVector<char> text;
        int version;
    };
    flat_hash_map<URI, DeferredEditorText> m_deferredEditorTexts;
    // These bytes are only inputs to an explicit rebuild. The SlangDoc keeps
    // the frozen buffer and the version associated with its source positions.
    flat_hash_map<URI, DeferredEditorText> m_fixedScopeEditorTexts;
    void retainFixedScopeText(SlangDoc&, SmallVector<char>, int version);
    bool isFixedSemanticSource(const std::filesystem::path&) const;
    flat_hash_set<URI> m_deferredSaveIndexes;
    void updateSavedDocumentIndex(SlangDoc& doc, const lsp::RequestContext& ctx);

    /// Included-header diagnostics awaiting refresh after an owner edit. Keep these
    /// across superseded didChange notifications until analysis actually completes.
    std::shared_ptr<const void> m_snapshotOwner = std::make_shared<int>(0);
    uint64_t m_snapshotRevision = 0;
    struct ScopedQueryView {
        URI uri;
        lsp::Position position;
        uint64_t snapshotRevision, indexRevision, contextRevision;
        std::shared_ptr<ShallowAnalysis> analysis;
        std::vector<std::shared_ptr<syntax::SyntaxTree>> inputs;
    };
    // Keep at most one position-specific view in a driver. It must not pin
    // the model through diagnostic preparation or driver retirement.
    std::optional<ScopedQueryView> m_scopedQueryView;
    void advanceSnapshotRevision() {
        m_scopedQueryView.reset();
        ++m_snapshotRevision;
    }
    SourceManager::RecordedLookupProof m_frozenLookupProof;
    uint64_t m_frozenLookupProofRequest = 0;
    uint64_t m_diagnosticGeneration = 0;
    uint64_t m_fullDiagnosticGeneration = 0;
    std::weak_ptr<ServerCompilationAnalysis> m_fullDiagnosticModel;
    std::shared_ptr<const struct NativeDiagnosticSnapshot> m_nativeDiagnosticSnapshot;
    flat_hash_map<URI, uint64_t> m_pendingIncludedDiagnostics;
    struct CertifiedLocalPublication {
        URI uri;
        uint64_t revision, generation, indexRevision;
        std::optional<std::vector<lsp::Range>> inactiveRegions;
    };
    std::optional<CertifiedLocalPublication> m_certifiedLocalPublication;

    enum class OwnerDiscoveryState { None, Unique, Ambiguous, LimitExceeded };
    struct OwnerDiscoveryCache {
        uint64_t indexRevision = 0;
        uint64_t ownerEpoch = 0;
        OwnerDiscoveryState state = OwnerDiscoveryState::None;
        bool oneCandidate = false;
        std::optional<URI> root;
    };
    std::unordered_map<URI, OwnerDiscoveryCache> m_ownerDiscovery;
    flat_hash_set<URI> m_automaticOwnerRoots;
    uint64_t m_ownerEpoch = 0;
    uint64_t m_ownerDiscoveryAttempts = 0;
    // Weak keys never retain obsolete parse trees after an edit. Cached names are
    // valid only for the immutable tree identity that produced them.
    using TreeIdentity = std::weak_ptr<syntax::SyntaxTree>;
    struct PackageContextKind {
        TreeIdentity tree;
        std::filesystem::path path;
        bool fullDesign;
        bool needsDesign;
    };
    // One weak syntax-only classification, never a physical-input certificate.
    std::optional<PackageContextKind> m_packageContextKind;

    /// Every source file covered by the build, including secondary single-unit buffers.
    flat_hash_set<URI> m_buildSourceUris;
    bool m_designUsesConfiguredUnits = false;
    std::vector<std::shared_ptr<SlangDoc>> m_configuredUnits;
    // Namespace compatibility is a pure relation between immutable provider and
    // configured syntax trees. Weak keys avoid retaining retired generations.
    struct TrustedNamespaceWitness {
        std::weak_ptr<struct TrustedUvmLibrary> library;
        std::vector<TreeIdentity> units;
        bool compatible;
    };
    mutable std::optional<TrustedNamespaceWitness> m_trustedNamespaceWitness;
    struct FixedScopeOverlayWitness {
        uint64_t libraryGeneration;
        uint64_t inputRevision;
    };
    mutable std::optional<FixedScopeOverlayWitness> m_fixedScopeOverlayWitness;
    void requireUnchangedFixedScopeOverlays() const;
    std::optional<PackageIncludeContext> fixedProviderSourceContext(const URI&) const;
    bool m_nativeInputsFailed = false;
    bool m_configurationInputsFailed = false;
    std::filesystem::path m_uvmEntryPath;
    std::shared_ptr<struct TrustedUvmLibrary> m_trustedUvm;
    std::string m_trustedUvmReason;
    std::optional<std::string> m_shippedUvmProfile;
    std::set<std::string> m_uvmPreparseDependencies;
    std::filesystem::path m_uvmParseCachePath;
    std::string m_uvmPreparseKey;
    bool m_uvmProjectCacheHit = false;
    bool m_uvmEditorSyntax = false;
    double m_uvmParseMs = 0, m_uvmArchiveWriteMs = 0, m_uvmArchiveLoadMs = 0;
    bool m_preserveTrustedUvm = false;
    bool prepareTrustedUvmLibrary();
    std::shared_ptr<struct TrustedUvmLibrary> m_trustedScopes;
    std::shared_ptr<class ScopeBodyCache> m_scopeBodies;
    std::shared_ptr<syntax::SyntaxTree> m_scopePrefix;
    std::shared_ptr<syntax::SyntaxTree> m_syntaxPrefix;
    struct FrozenBoundaryMacros {
        std::weak_ptr<syntax::SyntaxTree> owner;
        size_t frozenRoots;
        std::vector<const syntax::DefineDirectiveSyntax*> definitions;
    };
    std::optional<FrozenBoundaryMacros> m_frozenBoundaryMacros;
    std::shared_ptr<syntax::SyntaxTree> m_pendingSyntaxPrefix;
    // A pending startup tree with no fixed cut holds a sealed root journal.
    size_t m_pendingSyntaxRoots = 0;
    void discardPendingSyntaxPrefix();
    size_t startupSyntaxBoundary(std::span<const std::filesystem::path> paths,
                                 const syntax::SyntaxTree& tree,
                                 slang::function_ref<void()> check,
                                 bool allowCurrentOpenRoots = false) const;
    std::weak_ptr<syntax::SyntaxTree> m_syntaxPrefixBase;
    size_t m_syntaxPrefixRoots = 0, m_syntaxDeclinedRoots = 0;
    std::vector<BufferID> m_syntaxDeclinedInputs;
    size_t m_syntaxPrefixBytes = 0;
    uint64_t m_syntaxPrefixCaptures = 0, m_syntaxPrefixHits = 0;
    uint64_t m_syntaxPrefixRefusals = 0, m_syntaxPrefixWitnessFailures = 0;
    uint64_t m_syntaxPrefixBoundaryScans = 0;
    std::optional<std::string> m_syntaxInputFailure;
    std::vector<std::filesystem::path> m_scopeRoots;
    size_t m_scopeRootCount = 0;
    std::string m_scopeReason;
    std::shared_ptr<const struct ScopePreparationReport> m_scopePreparationReport;
    std::vector<FrozenInstanceCache::Selection> m_scopeInstanceSelections;
    std::shared_ptr<slang::ast::Compilation> m_declinedScopePlan;
    bool m_finishScopeHierarchyFromModel = false;
    uint64_t m_scopeResumes = 0;
    bool prepareScopeLibrary(const std::shared_ptr<syntax::SyntaxTree>& initialCheckpointTree,
                             size_t initialCheckpointRoots, bool allowNativePlan);
    void finishScopeHierarchy();
    std::filesystem::path m_uvmDirectory;
    bool m_uvmLibraryOnly = false;
    std::vector<std::filesystem::path> m_uvmWatchPaths;
    bool configureUvmLibrary(const std::filesystem::path& base, bool requireValidConfig,
                             std::span<const std::filesystem::path> uvmEditorPaths);
    bool completeUvmLibraryInputs(bool requireValidConfig);
    bool uvmConfigurationError(std::string_view message, bool requireValidConfig);
    uint64_t m_configuredUnitRevision = UINT64_MAX;
    uint64_t m_configuredUnitInstallRevision = 0;
    std::vector<std::shared_ptr<syntax::SyntaxTree>> m_currentConfiguredTrees;
    struct ConfiguredSourceIndex;
    std::shared_ptr<ConfiguredSourceIndex> m_configuredSourceIndex;
    std::shared_ptr<ConfiguredSourceIndex> getConfiguredSourceIndex(const lsp::RequestContext&);
    struct ConfiguredPackageIndex;
    std::shared_ptr<ConfiguredPackageIndex> m_configuredPackageIndex;
    struct CachedSourceHints {
        std::weak_ptr<void> owner;
        const char* data = nullptr;
        size_t size = 0;
        SourceContextHints hints;
    };
    std::unordered_map<std::string, CachedSourceHints> m_sourceHints;
    std::map<TreeIdentity, SourceContextImportHints, std::owner_less<TreeIdentity>>
        m_boundSourceHints;
    uint64_t m_boundHintsRevision = UINT64_MAX;
    std::unordered_map<URI, uint64_t> m_explicitResolutionRevision;
    std::unordered_map<URI, std::vector<lsp::Diagnostic>> m_explicitContextErrors;
    flat_hash_set<URI> m_explicitContexts;
    flat_hash_set<URI> m_packageOnlyContexts;
    bool refreshConfiguredUnits(const lsp::RequestContext& ctx = {}, bool forceNative = false);
    bool refreshNativeUnits(const lsp::RequestContext& ctx, bool force,
                            const slang::syntax::SyntaxTree* validatedTree = nullptr);
    bool m_nativeReplayInProgress = false;
    void installConfiguredUnits(std::vector<std::shared_ptr<syntax::SyntaxTree>> trees);
    SourceContextHints getSourceHints(BufferID buffer, const lsp::RequestContext& ctx = {});
    const SourceContextImportHints& getImportHints(const std::shared_ptr<syntax::SyntaxTree>& tree,
                                                   const lsp::RequestContext& ctx = {});
    std::optional<PackageIncludeContext> getExplicitIncludeContext(const URI& uri, bool& handled,
                                                                   const lsp::RequestContext& ctx);
    std::optional<BufferID> findPackageInclude(const syntax::SyntaxTree& tree,
                                               const std::filesystem::path& target) const;
    void addExplicitContextError(const URI& target, std::string message,
                                 std::optional<SourceContextHintRange> hint = {});
    std::vector<std::shared_ptr<syntax::SyntaxTree>> getExplicitDependencies(
        const std::shared_ptr<syntax::SyntaxTree>& tree, const URI& target, bool& handled,
        const lsp::RequestContext& ctx);
    std::shared_ptr<syntax::SyntaxTree> getHintedPackageTree(
        const std::shared_ptr<syntax::SyntaxTree>& tree, const SourceContextImportHints& imports,
        std::string_view name, const URI& target, bool& handled, const lsp::RequestContext& ctx);

    /// Explicit include selections by canonical header path, preserved across driver reloads.
    std::unordered_map<std::filesystem::path, IncludeContextSelection> m_includeSelections;

    void copyOpenDocumentsFrom(const ServerDriver* oldDriver,
                               bool deferConfiguredDiagnostics = false);

    // Source routing for one diagnostic pass over configured design inputs.
    struct DiagnosticSyntaxSources {
        flat_hash_set<std::filesystem::path> paths;
        std::weak_ptr<ServerCompilationAnalysis> publishedModel;
        std::optional<uint64_t> snapshotRevision;
        uint64_t indexRevision = 0;
        size_t sourceEntries = 0;
    };
    /// @brief Run shallow analysis and publish diagnostics and inactive regions for one document
    void analyzeDocument(SlangDoc& doc, const lsp::RequestContext& ctx = {},
                         SemanticDiagnosticBatch* batch = nullptr,
                         const DocumentAnalysisInputs* inputs = nullptr,
                         DiagnosticSyntaxSources* syntaxSources = nullptr);

    /// @brief Publish diagnostics for the active full compilation, optionally prioritizing a URI
    void publishCompilationDiagnostics(const URI* priorityUri = nullptr,
                                       const lsp::RequestContext* ctx = nullptr,
                                       const ServerCompilation::CurrentSyntaxInputs* inputs = nullptr,
                                       DiagnosticSyntaxSources* indexedSources = nullptr);

    /// Helper to add member references to the references vector
    void addMemberReferences(std::vector<lsp::Location>& references,
                             const ast::Symbol& parentSymbol, const ast::Symbol& targetSymbol,
                             bool isTypeMember = false, const lsp::RequestContext& ctx = {});

    bool addCompilationUnitReferences(std::vector<lsp::Location>& references,
                                      const ShallowAnalysis& analysis, const ast::Scope& unit,
                                      SourceLocation declaration, std::string_view name,
                                      bool forRename, const lsp::RequestContext& ctx);

    void publishInactiveRegions(SlangDoc& doc, const lsp::RequestContext& ctx = {},
                                std::shared_ptr<ShallowAnalysis> analysis = {});
};
} // namespace server
