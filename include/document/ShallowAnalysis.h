//------------------------------------------------------------------------------
// ShallowAnalysis.h
// Document analysis class for syntax and symbol analysis
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "Config.h"
#include "ast/ShallowCompilation.h"
#include "document/SymbolIndexer.h"
#include "document/SymbolTreeVisitor.h"
#include "document/SyntaxIndexer.h"
#include "lsp/LspTypes.h"
#include "lsp/RequestContext.h"
#include "util/Markdown.h"
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/Symbol.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/parsing/Token.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxNode.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/FlatMap.h"
namespace slang {
class DiagnosticEngine;
}
namespace server {
using namespace slang;

class DocumentHandle;
struct SystemTaskDoc;

/// Indexes and queries one source buffer within a shared shallow compilation.
class ShallowAnalysis {
public:
    /// Index the selected source buffer, retaining the compilation that owns its syntax and
    /// symbols.
    ShallowAnalysis(slang::BufferID buffer, std::shared_ptr<ShallowCompilation> compilation,
                    const lsp::RequestContext& ctx = {},
                    const ShallowAnalysis* syntaxSource = nullptr);
    /// @brief Constructs a DocumentAnalysis instance with syntax and symbol indexing
    ///
    /// An instance is created on every document open and change.
    /// It's designed to provide index structures for performing lookups, and all the data that's
    /// immediately queried by the client following an open or change.
    /// @param sourceManager Reference to the source manager for file operations
    /// @param buffer The source buffer containing the document to analyze
    /// @param tree The syntax tree for the document
    /// @param options Compilation options bag for semantic analysis
    /// @param trees Additional syntax trees that this document depends on
    ShallowAnalysis(SourceManager& sourceManager, slang::BufferID buffer,
                    std::shared_ptr<slang::syntax::SyntaxTree> tree, slang::Bag options,
                    const std::vector<std::shared_ptr<slang::syntax::SyntaxTree>>& allTrees = {},
                    const ServerCompilation* design = nullptr, const lsp::RequestContext& ctx = {},
                    bool packageOnly = false,
                    std::optional<slang::SourceLocation> queryLocation = {});

    /// @brief Retrieves document symbols for LSP outline view, called right after open
    /// @return Tree of LSP document symbols representing the document CST structure
    /// This also provides range info for "sticky scroll", where the open scopes stick at the top of
    /// the editor to provide context
    std::vector<lsp::DocumentSymbol> getDocSymbols(const lsp::RequestContext& ctx = {});

    /// @brief Gets document links for include directives, called right after open
    /// @return Vector of LSP document links to included files
    std::vector<lsp::DocumentLink> getDocLinks(const lsp::RequestContext& ctx = {}) const;

    slang::BufferID getIncludeTarget(const slang::syntax::IncludeDirectiveSyntax& directive,
                                     const lsp::RequestContext& ctx) const;

    /// @brief Gets hover information for a symbol at an LSP position
    /// @param position The LSP position to query
    /// @return Optional hover information, or nullopt if none available
    std::optional<lsp::Hover> getDocHover(const lsp::Position& position, bool noDebug = false);

    /// @brief Gets the token at a specific source location
    /// @param loc The source location to query
    /// @return Pointer to the token at the location, or nullptr if none found
    const slang::parsing::Token* getTokenAt(slang::SourceLocation loc) const;

    /// @brief Gets the word token at a specific source location
    /// @param loc The source location to query
    /// @return Pointer to the word token at the location, or nullptr if none found
    const slang::parsing::Token* getWordTokenAt(slang::SourceLocation loc) const {
        return syntaxes.getWordTokenAt(loc);
    }

    // @brief Gets the AST symbol at a specific source location
    // @param loc The source location to query
    // @return *Pointer* to the referenced symbol, or nullptr if not found
    const slang::ast::Symbol* getSymbolAt(slang::SourceLocation loc) const;

    class CallFormals {
    public:
        using SubroutineFormals = std::span<const ast::FormalArgumentSymbol* const>;
        using AssertionFormals = std::span<const ast::AssertionPortSymbol* const>;

        CallFormals(SubroutineFormals formals) : entries(formals) {}
        CallFormals(AssertionFormals formals) : entries(formals) {}

        size_t size() const;
        const ast::Symbol* operator[](size_t index) const;
        std::optional<size_t> indexOf(std::string_view name) const;

    private:
        std::variant<SubroutineFormals, AssertionFormals> entries;
    };

    static std::optional<CallFormals> getCallableFormals(const ast::Symbol& target);
    std::optional<CallFormals> getArgumentFormals(
        const syntax::ArgumentListSyntax& arguments) const;
    const ast::CheckerInstanceSymbol* getCheckerInstance(
        const syntax::HierarchicalInstanceSyntax& instance) const;
    const ast::Type* getConstructedType(const syntax::NewClassExpressionSyntax& expression) const;
    const ast::Type* getNewCompletionTarget(const parsing::Token& keywordPrefix) const;
    static const ast::GenericClassDefSymbol* findGenericClass(
        const syntax::ClassNameSyntax& name, const ast::ASTContext& context);

    /// Bind the receiver of a written member access when symbol lookup is insufficient.
    const ast::Expression* getMemberReceiver(const parsing::Token& dot, bool macroOnly) const;
    const ast::Type* getMemberReceiverType(const parsing::Token& dot, bool macroOnly) const;
    const SystemTaskDoc* getBuiltinCallDoc(
        const parsing::Token& name,
        std::optional<lsp::SignatureInformation>* arraySignature = nullptr,
        parsing::Token* declaration = nullptr) const;
    std::string_view getArrayIteratorIndexMethod(const parsing::Token& dot,
                                                parsing::Token* declaration = nullptr) const;
    struct RandomizeCompletions {
        std::vector<const ast::Symbol*> members;
        const ast::Scope* caller = nullptr;
    };
    std::optional<RandomizeCompletions> getRandomizeCompletions(SourceLocation loc,
                                                              bool localOnly) const;

    /// @brief Gets the AST scope at a specific source location
    /// @param loc The source location to query
    /// @return Pointer to the scope, or nullptr if not found
    const slang::ast::Scope* getScopeAt(slang::SourceLocation loc) const;

    /// @brief Gets a definition symbol by name using the compilation's root scope
    /// @param name The name of the definition to look up
    /// @return Pointer to the symbol, or nullptr if not found
    const slang::ast::Symbol* getDefinition(std::string_view name) const;

    /// @brief Gets module declarations in this document
    /// @return Vector of module declaration syntax nodes
    std::vector<const slang::syntax::ModuleDeclarationSyntax*> getModules() const;

    /// Whether the shared compilation still uses the latest source buffers.
    bool hasValidBuffers() const { return m_shallowCompilation->hasValidBuffers(); }

    /// Exact native contexts for a function / task syntax (including specializations).
    std::vector<const ast::SubroutineSymbol*> getSubroutines(const syntax::SyntaxNode&,
                                                             const lsp::RequestContext& = {},
                                                             bool prepareGenericContexts = false);

    /// Shared owner of the syntax, symbols, and compilation-wide analysis state.
    const std::shared_ptr<ShallowCompilation>& getShallowCompilation() const {
        return m_shallowCompilation;
    }

    /// Slang compilation used for symbol lookup.
    const std::shared_ptr<slang::ast::Compilation>& getCompilation() const {
        return m_shallowCompilation->getCompilation();
    }
    slang::BufferID getBuffer() const { return m_buffer; }
    const std::shared_ptr<slang::syntax::SyntaxTree>& getSyntaxTree() const {
        return m_shallowCompilation->getSyntaxTree();
    }

    /// @brief Gets semantic diagnostics after shallowly elaborating edited-file definitions.
    const Diagnostics& getSemanticDiagnostics() {
        return m_shallowCompilation->getSemanticDiagnostics();
    }

    /// @brief Ensures the shallow compilation has been analyzed and returns the slang
    /// `AnalysisManager`. Returns nullptr if analysis could not be run, for example no top
    /// instances.
    const slang::analysis::AnalysisManager* getAnalysisManager() {
        return m_shallowCompilation->getAnalysisManager();
    }

    /// @brief Gets a list of drivers for a given value symbol
    std::vector<const slang::analysis::ValueDriver*> getDrivers(
        const slang::ast::ValueSymbol& symbol) {
        return m_shallowCompilation->getDrivers(symbol);
    }

    /// @brief Return the corresponding symbol from the selected full-design instance, if any.
    const slang::ast::Symbol* getDesignSymbol(const slang::ast::Symbol& shallowSymbol) const {
        return m_shallowCompilation->getDesignSymbol(shallowSymbol);
    }

    /// Return the full-design instance referenced by a module, named parameter, or named port
    /// token at an instantiation site.
    std::optional<std::string> getDesignInstancePathAtToken(
        const slang::parsing::Token* token) const;

    /// Resolve an instantiation or hierarchical name in the already active configured design.
    SymbolList getBoundProviderSymbolsAtToken(const slang::parsing::Token& token,
                                              const slang::syntax::SyntaxNode& syntax) const;

    struct InterfaceTypeMemberBindings {
        SymbolList symbols;
        bool complete = true;
    };
    /// Resolve a class member reached through a shared interface-port typedef in each instance.
    std::optional<InterfaceTypeMemberBindings> getInterfaceTypeMemberBindings(
        const slang::parsing::Token& token, const slang::syntax::SyntaxNode& syntax) const;
    /// Resolve configuration syntax by its role in the active design.
    std::optional<SymbolList> getConfigSymbolsAtToken(const slang::parsing::Token& token,
                                                     const slang::syntax::SyntaxNode& syntax) const;
    SymbolList getReferenceSymbolsAtToken(const slang::parsing::Token* token) const;

    struct ClockingSignalBinding {
        const ast::ClockVarSymbol* clockvar;
        const ast::Symbol* source;
    };
    slang::SmallVector<ClockingSignalBinding, 2> getImplicitClockingSignals(
        const slang::parsing::Token& token) const;
    const ast::Type* getCoverageBinItemType(slang::SourceLocation loc) const;
    /// Collect resolved rule references in the full design, including other configuration files.
    bool addConfigReferences(std::vector<lsp::Location>& references,
                             slang::SourceLocation targetLocation, std::string_view name,
                             bool forRename, const lsp::RequestContext& ctx) const;
    bool addBindReferences(std::vector<lsp::Location>& references,
                           slang::SourceLocation targetLocation, std::string_view name,
                           bool forRename, const lsp::RequestContext& ctx) const;

    /// Return the selected full-design connection for an interface port, if available.
    const InterfaceConnection* getActiveInterfaceConnection(
        const slang::ast::InterfacePortSymbol& port) const {
        return m_shallowCompilation->getActiveInterfaceConnection(port);
    }

    /// @brief Gets the source manager for this analysis
    SourceManager& getSourceManager() const { return m_sourceManager; }

    /// @brief Generates debug hover information for a syntax node, traversing up the parent
    /// syntax pointers
    markup::Paragraph getDebugHover(const SourceLocation& loc) const;

    /// @brief Gets the AST symbol that a declared token refers to, if any
    const slang::ast::Symbol* getSymbolAtToken(const slang::parsing::Token* node) const;

    /// @brief Gets all AST symbols that a token refers to. A source token can denote multiple
    /// elaborated symbols, or both sides of an implicit connection.
    slang::SmallVector<const slang::ast::Symbol*, 2> getSymbolsAtToken(
        const slang::parsing::Token* node, const slang::syntax::SyntaxNode* parent = nullptr) const;

    struct ExternFormalBinding {
        const slang::ast::Symbol* symbol;
        const slang::syntax::SyntaxNode* prototypeDeclaration;
        slang::parsing::Token prototypeName;
    };
    std::optional<ExternFormalBinding> getExternFormalBinding(
        const slang::parsing::Token& token, const slang::syntax::SyntaxNode& syntax) const;

    /// @brief Gets the implicit per-iteration parameters for a loop-header genvar token.
    std::span<const slang::ast::ParameterSymbol* const> getGenvarIterationParametersAtToken(
        const slang::parsing::Token* node) const;

    /// Syntax finder for location->syntax mapping
    SyntaxIndexer syntaxes;

    /// Map from macro name to macro definition (last active definition)
    slang::flat_hash_map<std::string_view, const slang::syntax::DefineDirectiveSyntax*> macros;

    /// Map from macro usage syntax to the definition that was active at expansion time
    slang::flat_hash_map<const slang::syntax::SyntaxNode*,
                         const slang::syntax::DefineDirectiveSyntax*>
        macroUsageDefinitions;

    friend class DocumentHandle;
    friend class InlayHintCollector;

    /// @brief Gets the appropriate scope from a symbol for member access traversal
    /// @param symbol The symbol to get the scope from
    /// @return Pointer to the scope, or nullptr if the symbol doesn't have an accessible scope
    const slang::ast::Scope* getScopeFromSym(const slang::ast::Symbol* symbol) const;

    /// Gets the target struct scope when the location is an assignment pattern key.
    const slang::ast::Scope* getAssignmentPatternKeyScope(slang::SourceLocation loc) const;

    /// Gets the target struct scope at a possible assignment pattern key completion site.
    const slang::ast::Scope* getAssignmentPatternCompletionScope(slang::SourceLocation loc) const;

    /// Number of items required by an assignment pattern with a fixed array target.
    std::optional<size_t> getAssignmentPatternArraySize(
        const slang::syntax::AssignmentPatternExpressionSyntax& pattern) const;

    std::vector<lsp::InlayHint> getInlayHints(lsp::Range range,
                                              const struct Config::InlayHints& config,
                                              const lsp::RequestContext& ctx = {});

    /// @brief Finds all references to a symbol in this document and adds them to the vector
    /// @param references Vector to append references to
    /// @param targetLocation The source location of the target symbol
    /// @param targetName The name of the symbol to match
    void addLocalReferences(std::vector<lsp::Location>& references,
                            slang::SourceLocation targetLocation, std::string_view targetName,
                            const lsp::RequestContext& ctx = {}) const;

    struct PathPulseTerminal {
        const slang::ast::Symbol* symbol;
        slang::SourceRange range;
    };

    /// Returns the port bindings and physical subranges within a PATHPULSE identifier.
    slang::SmallVector<PathPulseTerminal, 2> getPathPulseTerminals(
        const slang::parsing::Token& token) const;

    static bool hasExpandedName(const slang::syntax::SyntaxTree& tree, std::string_view name,
                                const lsp::RequestContext& ctx);

    bool collectMacroRenameUses(std::span<const slang::SourceLocation> targets,
                                std::string_view name, std::vector<lsp::Location>& edits,
                                std::vector<lsp::Location>& otherBindings,
                                const lsp::RequestContext& ctx) const;
    bool hasExpandedEnumUse(slang::SourceLocation target, std::string_view base,
                            const lsp::RequestContext& ctx) const;
    static bool hasExpandedEnumName(const slang::syntax::SyntaxTree& tree, std::string_view base,
                                    const lsp::RequestContext& ctx);

    static std::optional<slang::SourceRange> editableMacroArgument(
        slang::SourceLocation location, std::string_view name, const SourceManager& sources);

    /// @brief Runs analysis on the shallow compilation and returns diagnostics
    /// @return The analysis diagnostics (owned by internal AnalysisManager)
    const Diagnostics& getAnalysisDiags() { return m_shallowCompilation->getAnalysisDiags(); }

private:
    /// Reference to the source manager. Not const because we may need to parse macro args.
    SourceManager& m_sourceManager;

    /// Buffer ID for this document
    slang::BufferID m_buffer;

    /// Keeps the syntax and symbols referenced by this file's indexes alive.
    std::shared_ptr<ShallowCompilation> m_shallowCompilation;

    /// Symbol tree visitor for /documentSymbols
    /// Currently this is relies on syntax, but we should switch it to use the shallow compilation
    /// when symbols exist
    SymbolTreeVisitor m_symbolTreeVisitor;

    /// Symbol indexer for syntax->symbol mappings of definitions; Used for lookups
    mutable SymbolIndexer m_symbolIndexer;
    mutable std::optional<std::vector<const ast::InstanceSymbol*>> m_boundInstances;
    const std::vector<const ast::InstanceSymbol*>& getBoundInstances() const;
    std::optional<SymbolList> getBindSymbolsAtToken(const parsing::Token& token,
                                                   const syntax::SyntaxNode& syntax) const;
    mutable slang::flat_hash_map<const slang::parsing::Token*, const slang::ast::Expression*>
        m_memberReceivers;
    struct RandomizeCallQuery {
        const ast::Scope* objectClass = nullptr;
        const ast::Scope* caller = nullptr;
        const syntax::ParenExpressionListSyntax* restrictions = nullptr;
        slang::SmallVector<std::string_view, 2> restrictedNames;
        struct ConstraintLoop {
            SourceRange body;
            slang::SmallVector<const ast::Symbol*, 2> variables;
        };
        std::vector<ConstraintLoop> loops;
        slang::flat_hash_map<SourceLocation, const ast::Symbol*> bindings;
    };
    enum class RandomizeRegion { Arguments, Restrictions, Body };
    struct RandomizeSite {
        const RandomizeCallQuery* call;
        RandomizeRegion region;
    };
    mutable slang::flat_hash_map<const syntax::SyntaxNode*, RandomizeCallQuery> m_randomizeCalls;
    std::optional<RandomizeSite> getRandomizeSite(const syntax::SyntaxNode& syntax,
                                                  SourceLocation loc) const;
    void bindRandomizeCall(RandomizeCallQuery& query, const syntax::ExpressionSyntax& method,
                           const syntax::InvocationExpressionSyntax* invocation,
                           const syntax::ArrayOrRandomizeMethodExpressionSyntax* with) const;

    struct IncludeTargets {
        slang::flat_hash_map<slang::SourceLocation, slang::BufferID> byDirective;
        bool checkedSkipped = false;
    };
    mutable std::optional<IncludeTargets> m_includeTargets;

    struct GenvarElaboration {
        const slang::ast::GenvarSymbol* source = nullptr;
        slang::SmallVector<const slang::ast::ParameterSymbol*> parameters;
        bool initialized = false;
    };
    mutable slang::flat_hash_map<const slang::syntax::LoopGenerateSyntax*, GenvarElaboration>
        m_genvarElaborations;

    mutable slang::flat_hash_map<const slang::ast::DefinitionSymbol*, const slang::ast::Scope*>
        m_interfaceFallbackScopes;
    mutable slang::flat_hash_map<const slang::ast::Symbol*, const slang::ast::InstanceSymbol*>
        m_interfaceArrayQueryElements;
    struct ArrayIteratorScope {
        slang::SourceRange expression;
        const slang::ast::Scope* scope;
        slang::SourceLocation declaration;
    };
    mutable slang::flat_hash_map<const slang::syntax::SyntaxNode*, std::vector<ArrayIteratorScope>>
        m_arrayIteratorScopes;
    mutable slang::flat_hash_map<const slang::syntax::ExpressionSyntax*,
                                 const slang::ast::Expression*>
        m_arrayMethodCalls;
    mutable slang::flat_hash_set<const slang::syntax::SyntaxNode*> m_boundPatternRegions;
    mutable slang::flat_hash_map<slang::SourceLocation, SymbolList> m_patternBindings;
    mutable slang::flat_hash_map<const slang::syntax::SyntaxNode*, InterfaceTypeMemberBindings>
        m_interfaceTypeMemberBindings;
    std::optional<SymbolList> getPatternBindings(const parsing::Token& token,
                                                 const syntax::SyntaxNode& syntax) const;
    mutable slang::flat_hash_set<const slang::syntax::SyntaxNode*> m_indexedConstraintLoops;
    mutable slang::flat_hash_map<slang::SourceLocation, SymbolList> m_constraintLoopBindings;
    const SymbolList* getConstraintLoopBindings(const parsing::Token& token,
                                                const syntax::SyntaxNode& syntax) const;
    const slang::ast::Expression& bindArrayMethodCall(const syntax::ExpressionSyntax& syntax,
                                                       const ast::Scope& scope) const;
    std::optional<lsp::SignatureInformation> getArrayMethodSignature(
        const parsing::Token& dot, const ast::Type& receiver, const ast::SystemSubroutine& method,
        const SystemTaskDoc& docs) const;
    const slang::ast::Scope* getArrayIteratorScope(const slang::syntax::SyntaxNode& syntax,
                                                   slang::SourceLocation loc) const;

    const GenvarElaboration* getGenvarElaborationAtToken(const slang::parsing::Token* node) const;

    const ast::Scope* getDeclaredAggregateScope(const syntax::StructUnionTypeSyntax& type) const;
    const ast::CoverageBinSymbol* getCoverageWithBin(const syntax::SyntaxNode* syntax,
                                                     slang::SourceLocation loc) const;

    const slang::ast::Symbol* getAssignmentPatternTargetSymbol(
        const slang::syntax::AssignmentPatternExpressionSyntax& pattern) const;
    const ast::Symbol* getExpressionTargetSymbol(const syntax::ExpressionSyntax& expression) const;

    const slang::ast::Scope* getAssignmentPatternTargetScope(
        const slang::syntax::AssignmentPatternExpressionSyntax& pattern) const;

    const slang::ast::Scope* getAssignmentPatternScopeAt(slang::SourceLocation loc,
                                                         bool allowIncompleteKey) const;

    /// @brief Helper method to check if a token is positioned over a selector
    bool isOverSelector(const slang::parsing::Token* node,
                        const slang::ast::LookupResult& result) const;

    /// @brief Helper method to handle lookup for scoped names (e.g., pkg::identifier)
    /// @param nameSyntax The name syntax to look up
    /// @param context The AST context for the lookup
    /// @return Pointer to the found symbol, or nullptr if not found
    const slang::ast::Symbol* handleScopedNameLookup(const slang::syntax::NameSyntax* nameSyntax,
                                                     const slang::ast::ASTContext& context) const;

    /// @brief Helper method to handle symbol lookup for interface port headers
    /// @param node The token being queried
    /// @param syntax The syntax node context
    /// @param scope The scope to search in
    /// @return Pointer to the found symbol, or nullptr if not found
    const slang::ast::Symbol* handleInterfacePortHeader(const slang::parsing::Token* node,
                                                        const slang::syntax::SyntaxNode* syntax,
                                                        const slang::ast::Scope* scope) const;

    /// @brief Finds the name syntax node associated with a given syntax node
    /// @param node The syntax node to search from
    /// @return Pointer to the name syntax, or nullptr if none found
    const slang::syntax::NameSyntax* findNameSyntax(const slang::syntax::SyntaxNode& node) const;
};

/// Completed semantic diagnostics may be reused only during one synchronous edit refresh.
/// Entries retain the producer (and its diagnostic argument pointers); recipient query
/// compilations remain private. Never retain this object across document mutations.
class SemanticDiagnosticBatch {
public:
    struct Statistics {
        uint64_t computations = 0;
        uint64_t hits = 0;
        uint64_t indexedDiagnostics = 0;
        uint64_t bufferValidations = 0;
    };
    explicit SemanticDiagnosticBatch(Statistics& statistics) : m_statistics(statistics) {}
    // The detached worker has already matched every input tree to this replay
    // snapshot. The manager must stay on that snapshot for this entire batch.
    SemanticDiagnosticBatch(Statistics& statistics, const SourceManager& verifiedSnapshot) :
        m_statistics(statistics), m_verifiedSnapshot(&verifiedSnapshot) {}
    struct Result {
        const Diagnostics& diagnostics;
        bool reused;
        std::span<const Diagnostic* const> attributed = {};

        // Pass the buffer of the analysis given to collect().
        void issueForBuffer(DiagnosticEngine& engine, const SourceManager& manager,
                            BufferID buffer) const;
    };
    Result collect(const std::shared_ptr<ShallowAnalysis>& analysis);
    Result collect(const std::shared_ptr<ShallowCompilation>& compilation, BufferID buffer);

private:
    using DiagnosticBuckets = slang::flat_hash_map<BufferID, std::vector<const Diagnostic*>>;
    struct Producer {
        std::shared_ptr<ShallowCompilation> model;
        std::optional<DiagnosticBuckets> buckets;
    };
    bool eligible(const ShallowCompilation& model);
    bool hasValidBuffers(const ShallowCompilation& model);
    Result reuseProducer(Producer& producer, BufferID buffer);
    Statistics& m_statistics;
    const SourceManager* m_verifiedSnapshot = nullptr;
    slang::flat_hash_map<const slang::syntax::SyntaxTree*,
                         slang::SmallVector<Producer, 2>> m_producers;
};

} // namespace server
