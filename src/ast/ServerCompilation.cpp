//------------------------------------------------------------------------------
// ServerCompilation.cpp
// Implementation of server compilation class
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "ast/ServerCompilation.h"

#include "ast/HierarchicalView.h"
#include "ast/InstanceVisitor.h"
#include "ast/ProjectedInstanceHierarchy.h"
#include "ast/ScopeBodyCache.h"
#include "ast/TrustedUvmLibrary.h"
#include "lsp/LspClient.h"
#include "util/Converters.h"
#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include "util/UvmPhaseTrace.h"
#include <algorithm>
#include <cctype>
#include <memory>
#include <ranges>
#include <rfl/NoExtraFields.hpp>
#include <rfl/json.hpp>
#include <tuple>
#include <utility>

#include "slang/ast/Compilation.h"
#include "slang/ast/RetiredScopeNameStorage.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceManager.h"
#include "slang/util/ScopeGuard.h"

namespace fs = std::filesystem;

namespace server {

namespace {

// Among instances of the same module, pick the one closest to the root, breaking ties by
// source location, then by hierarchical path. Used as a deterministic default "active"
// instance when the user hasn't picked one.
const slang::ast::InstanceSymbol* choosePreferredInstance(
    const std::vector<const slang::ast::InstanceSymbol*>& instances,
    const lsp::RequestContext& ctx = {}) {
    auto depth = [](const slang::ast::InstanceSymbol& i) {
        auto p = i.getHierarchicalPath();
        return std::count(p.begin(), p.end(), '.');
    };
    auto sortLoc = [](const slang::ast::InstanceSymbol& i) {
        auto* syntax = i.getSyntax();
        return syntax ? syntax->sourceRange().start() : i.location;
    };

    auto less = [&](const slang::ast::InstanceSymbol* a, const slang::ast::InstanceSymbol* b) {
        if (auto da = depth(*a), db = depth(*b); da != db) {
            return da < db;
        }
        auto la = sortLoc(*a), lb = sortLoc(*b);
        if (la.valid() != lb.valid()) {
            return la.valid();
        }
        if (la.valid() && la != lb) {
            return la < lb;
        }
        return a->getHierarchicalPath() < b->getHierarchicalPath();
    };

    const slang::ast::InstanceSymbol* preferred = nullptr;
    for (const auto* inst : instances) {
        ctx.checkpoint("during preferred instance selection");
        if (!preferred || less(inst, preferred)) {
            preferred = inst;
        }
    }
    return preferred;
}

void setActiveInterfaceInstance(
    const slang::ast::Symbol& symbol,
    std::unordered_map<std::string, hier::QualifiedInstance>& activeInstancesByModule,
    const SourceManager& sourceManager, const lsp::RequestContext& ctx = {}) {
    if (auto inst = symbol.as_if<slang::ast::InstanceSymbol>()) {
        activeInstancesByModule[std::string(inst->getDefinition().name)] =
            hier::toQualifiedInstance(*inst, sourceManager);
        return;
    }

    if (auto arr = symbol.as_if<slang::ast::InstanceArraySymbol>()) {
        for (const auto* element : arr->elements) {
            ctx.checkpoint("during interface selection array");
            if (element) {
                setActiveInterfaceInstance(*element, activeInstancesByModule, sourceManager, ctx);
            }
        }
    }
    else if (auto* port = symbol.as_if<slang::ast::InterfacePortSymbol>()) {
        auto connection = resolveInterfaceConnection(*port);
        if (connection.resolvedEndpoint && connection.resolvedEndpoint != &symbol)
            setActiveInterfaceInstance(*connection.resolvedEndpoint, activeInstancesByModule,
                                       sourceManager, ctx);
    }
}

void setConnectedInterfaceInstances(
    const slang::ast::InstanceSymbol& inst,
    std::unordered_map<std::string, hier::QualifiedInstance>& activeInstancesByModule,
    const SourceManager& sourceManager, const lsp::RequestContext& ctx = {}) {
    for (const auto* conn : inst.getPortConnections()) {
        ctx.checkpoint("during interface selection connection");
        if (!conn || conn->port.kind != slang::ast::SymbolKind::InterfacePort) {
            continue;
        }

        auto [connectedSym, _modport] = conn->getIfaceConn();
        if (!connectedSym) {
            continue;
        }

        setActiveInterfaceInstance(*connectedSym, activeInstancesByModule, sourceManager, ctx);
    }
}

const slang::ast::InstanceSymbol* getEnclosingInstance(const slang::ast::Symbol& symbol,
                                                       const lsp::RequestContext& ctx = {}) {
    for (auto* scope = symbol.getParentScope(); scope; scope = scope->asSymbol().getParentScope()) {
        ctx.checkpoint("during active generate selection");
        auto& scopeSymbol = scope->asSymbol();
        if (auto* body = scopeSymbol.as_if<slang::ast::InstanceBodySymbol>()) {
            return body->parentInstance;
        }
    }
    return nullptr;
}

void setActiveInstanceChain(
    const slang::ast::InstanceSymbol& target,
    std::unordered_map<std::string, hier::QualifiedInstance>& activeInstancesByModule,
    const SourceManager& sourceManager, const lsp::RequestContext& ctx = {}) {
    std::vector<const slang::ast::InstanceSymbol*> chain;
    auto* current = &target;
    while (current) {
        ctx.checkpoint("during active instance chain");
        chain.push_back(current);
        current = getEnclosingInstance(*current, ctx);
    }

    for (auto* instance : chain | std::views::reverse) {
        ctx.checkpoint("during active instance selection");
        setConnectedInterfaceInstances(*instance, activeInstancesByModule, sourceManager, ctx);
        // Let deeper selections override interface connections discovered on their ancestors.
        activeInstancesByModule[std::string(instance->getDefinition().name)] =
            hier::toQualifiedInstance(*instance, sourceManager);
    }
}

void setActiveGenerateScopes(
    const slang::ast::Symbol& symbol,
    std::unordered_map<std::string, std::string>& activeGenerateScopesByArray,
    const lsp::RequestContext& ctx = {}) {
    auto setActiveGenerateScope = [&](const slang::ast::GenerateBlockSymbol& block) {
        auto* parentScope = block.getParentScope();
        auto* array = parentScope
                          ? parentScope->asSymbol().as_if<slang::ast::GenerateBlockArraySymbol>()
                          : nullptr;
        if (array) {
            activeGenerateScopesByArray[array->getHierarchicalPath()] = block.getHierarchicalPath();
        }
    };

    if (auto* block = symbol.as_if<slang::ast::GenerateBlockSymbol>())
        setActiveGenerateScope(*block);
    for (auto* scope = symbol.getParentScope(); scope; scope = scope->asSymbol().getParentScope()) {
        ctx.checkpoint("during active generate selection");
        if (auto* block = scope->asSymbol().as_if<slang::ast::GenerateBlockSymbol>())
            setActiveGenerateScope(*block);
    }
}

slang::ast::LookupResult lookupHierarchyPath(slang::ast::Compilation& compilation,
                                             std::string_view path) {
    slang::ast::LookupResult result;
    if (path.empty())
        return result;

    slang::Diagnostics diagnostics;
    const auto& name = compilation.tryParseName(path, diagnostics);
    if (!diagnostics.empty())
        return result;

    slang::ast::ASTContext context(compilation.getRoot(), ast::LookupLocation::max);
    slang::ast::Lookup::name(name, context, ast::LookupFlags::AllowUnnamedGenerate, result);
    // An unqualified package name is not found by ordinary scoped lookup.
    if (!result.found && name.kind == syntax::SyntaxKind::IdentifierName) {
        const auto identifier = name.as<syntax::IdentifierNameSyntax>().identifier;
        result.found = compilation.getPackage(identifier.valueText());
    }
    return result;
}

const slang::ast::Symbol* lookupHierSymbol(slang::ast::Compilation& compilation,
                                           std::string_view path) {
    return lookupHierarchyPath(compilation, path).found;
}

const ast::InstanceSymbol* lookupIndexedInstance(ast::Compilation& compilation,
                                                 std::string_view module,
                                                 std::string_view path) {
    using namespace slang::ast;
    const auto* symbol = lookupHierSymbol(compilation, path);
    const auto* instance = symbol ? symbol->as_if<InstanceSymbol>() : nullptr;
    if (!instance || instance->getDefinition().name != module ||
        instance->getHierarchicalPath() != path ||
        instance->body.flags.has(InstanceFlags::Uninstantiated))
        return nullptr;
    for (auto* scope = instance->getParentScope(); scope;) {
        const auto& owner = scope->asSymbol();
        switch (owner.kind) {
            case SymbolKind::Root: return instance;
            case SymbolKind::InstanceBody: {
                const auto& body = owner.as<InstanceBodySymbol>();
                if (!body.parentInstance || body.flags.has(InstanceFlags::Uninstantiated))
                    return nullptr;
                scope = body.parentInstance->getParentScope();
                continue;
            }
            case SymbolKind::CheckerInstanceBody: {
                const auto& body = owner.as<CheckerInstanceBodySymbol>();
                scope = body.parentInstance ? body.parentInstance->getParentScope() : nullptr;
                continue;
            }
            case SymbolKind::GenerateBlock:
                if (!compilation.hasFlag(CompilationFlags::CheckUninstantiated) &&
                    owner.as<GenerateBlockSymbol>().isUninstantiated)
                    return nullptr;
                break;
            case SymbolKind::InstanceArray:
            case SymbolKind::CompilationUnit:
            case SymbolKind::GenerateBlockArray:
            case SymbolKind::AnonymousProgram: break;
            default: return nullptr;
        }
        scope = owner.getParentScope();
    }
    return nullptr;
}

using InstanceSelections = std::unordered_map<std::string, hier::QualifiedInstance>;

std::optional<InstanceSelections> projectActiveInstances(
    ast::Compilation& compilation, const ProjectedInstanceHierarchy& index,
    const InstanceSelections& previous, const SourceManager& sources,
    const lsp::RequestContext& ctx) {
    InstanceSelections next;
    for (const auto& [name, entry] : index.modules()) {
        ctx.checkpoint("during projected active selection");
        if (auto found = previous.find(std::string(name)); found != previous.end()) {
            if (entry.count == 1 ? entry.preferredPath == found->second.instPath
                                 : lookupIndexedInstance(compilation, name, found->second.instPath) !=
                                       nullptr) {
                next.emplace(found->first, found->second);
                continue;
            }
        }
        if (entry.count == 1) {
            const auto* sole = lookupIndexedInstance(compilation, name, entry.preferredPath);
            if (!sole)
                return std::nullopt;
            next.emplace(name, hier::toQualifiedInstance(*sole, sources));
        }
    }
    return next;
}

bool prepareActiveInstanceSelection(
    slang::ast::Compilation& compilation, const SourceManager& sourceManager,
    const std::string& hierPath,
    std::unordered_map<std::string, std::string>& preparedGenerate,
    std::unordered_map<std::string, hier::QualifiedInstance>& preparedInstances,
    const lsp::RequestContext& ctx) {
    auto* sym = lookupHierSymbol(compilation, hierPath);
    if (!sym) {
        return false;
    }

    setActiveGenerateScopes(*sym, preparedGenerate, ctx);

    if (auto* port = sym->as_if<ast::InterfacePortSymbol>()) {
        if (auto* enclosing = getEnclosingInstance(*port, ctx)) {
            setActiveInstanceChain(*enclosing, preparedInstances, sourceManager, ctx);
        }
        auto connection = resolveInterfaceConnection(*port);
        for (auto* connected : connection.sourcePath) {
            ctx.checkpoint("during connected interface selection");
            setActiveGenerateScopes(*connected, preparedGenerate, ctx);
            if (auto* connectedPort = connected->as_if<ast::InterfacePortSymbol>()) {
                if (auto* enclosing = getEnclosingInstance(*connectedPort, ctx)) {
                    setActiveInstanceChain(*enclosing, preparedInstances, sourceManager, ctx);
                }
            }
        }
        if (connection.resolvedEndpoint &&
            std::ranges::find(connection.sourcePath, connection.resolvedEndpoint) ==
                connection.sourcePath.end()) {
            setActiveGenerateScopes(*connection.resolvedEndpoint, preparedGenerate, ctx);
        }
        sym = connection.resolvedEndpoint;
    }

    if (auto* target = sym ? sym->as_if<ast::InstanceSymbol>() : nullptr) {
        setActiveInstanceChain(*target, preparedInstances, sourceManager, ctx);
        return true;
    }

    if (!sym)
        return false;
    if (auto* enclosing = getEnclosingInstance(*sym, ctx)) {
        setActiveInstanceChain(*enclosing, preparedInstances, sourceManager, ctx);
        return true;
    }
    return false;
}

// Walks up from `symbol` to the nearest enclosing module/interface instance body, or nullptr if
// the symbol isn't inside one.
const slang::ast::InstanceBodySymbol* enclosingInstanceBody(const slang::ast::Symbol& symbol) {
    for (auto* scope = symbol.getParentScope(); scope; scope = scope->asSymbol().getParentScope()) {
        if (scope->asSymbol().kind == slang::ast::SymbolKind::InstanceBody) {
            return &scope->asSymbol().as<slang::ast::InstanceBodySymbol>();
        }
    }
    return nullptr;
}

std::vector<hier::HierItem_t> getGenerateArrayChildren(
    const slang::ast::GenerateBlockArraySymbol& array, const SourceManager& sourceManager,
    const lsp::RequestContext& ctx = {}) {
    std::vector<hier::HierItem_t> result;
    for (const slang::ast::GenerateBlockSymbol* block : array.entries) {
        ctx.checkpoint("during generate children enumeration");
        hier::handleBlockScope(result, *block, sourceManager,
                               fmt::format("[{}]", block->constructIndex), ctx);
    }
    return result;
}

std::vector<hier::HierItem_t> getInstanceArrayChildren(const slang::ast::InstanceArraySymbol& array,
                                                       const SourceManager& sourceManager,
                                                       const lsp::RequestContext& ctx = {}) {
    std::vector<hier::HierItem_t> result;

    int32_t instanceIdx = array.range.left;
    int8_t step = array.range.isDescending() ? -1 : 1;
    for (const slang::ast::Symbol* element : array.elements) {
        ctx.checkpoint("during instance children enumeration");
        if (auto inst = element->as_if<slang::ast::InstanceSymbol>()) {
            hier::handleInstance(result, *inst, sourceManager, fmt::format("[{}]", instanceIdx),
                                 false, ctx);
            instanceIdx += step;
        }
    }

    return result;
}

bool isHierarchicalScope(const slang::ast::Symbol& sym) {
    switch (sym.kind) {
        case slang::ast::SymbolKind::Instance:
        case slang::ast::SymbolKind::InstanceArray:
        case slang::ast::SymbolKind::InterfacePort:
        case slang::ast::SymbolKind::GenerateBlock:
        case slang::ast::SymbolKind::GenerateBlockArray:
        case slang::ast::SymbolKind::Package:
            return true;
        default:
            return false;
    }
}

void collectGenerateArrays(const slang::ast::Scope& scope,
                           const slang::syntax::LoopGenerateSyntax& loop,
                           std::vector<const slang::ast::GenerateBlockArraySymbol*>& result) {
    for (auto& member : scope.members()) {
        if (auto* array = member.as_if<slang::ast::GenerateBlockArraySymbol>()) {
            if (array->getSyntax() == &loop)
                result.push_back(array);
            for (auto* entry : array->entries)
                collectGenerateArrays(*entry, loop, result);
        }
        else if (auto* block = member.as_if<slang::ast::GenerateBlockSymbol>()) {
            collectGenerateArrays(*block, loop, result);
        }
    }
}

std::optional<size_t> getActiveAncestorCount(
    const slang::ast::GenerateBlockArraySymbol& array,
    const std::unordered_map<std::string, std::string>& activeGenerateScopesByArray) {
    size_t count = 0;
    for (auto* scope = array.getParentScope(); scope; scope = scope->asSymbol().getParentScope()) {
        auto* block = scope->asSymbol().as_if<slang::ast::GenerateBlockSymbol>();
        if (!block)
            continue;

        auto* parentScope = block->getParentScope();
        auto* parentArray =
            parentScope ? parentScope->asSymbol().as_if<slang::ast::GenerateBlockArraySymbol>()
                        : nullptr;
        if (!parentArray)
            continue;

        auto active = activeGenerateScopesByArray.find(parentArray->getHierarchicalPath());
        if (active == activeGenerateScopesByArray.end())
            continue;
        if (active->second != block->getHierarchicalPath())
            return std::nullopt;
        count++;
    }
    return count;
}

const slang::ast::GenerateBlockArraySymbol* chooseGenerateArray(
    const std::vector<const slang::ast::GenerateBlockArraySymbol*>& arrays,
    const std::unordered_map<std::string, std::string>& activeGenerateScopesByArray) {
    const slang::ast::GenerateBlockArraySymbol* best = nullptr;
    std::tuple<int, int, std::string> bestKey;
    for (auto* array : arrays) {
        auto activeAncestorCount = getActiveAncestorCount(*array, activeGenerateScopesByArray);
        auto key = std::tuple(activeAncestorCount ? 0 : 1,
                              -static_cast<int>(activeAncestorCount.value_or(0)),
                              array->getHierarchicalPath());
        if (!best || key < bestKey) {
            best = array;
            bestKey = std::move(key);
        }
    }
    return best;
}

std::vector<hier::HierItem_t> getChildrenForScopeSymbol(const slang::ast::Symbol& sym,
                                                        const SourceManager& sourceManager,
                                                        const lsp::RequestContext& ctx = {}) {
    switch (sym.kind) {
        case slang::ast::SymbolKind::Instance:
            return hier::getScopeChildren(sym.as<slang::ast::InstanceSymbol>().body, sourceManager,
                                          ctx);
        case slang::ast::SymbolKind::InstanceArray:
            return getInstanceArrayChildren(sym.as<slang::ast::InstanceArraySymbol>(),
                                            sourceManager, ctx);
        case slang::ast::SymbolKind::InterfacePort:
            return hier::getInterfacePortChildren(sym.as<slang::ast::InterfacePortSymbol>(),
                                                  sourceManager, ctx);
        case slang::ast::SymbolKind::GenerateBlock:
            return hier::getScopeChildren(sym.as<slang::ast::GenerateBlockSymbol>(), sourceManager,
                                          ctx);
        case slang::ast::SymbolKind::GenerateBlockArray:
            return getGenerateArrayChildren(sym.as<slang::ast::GenerateBlockArraySymbol>(),
                                            sourceManager, ctx);
        case slang::ast::SymbolKind::Package:
            return hier::getScopeChildren(sym.as<slang::ast::PackageSymbol>(), sourceManager, ctx);
        default:
            return {};
    }
}

// Run slang's hierarchical lookup, returning the chain of scope-presenting symbols traversed
// (whether or not the final segment resolved). Each `LookupResult::Element` records a step
// slang took as it descended the path, so we get the partial chain for free even when a
// trailing segment doesn't exist (e.g. "top.foo[0].missing" yields [top, foo, foo[0]]).
std::vector<const slang::ast::Symbol*> lookupScopeChain(slang::ast::Compilation& compilation,
                                                        std::string_view hierPath) {
    auto lookup = lookupHierarchyPath(compilation, hierPath);
    std::vector<const slang::ast::Symbol*> chain;
    auto push = [&](const slang::ast::Symbol* sym) {
        if (!sym || !isHierarchicalScope(*sym)) {
            return;
        }
        if (!chain.empty() && chain.back() == sym) {
            return;
        }
        chain.push_back(sym);
    };

    for (const auto& element : lookup.path) {
        push(element.symbol);
    }
    push(lookup.found);
    return chain;
}

std::optional<std::vector<hier::HierItem_t>> tryGetScopeChildren(
    slang::ast::Compilation& compilation, const SourceManager& sourceManager,
    std::string_view hierPath, const lsp::RequestContext& ctx = {}) {
    if (hierPath.empty()) {
        std::vector<hier::HierItem_t> result;
        auto& root = compilation.getRoot();
        for (auto& inst : root.topInstances) {
            ctx.checkpoint("during hierarchy root enumeration");
            INFO("Adding top instance {}", inst->name);
            hier::handleInstance(result, *inst, sourceManager, true, ctx);
        }
        for (auto& pkg : compilation.getPackages()) {
            ctx.checkpoint("during hierarchy package enumeration");
            hier::handlePackage(result, *pkg, sourceManager);
        }
        return result;
    }

    if (auto* sym = lookupHierSymbol(compilation, hierPath)) {
        if (isHierarchicalScope(*sym)) {
            return getChildrenForScopeSymbol(*sym, sourceManager, ctx);
        }
        ERROR("Unknown symbol kind for getScope: {}", toString(sym->kind));
        return std::nullopt;
    }

    ERROR("Failed to find symbol at path {}", hierPath);
    return std::nullopt;
}

std::optional<lsp::ShowDocumentParams> makeShowDocumentParams(const SourceRange& range,
                                                              const SourceManager& sm) {
    if (range == SourceRange::NoLocation || !range.start().valid()) {
        return std::nullopt;
    }

    auto location = toLocation(range, sm);
    if (!location.uri.getPath().empty()) {
        return lsp::ShowDocumentParams{.uri = location.uri,
                                       .takeFocus = true,
                                       .selection = location.range};
    }

    // No direct URI (synthesized buffer): fall back to the original/expansion location.
    auto originalRange = sm.getFullyOriginalRange(range);
    if (originalRange == SourceRange::NoLocation || !originalRange.start().valid()) {
        return std::nullopt;
    }
    auto fullPath = sm.getFullPath(originalRange.start().buffer());
    if (fullPath.empty()) {
        return std::nullopt;
    }
    return lsp::ShowDocumentParams{.uri = URI::fromFile(fullPath),
                                   .takeFocus = true,
                                   .selection = toRange(originalRange, sm)};
}

std::optional<lsp::ShowDocumentParams> makeShowDocumentParams(const SourceLocation& loc,
                                                              size_t length,
                                                              const SourceManager& sm) {
    if (!loc.valid()) {
        return std::nullopt;
    }
    return makeShowDocumentParams(SourceRange(loc, loc + length), sm);
}

} // namespace

// Resolve through the owning document so edits use current locations without rebuilding others.
const slang::ast::Symbol* ServerCompilation::toShallowSymbol(const slang::ast::Symbol& symbol,
                                                             const lsp::RequestContext& ctx) const {
    using slang::ast::SymbolKind;

    // A bare module definition (callers pass inst->getDefinition()) has no place in the instance
    // hierarchy to climb; look it up directly by name.
    if (symbol.kind == SymbolKind::Definition) {
        const auto& index = moduleDocIndex(ctx);
        auto docIt = index.find(std::string(symbol.name));
        if (docIt != index.end()) {
            auto& shallowComp = *docIt->second->getAnalysis(ctx)->getCompilation();
            if (auto* result = lookupHierSymbol(shallowComp, symbol.name)) {
                return result;
            }
        }
        WARN("toShallowSymbol: could not resolve definition {}", symbol.name);
        return nullptr;
    }

    // slang's hierarchical path already has correct generate/array indices and separators, e.g.
    // "cpu_testbench.dut.gen_alu_array[1].gen_alu_inst". We re-root it at an enclosing module by
    // replacing the prefix up to that module's instance with the module name, then resolve against
    // that module's shallow compilation. We climb module-by-module (innermost first) and stop at
    // the shallowest enclosing module that is actually a top instance of its file's shallow comp.
    // Climbing is needed because a non-top module (e.g. two modules in one file where one
    // instantiates the other) can't be a lookup root on its own.
    auto fullPath = symbol.getHierarchicalPath();
    for (auto* body = enclosingInstanceBody(symbol); body;
         body = enclosingInstanceBody(*body->parentInstance)) {
        ctx.checkpoint("during shallow hierarchy owner lookup");
        auto moduleName = std::string(body->getDefinition().name);
        const auto& index = moduleDocIndex(ctx);
        auto docIt = index.find(moduleName);
        if (docIt == index.end()) {
            continue;
        }

        // Re-root: drop everything up to and including the enclosing instance's path, and prefix
        // the module name. The instance's path is a prefix of the symbol's full path.
        auto instPath = body->parentInstance->getHierarchicalPath();
        std::string_view rel = fullPath;
        if (!rel.starts_with(instPath)) {
            continue;
        }
        rel.remove_prefix(instPath.size());
        auto path = fmt::format("{}{}", moduleName, rel);

        auto& shallowComp = *docIt->second->getAnalysis(ctx)->getCompilation();
        if (auto* result = lookupHierSymbol(shallowComp, path)) {
            return result;
        }
    }

    WARN("toShallowSymbol: could not resolve {} in any shallow top", fullPath);
    return nullptr;
}

ServerCompilation::ServerCompilation(std::vector<std::shared_ptr<SlangDoc>> documents, Bag options,
                                     SourceManager& sourceManager, lsp::LspClient& client,
                                     std::optional<std::string> top,
                                     const ServerCompilation* previous,
                                     const lsp::RequestContext& ctx, bool disposableRoot,
                                     std::shared_ptr<const void> sourceOwner, bool deferInitialModel,
                                     std::shared_ptr<ast::Compilation> initialNativePlan) :
    m_sourceOwner(std::move(sourceOwner)), m_options(std::move(options)),
    m_initialNativePlan(std::move(initialNativePlan)),
    m_disposableRoot(disposableRoot), m_top(std::move(top)), m_sourceManager(sourceManager),
    m_client(client) {

    invalidateDocuments(documents);

    if (m_top) {
        m_options.insertOrGet<slang::ast::CompilationOptions>().topModules = {*m_top};
    }
    if (previous) {
        // Copy value-only paths, never symbols from the retiring compilation.
        // Parent selections precede nested selections; disappeared paths decline
        // locally while still-valid module / generate choices remain selected.
        auto& paths = m_initialSelectionPaths;
        for (const auto& [_, selected] : previous->m_activeInstancesByModule)
            paths.push_back(selected.instPath);
        for (const auto& [_, selected] : previous->m_activeGenerateScopesByArray)
            paths.push_back(selected);
        std::sort(paths.begin(), paths.end(), [](const auto& a, const auto& b) {
            auto da = std::count(a.begin(), a.end(), '.');
            auto db = std::count(b.begin(), b.end(), '.');
            return da != db ? da < db : a < b;
        });
        paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    }
    // A staged replacement owns only current input and value DTOs until commit.
    m_dirty = true;
    if (!deferInitialModel)
        refresh(ctx);
}

void ServerCompilation::collectModuleDocTrees(
    const lsp::RequestContext& ctx, std::vector<std::shared_ptr<syntax::SyntaxTree>>& trees,
    std::span<const std::shared_ptr<syntax::SyntaxTree>> discovered) {
    for (const auto& doc : m_documents) {
        ctx.checkpoint("during full-model module indexing");
        ctx.checkpoint("during full-model syntax discovery");
        trees.push_back(discovered.empty() ? doc->getSyntaxTree(ctx) : discovered[trees.size()]);
    }
}

ServerCompilation::ModuleDocIndex ServerCompilation::buildModuleDocIndex(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees, const lsp::RequestContext& ctx) const {
    SLANG_ASSERT(trees.size() >= m_documents.size());
    ModuleDocIndex modules;
    auto tree = trees.begin();
    for (const auto& doc : m_documents) {
        ctx.throwIfCancelled("during shallow hierarchy owner indexing");
        const auto& input = *tree++;
        if (input)
            input->getMetadata().visitDeclaredSymbols(
                [&](std::string_view name) { modules.try_emplace(std::string(name), doc); });
    }
    return modules;
}

const ServerCompilation::ModuleDocIndex& ServerCompilation::moduleDocIndex(
    const lsp::RequestContext& ctx) const {
    if (!m_moduleToDoc) {
        ctx.checkpoint("before shallow hierarchy owner indexing");
        if (m_dirty)
            throw lsp::RequestFailed("Design changed while indexing module documents");
        auto index = buildModuleDocIndex(m_analysis->compilation.getSyntaxTrees(), ctx);
        ctx.throwIfCancelled("before shallow hierarchy owner index publication");
        m_moduleToDoc.emplace(std::move(index));
    }
    return *m_moduleToDoc;
}

void ServerCompilation::refresh(const lsp::RequestContext& ctx) {
    refreshImpl(ctx, false);
}

std::vector<std::string> ServerCompilation::lastModelSharedRoots() const {
    // A published root can bind bodies lazily. Its imports may grow after the
    // last publication, especially when queries postpone hierarchy indexing.
    if (hasCurrentModel())
        return m_analysis->compilation.getImportedInstanceBodyPaths();
    return m_lastModelSharedRoots;
}

bool ServerCompilation::releaseUnsharedAnalysisCaches() {
    if (m_refreshing || !m_analysis || m_analysis.use_count() != 1)
        return false;
    return m_analysis->releaseRecomputableCaches();
}

bool ServerCompilation::releaseUnsharedModel() {
    if (m_refreshing || !m_analysis || m_analysis.use_count() != 1)
        return false;
    // Build the complete replacement hints before changing the live model.
    // Resolve names exactly as getPreferredSymbolPath does, including definition
    // precedence over a package with the same name and nested-definition lookup.
    std::unordered_map<std::string, std::string> paths;
    auto& compilation = m_analysis->compilation;
    auto& root = compilation.getRoot();
    auto remember = [&](std::string_view name) {
        if (paths.contains(std::string(name)))
            return;
        SourceLocation location;
        if (auto def = compilation.tryGetDefinition(name, root); def.definition)
            location = def.definition->location;
        if (auto path = m_sourceManager.getFullPath(
                m_sourceManager.getFullyOriginalLoc(location).buffer());
            !path.empty()) {
            paths.emplace(name, path.string());
            return;
        }
        if (auto package = compilation.getPackage(name)) {
            if (auto syntax = package->getSyntax()) {
                auto path = m_sourceManager.getFullPath(
                    m_sourceManager.getFullyOriginalLoc(syntax->sourceRange().start()).buffer());
                if (!path.empty())
                    paths.emplace(name, path.string());
            }
        }
    };
    for (auto definition : compilation.getDefinitions())
        remember(definition->name);
    for (auto package : compilation.getPackages())
        remember(package->name);
    m_releasedSymbolPaths.swap(paths);
    m_dirty = true;
    m_hierarchySearchItems.clear();
    m_hierarchySearchIndexed = false;
    m_analysis.reset();
    m_localDiagnosticsSinceFullModel = false;
    return true;
}

void ServerCompilation::prepareUnpublishedDiagnostics(const lsp::RequestContext& ctx,
                                                      bool projectInitialHierarchy) {
    if (projectInitialHierarchy) {
        SLANG_ASSERT(m_dirty && !m_analysis);
        refreshImpl(ctx, true, {}, false, true);
        return;
    }
    ensureCurrent(ctx);
    m_analysis->prepareDisposableDiagnostics(ctx);
    auto roots = m_analysis->compilation.getImportedInstanceBodyPaths();
    ctx.checkpoint("before recording prepared model shared roots");
    m_lastModelSharedRoots.swap(roots);
}

void ServerCompilation::prepareDiagnostics(
    const lsp::RequestContext& ctx,
    std::span<const std::shared_ptr<syntax::SyntaxTree>> discovered,
    bool inheritedSyntaxSynchronized) {
    ctx.throwIfCancelled("before current full-design diagnostics");
    // Discovery may read replacement inputs before a document notification
    // marks the root dirty. Compare before reusing either stage of analysis.
    if (!m_dirty && !discovered.empty() && !m_analysis->matchesInputSyntax(discovered))
        invalidate();
    if (!m_dirty && m_analysis->diagnosticsReady())
        return;
    if (m_dirty || m_analysis.use_count() != 1) {
        refreshImpl(ctx, true, discovered, inheritedSyntaxSynchronized);
        return;
    }
    // A fresh model with no retained view can itself be the disposable candidate.
    // In particular, a retired driver's new root need not coexist with another
    // identical root just to prepare its first diagnostics. All externally held
    // views still use the transactional replacement path above.
    ctx.checkpoint("before unshared full-model diagnostics");
    UvmPhaseTrace phases;
    m_dirty = true;
    const bool refreshing = std::exchange(m_refreshing, true);
    auto restore = ScopeGuard([&] {
        m_refreshing = refreshing;
        if (m_dirty)
            phases.mark("model-unshared-cancelled");
    });
    m_analysis->prepareDisposableDiagnostics(ctx);
    auto roots = m_analysis->compilation.getImportedInstanceBodyPaths();
    ctx.checkpoint("before reused full-model publication");
    m_lastModelSharedRoots.swap(roots);
    m_dirty = false;
    phases.mark("model-unshared-diagnostics");
    // A cancelled candidate remains dirty and cannot be used as a diagnostic
    // baseline. Keep only its structural path hints until the next fresh rebuild;
    // never resume a partially interrupted semantic traversal.
}

ServerCompilation::CurrentSyntaxInputs ServerCompilation::getCurrentSyntaxTrees(
    const lsp::RequestContext& ctx,
    std::span<const std::shared_ptr<SlangDoc>> refreshedUnits) {
    const auto refreshing = std::exchange(m_refreshing, true);
    auto restore = ScopeGuard([&] { m_refreshing = refreshing; });
    // Either the caller just refreshed these exact units, or synchronization
    // checked the full inherited preprocessing graph. Validate the cached
    // buffers without repeating SourceLoader admission for every unit.
    if (!refreshedUnits.empty() && matchesDocuments(refreshedUnits))
        if (auto trees = collectCurrentNativeSyntax(ctx); !trees.empty())
            return {std::move(trees), true};
    if (auto synchronized = synchronizeNativeCompilationUnits(ctx))
        if (auto trees = collectCurrentNativeSyntax(ctx, *synchronized); !trees.empty())
            return {std::move(trees), true};
    std::vector<std::shared_ptr<syntax::SyntaxTree>> trees;
    trees.reserve(m_documents.size());
    for (const auto& doc : m_documents) {
        ctx.checkpoint("during full-design syntax discovery");
        trees.push_back(doc->getSyntaxTree(ctx));
    }
    return {std::move(trees)};
}

void ServerCompilation::refreshImpl(
    const lsp::RequestContext& ctx, bool completeDiagnostics,
    std::span<const std::shared_ptr<syntax::SyntaxTree>> discovered,
    bool inheritedSyntaxSynchronized, bool projectInitialHierarchy, InstanceIndexMode indexMode) {
    // A dirty model with no borrowers cannot answer current queries. Preserve
    // its value-only source hints, then retire it before allocating a replacement.
    // Retained query / diagnostic contexts keep the transactional overlap path.
    std::optional<slang::BumpAllocator::SegmentReuse> retiredStorage;
    std::optional<slang::ast::RetiredScopeNameStorage> retiredScopeNames;
    bool retiredAfterLocalDiagnostics = false;
    bool retiredForFollowup = false;
    auto reportReuse = ScopeGuard([&] {
        if (retiredScopeNames && retiredScopeNames->reusedStorage())
            UvmPhaseTrace().mark("retired-scope-name-storage-reused");
        if (retiredStorage && retiredStorage->reusedStorage())
            UvmPhaseTrace().mark(retiredForFollowup ? "retired-model-followup-segments-reused"
                                                  : "retired-model-segments-reused");
    });
    if (m_dirty && m_disposableRoot) {
        ctx.throwIfCancelled("before obsolete full-model retirement");
        // A complete model after local publication can leave the next rebuild
        // with cold pages as well. Transfer vacant segments to that immediate
        // successor once, and release any unused segments when the rebuild ends.
        const auto hadLocalDiagnostics = std::exchange(m_localDiagnosticsSinceFullModel, false);
        if (completeDiagnostics && ctx.method() == "background/diagnostics" &&
            m_analysis && m_analysis.use_count() == 1) {
            retiredAfterLocalDiagnostics = hadLocalDiagnostics;
            retiredForFollowup = !hadLocalDiagnostics && m_analysis->m_canReuseRetiredSegmentsOnce;
            if (retiredAfterLocalDiagnostics || retiredForFollowup)
                retiredStorage.emplace();
            if (retiredAfterLocalDiagnostics)
                retiredScopeNames.emplace(m_analysis->compilation);
        }
        releaseUnsharedModel();
        if (retiredStorage)
            retiredStorage->beginReplacement();
        if (retiredScopeNames)
            retiredScopeNames->beginReplacement();
    }
    m_dirty = true;
    m_refreshing = true;
    auto guard = ScopeGuard([&] { m_refreshing = false; });
    // Every compiler pointer and index is private until the model is complete.
    // Existing ActiveDesignContext consumers continue owning the old analysis.
    // Configured native units cannot adopt a legacy exploration owner during
    // syntax lookup. Index and bind the same completed unit trees.
    std::vector<std::shared_ptr<syntax::SyntaxTree>> indexedTrees;
    const auto currentTrees = [&](std::span<const std::shared_ptr<syntax::SyntaxTree>> trees,
                                  bool requireNativeUnits = false) {
        if (trees.size() != m_documents.size())
            return false;
        auto tree = trees.begin();
        return std::ranges::all_of(m_documents, [&](const auto& doc) {
            const auto& input = *tree++;
            return (!requireNativeUnits || doc->isNativeCompilationUnit()) &&
                   doc->getCachedSyntaxTree() == input && hasValidBuffers(m_sourceManager, input);
        });
    };
    // Hierarchy and diagnostic routing can hand off the graph they already
    // synchronized. If any unit or buffer changed, authenticate it anew.
    const bool reusedSynchronization =
        inheritedSyntaxSynchronized && !discovered.empty() && currentTrees(discovered, true);
    const auto synchronized = reusedSynchronization ? std::optional{true}
                                                     : synchronizeNativeCompilationUnits(ctx);
    const bool nativeInputs = !m_documents.empty() &&
                              std::ranges::all_of(m_documents, [](const auto& doc) {
                                  return doc->isNativeCompilationUnit();
                              });
    indexedTrees.reserve(m_documents.size());
    if (!nativeInputs ||
        (!discovered.empty() && !reusedSynchronization && !currentTrees(discovered)))
        discovered = {};
    std::vector<std::shared_ptr<syntax::SyntaxTree>> synchronizedTrees;
    if (discovered.empty() && synchronized && nativeInputs) {
        // Synchronization already checked the full inherited preprocessing
        // graph. Going through each document would repeat that admission check.
        synchronizedTrees = collectCurrentNativeSyntax(ctx, *synchronized);
        discovered = synchronizedTrees;
    }
    // Indexing supplied trees only reads syntax. Without a checkpoint callback
    // it cannot change the documents or invalidate the preceding input check.
    const bool validatedThroughIndexing = !discovered.empty() && !ctx.hasCheckpointObserver();
    UvmPhaseTrace syntaxPhases;
    collectModuleDocTrees(ctx, indexedTrees, discovered);
    bool currentIndexedTrees = validatedThroughIndexing || currentTrees(indexedTrees);
    if (!currentIndexedTrees && !discovered.empty()) {
        // A checkpoint changed the supplied input. Rebuild the module index
        // from the same refreshed syntax that will be bound.
        indexedTrees.clear();
        collectModuleDocTrees(ctx, indexedTrees, {});
        currentIndexedTrees = currentTrees(indexedTrees);
        if (!currentIndexedTrees)
            throw lsp::RequestFailed("Configured syntax changed during full-model indexing");
    }
    if (currentIndexedTrees)
        syntaxPhases.mark("model-syntax-discovery");
    std::optional<ModuleDocIndex> modules;
    // Legacy include discovery can return a different final input on another
    // lookup. Preserve ownership from the original discovery pass in that case.
    if (!currentIndexedTrees)
        modules.emplace(buildModuleDocIndex(indexedTrees, ctx));
    const bool deferIndex = indexMode == InstanceIndexMode::OnDemand && !completeDiagnostics &&
        m_disposableRoot && !m_activeInstancesByModule.empty() && m_initialSelectionPaths.empty() &&
        m_options.getOrDefault<ast::CompilationOptions>().errorLimit == 0;
    const bool postponeInstanceIndex = completeDiagnostics &&
        (projectInitialHierarchy ||
         (m_disposableRoot && ctx.method() == "background/diagnostics")) &&
        m_options.getOrDefault<ast::CompilationOptions>().errorLimit == 0;
    auto nativePlan = std::exchange(m_initialNativePlan, {});
    if (nativePlan && (!nativeInputs || !currentIndexedTrees ||
                       nativePlan->getSourceManager() != &m_sourceManager ||
                       nativePlan->getSourceOwnerLease() != m_sourceOwner ||
                       nativePlan->getOptions() != m_options.getOrDefault<ast::CompilationOptions>() ||
                       m_options.get<TrustedUvmImport>() || m_options.get<ScopeBodyImport>() ||
                       !std::ranges::equal(indexedTrees, nativePlan->getSyntaxTrees()))) {
        nativePlan.reset();
    }
    if (!currentIndexedTrees) {
        indexedTrees.clear();
        for (const auto& doc : m_documents) {
            ctx.checkpoint("during full-model syntax discovery");
            indexedTrees.push_back(doc->getSyntaxTree(ctx));
        }
        syntaxPhases.mark("model-syntax-discovery");
    }
    auto analysis = std::make_shared<ServerCompilationAnalysis>(
        m_options, std::move(indexedTrees), m_sourceManager, ctx, m_disposableRoot,
        m_sourceOwner, postponeInstanceIndex || deferIndex, std::move(nativePlan));
    analysis->m_instanceIndexDeferred = deferIndex;
    if (completeDiagnostics)
        analysis->prepareDisposableDiagnostics(ctx);
    std::optional<InstanceSelections> projectedSelection;
    if (postponeInstanceIndex) {
        if (!analysis->compilation.hasFatalErrors()) {
            auto projected = std::make_unique<ProjectedInstanceHierarchy>(analysis->compilation);
            if (projected->build(ctx)) {
                projectedSelection = projectActiveInstances(
                    analysis->compilation, *projected, m_activeInstancesByModule, m_sourceManager,
                    ctx);
                if (projectedSelection) {
                    analysis->m_projectedInstances = std::move(projected);
                    UvmPhaseTrace().mark("model-projected-instance-index");
                }
            }
        }
        if (!projectedSelection)
            analysis->buildInstanceIndex(ctx, m_disposableRoot);
    }
    auto activeInstances = deferIndex ? m_activeInstancesByModule
                         : projectedSelection ? std::move(*projectedSelection)
                                              : syncActiveInstances(analysis->instances, ctx);
    auto activeGenerate = m_activeGenerateScopesByArray;
    for (const auto& path : m_initialSelectionPaths) {
        ctx.checkpoint("during full-model selection restoration");
        // Selection writes only affected keys. Keep those writes private
        // until the path resolves instead of cloning all accumulated selections.
        decltype(activeGenerate) nextGenerate;
        decltype(activeInstances) nextInstances;
        if (prepareActiveInstanceSelection(analysis->compilation, m_sourceManager, path,
                                           nextGenerate, nextInstances, ctx)) {
            ctx.checkpoint("before active instance selection commit");
            for (auto& [array, selected] : nextGenerate)
                activeGenerate.insert_or_assign(array, std::move(selected));
            for (auto& [module, selected] : nextInstances)
                activeInstances.insert_or_assign(module, std::move(selected));
        }
    }
    std::vector<FrozenInstanceCache::Selection> frozenSelections;
    if (m_frozenInstances)
        frozenSelections = m_frozenInstances->prepareSelections(analysis->compilation, ctx);
    auto sharedRoots = analysis->compilation.getImportedInstanceBodyPaths();
    auto libraryImport = analysis->libraryImportStatus();
    ctx.checkpoint("before full-model publication");
    analysis->m_canReuseRetiredSegmentsOnce =
        retiredAfterLocalDiagnostics && retiredStorage->reusedStorage();
    m_moduleToDoc.swap(modules);
    m_analysis.swap(analysis);
    if (deferIndex)
        UvmPhaseTrace().mark("query-instance-index-deferred");
    m_lastModelSharedRoots.swap(sharedRoots);
    std::swap(m_lastModelLibraryImport, libraryImport);
    m_releasedSymbolPaths.clear();
    m_activeInstancesByModule.swap(activeInstances);
    m_activeGenerateScopesByArray.swap(activeGenerate);
    m_initialSelectionPaths.clear();
    if (m_frozenInstances)
        m_frozenInstances->commitSelections(std::move(frozenSelections));
    m_hierarchySearchItems.clear();
    m_hierarchySearchIndexed = false;
    m_dirty = false;
    // Once committed, finish the dependent configuration obligation without cancellation.
    if (m_frozenInstances && m_frozenModulesChanged)
        m_frozenModulesChanged(m_frozenInstances->modules());
}

void ServerCompilation::configureFrozenInstances(
    std::vector<std::string> paths, size_t budgetBytes, FrozenInstanceCache::Witness witness,
    std::function<void(const std::vector<std::string>&)> changed,
    FrozenInstanceCache::Witness requestWitness, const lsp::RequestContext& ctx) {
    const bool deferred = m_dirty && !m_analysis;
    if (!deferred)
        ensureCurrent(ctx);
    auto candidate = std::make_unique<FrozenInstanceCache>(std::move(paths), budgetBytes,
                                                           m_sourceManager, std::move(witness),
                                                           std::move(requestWitness));
    if (!deferred)
        candidate->resolveSelections(m_analysis->compilation, ctx);
    ctx.checkpoint("before frozen instance configuration publication");
    m_frozenInstances = std::move(candidate);
    m_frozenModulesChanged = std::move(changed);
    if (!deferred && m_frozenModulesChanged)
        m_frozenModulesChanged(m_frozenInstances->modules());
}

void ServerCompilation::clearFrozenInstances(std::string reason) {
    if (m_frozenInstances)
        m_frozenInstances->clear(std::move(reason));
}

std::optional<FrozenInstanceCache::Certificate> ServerCompilation::certifyFrozenInstance(
    const std::string& path, const lsp::RequestContext& ctx,
    std::vector<std::shared_ptr<syntax::SyntaxTree>>& discovered,
    bool& inheritedSyntaxSynchronized) {
    if (!m_frozenInstances || !m_frozenInstances->selected(path))
        return {};
    if (auto synchronized = synchronizeNativeCompilationUnits(ctx)) {
        discovered = collectCurrentNativeSyntax(ctx, *synchronized);
        if (!discovered.empty()) {
            inheritedSyntaxSynchronized = true;
            // A validated graph is collected without callbacks. Otherwise a
            // discovery callback could invalidate an earlier unit's buffers.
            const bool buffersValidated = *synchronized || !ctx.hasCheckpointObserver();
            return m_frozenInstances->certifyImpl(discovered, ctx, true, buffersValidated);
        }
    }
    // Keep the same ordered trees available to the native model if admission
    // declines. The model verifies the identities and buffers before binding.
    discovered.reserve(m_documents.size());
    bool syntaxUnchanged = true;
    for (const auto& document : m_documents) {
        const auto previous = document->getCachedSyntaxTree();
        auto tree = document->getSyntaxTree(ctx);
        syntaxUnchanged &= document->isNativeCompilationUnit() && previous == tree;
        discovered.push_back(std::move(tree));
    }
    return m_frozenInstances->certify(discovered, ctx, syntaxUnchanged);
}

bool ServerCompilation::matchesCurrentInputSyntax(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees) const {
    return hasCurrentModel() && m_analysis->matchesInputSyntax(trees);
}

bool ServerCompilation::matchesDocuments(
    std::span<const std::shared_ptr<SlangDoc>> documents) const {
    return std::ranges::equal(documents, m_documents);
}

std::optional<bool> ServerCompilation::synchronizeNativeCompilationUnits(
    const lsp::RequestContext& ctx) {
    if (m_documents.empty())
        return std::nullopt;
    bool cachedTreesValidated = false;
    auto units =
        m_documents.front()->getNativeDesignCompilationUnits(ctx, cachedTreesValidated);
    if (!units)
        return std::nullopt;
    if (!matchesDocuments(*units))
        invalidateDocuments(*units);
    return cachedTreesValidated;
}

std::vector<std::shared_ptr<syntax::SyntaxTree>> ServerCompilation::collectCurrentNativeSyntax(
    const lsp::RequestContext& ctx, bool cachedTreesValidated) const {
    std::vector<std::shared_ptr<syntax::SyntaxTree>> trees;
    trees.reserve(m_documents.size());
    for (const auto& doc : m_documents) {
        // Do not run a callback between admission and collecting its exact trees.
        if (cachedTreesValidated)
            ctx.throwIfCancelled("during validated full-design syntax collection");
        else
            ctx.checkpoint("during full-design syntax discovery");
        auto tree = doc->getCachedSyntaxTree();
        if (!doc->isNativeCompilationUnit() || !tree ||
            (!cachedTreesValidated && !hasValidBuffers(m_sourceManager, tree)))
            return {};
        trees.push_back(std::move(tree));
    }
    return trees;
}

void ServerCompilation::ensureCurrent(
    const lsp::RequestContext& ctx,
    std::span<const std::shared_ptr<syntax::SyntaxTree>> discovered,
    bool inheritedSyntaxSynchronized, InstanceIndexMode indexMode) const {
    ctx.throwIfCancelled("before current full-model lookup");
    // Syntax discovery during a rebuild can consult the previous symbol paths;
    // it must not recursively rebuild the same compilation.
    if (m_refreshing)
        return;
    auto& self = *const_cast<ServerCompilation*>(this);
    // A hierarchy request can discover a source replacement before an editor
    // notification marks the old model dirty.
    if (!m_dirty && !discovered.empty() && !m_analysis->matchesInputSyntax(discovered))
        self.invalidate();
    if (m_dirty)
        self.refreshImpl(ctx, false, discovered, inheritedSyntaxSynchronized, false, indexMode);
}

void ServerCompilation::refreshDocuments(const std::vector<std::shared_ptr<SlangDoc>>& documents,
                                         const lsp::RequestContext& ctx) {
    invalidateDocuments(documents);
    refresh(ctx);
}

void ServerCompilation::invalidateDocuments(
    const std::vector<std::shared_ptr<SlangDoc>>& documents) {
    m_dirty = true;
    std::vector<std::shared_ptr<SlangDoc>> ordered;
    std::unordered_map<std::string, size_t> indices;
    ordered.reserve(documents.size());
    indices.reserve(documents.size());
    for (const auto& document : documents) {
        if (indices.emplace(document->getPath(), ordered.size()).second)
            ordered.push_back(document);
    }
    m_documents = std::move(ordered);
    m_documentIndices = std::move(indices);
}

bool ServerCompilation::containsCurrentSource(const std::filesystem::path& path) const {
    if (m_dirty)
        return false;
    const auto buffers = m_analysis->inputSourceBuffers();
    // A changed sibling can invalidate diagnostics for an unchanged target.
    if (!m_sourceManager.areLatestSourceBuffers(buffers))
        return false;
    bool found = false;
    for (auto buffer : buffers) {
        if (!buffer.valid())
            return false;
        if (!found)
            found = m_sourceManager.getFullPath(buffer) == path;
    }
    return found;
}

bool ServerCompilation::containsCurrentSource(const std::filesystem::path& path,
                                              DiagnosticSourceCoverage& coverage,
                                              const lsp::RequestContext& ctx) const {
    if (!hasCurrentModel()) {
        coverage.owner.reset();
        return false;
    }
    auto sourceEntries = m_sourceManager.getSourceLocationEntryCount();
    if (coverage.owner.lock() != m_analysis || coverage.sourceEntries != sourceEntries) {
        coverage.owner.reset();
        coverage.paths.clear();
        ctx.checkpoint("before full-design source coverage");
        if (!hasCurrentModel())
            return false;
        sourceEntries = m_sourceManager.getSourceLocationEntryCount();
        // The model pins its file data. Replacing or reloading editor input
        // appends a new source entry in the serialized source manager. A
        // different model or an appended entry requires a fresh complete scan.
        const auto buffers = m_analysis->inputSourceBuffers();
        const bool complete = m_sourceManager.areLatestSourceBuffers(buffers) &&
                              std::ranges::all_of(buffers, &BufferID::valid);
        // An outdated model covers no document. Reuse that result for the
        // remaining targets in this pass rather than rescanning stale inputs.
        if (complete) {
            for (auto buffer : buffers)
                coverage.paths.insert(m_sourceManager.getFullPath(buffer));
        }
        coverage.owner = m_analysis;
        coverage.sourceEntries = sourceEntries;
    }
    return coverage.paths.contains(path);
}

std::vector<hier::InstanceSet> ServerCompilation::getScopesByModule(
    const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    return renderScopesByModule(ctx);
}

std::optional<std::vector<hier::InstanceSet>> ServerCompilation::getRetainedScopesByModule(
    const ast::Compilation& owner, const lsp::RequestContext& ctx) const {
    if (m_refreshing || !m_analysis || &m_analysis->compilation != &owner ||
        (m_dirty && m_analysis->m_instanceIndexDeferred))
        return std::nullopt;
    return renderScopesByModule(ctx);
}

std::vector<hier::InstanceSet> ServerCompilation::renderScopesByModule(
    const lsp::RequestContext& ctx) const {
    if (m_analysis->m_instanceIndexDeferred)
        ensurePhysicalInstanceIndex(ctx);
    std::vector<hier::InstanceSet> result;
    if (const auto& projected = m_analysis->m_projectedInstances; projected &&
        m_analysis->instances.empty()) {
        result.reserve(projected->modules().size());
        for (const auto& [name, entry] : projected->modules()) {
            ctx.checkpoint("during hierarchy module listing");
            result.push_back({
                .declName = std::string(name),
                .declLoc = toLocation(entry.definition->getSyntax()->sourceRange(), m_sourceManager),
                .instCount = entry.count,
                .inst = getActiveInstanceSelection(name),
            });
        }
        return result;
    }
    for (const auto& [_name, instances] : m_analysis->instances.moduleToInstances) {
        ctx.checkpoint("during hierarchy module listing");
        if (instances.size() == 0) {
            continue;
        }

        auto& definition = instances[0]->getDefinition();
        auto instSet = hier::InstanceSet{
            .declName = std::string(definition.name),
            .declLoc = toLocation(definition.getSyntax()->sourceRange(), m_sourceManager),
            .instCount = instances.size(),
        };
        if (auto activeInstance = getActiveInstanceSelection(instSet.declName)) {
            instSet.inst = std::move(*activeInstance);
        }
        result.push_back(instSet);
    }
    return result;
}

const std::vector<const slang::ast::InstanceSymbol*>& ServerCompilation::getInstancesOfModule(
    const std::string& moduleName, const lsp::RequestContext& ctx) const {
    ensureCurrent(ctx);
    ensurePhysicalInstanceIndex(ctx);
    static const std::vector<const slang::ast::InstanceSymbol*> empty;
    auto it = m_analysis->instances.moduleToInstances.find(moduleName);
    if (it == m_analysis->instances.moduleToInstances.end()) {
        return empty;
    }
    return it->second;
}

void ServerCompilation::ensurePhysicalInstanceIndex(const lsp::RequestContext& ctx) const {
    if (m_analysis->m_instanceIndexDeferred) {
        const auto owner = m_analysis;
        InstanceIndexer index;
        index.reset(&owner->compilation.getRoot(), [&] {
            ctx.checkpoint("during full-model instance indexing");
        }, true);
        auto selections = syncActiveInstances(index, ctx);
        ctx.checkpoint("before publishing deferred instance index");
        if (m_dirty || m_analysis != owner)
            throw lsp::RequestCancelled("instance index no longer belongs to the current design");
        owner->instances = std::move(index);
        m_activeInstancesByModule.swap(selections);
        owner->m_instanceIndexDeferred = false;
        UvmPhaseTrace().mark("query-instance-index-materialized");
    }
    if (m_analysis->m_projectedInstances && m_analysis->instances.empty()) {
        m_analysis->buildInstanceIndex(ctx, m_disposableRoot);
        m_analysis->m_projectedInstances.reset();
    }
}

std::optional<std::vector<hier::QualifiedInstance>> ServerCompilation::getProjectedModuleInstances(
    std::string_view moduleName, const lsp::RequestContext& ctx) const {
    // An engaged empty result means the module is absent from this index.
    ensureCurrent(ctx);
    const auto& projected = m_analysis->m_projectedInstances;
    if (!projected || !m_analysis->instances.empty())
        return std::nullopt;
    auto entry = projected->modules().find(moduleName);
    if (entry == projected->modules().end())
        return std::vector<hier::QualifiedInstance>{};
    if (entry->second.count == 1) {
        if (const auto* instance =
                lookupIndexedInstance(m_analysis->compilation, moduleName,
                                      entry->second.preferredPath))
            return std::vector{hier::toQualifiedInstance(*instance, m_sourceManager)};
    }
    auto occurrences = projected->collect(moduleName, ctx);
    if (!occurrences)
        return std::nullopt;
    std::vector<hier::QualifiedInstance> result;
    result.reserve(occurrences->size());
    for (auto& occurrence : *occurrences) {
        ctx.checkpoint("during projected module instance listing");
        const auto& representative = *occurrence.representative;
        const auto* syntax = representative.getSyntax();
        result.push_back({
            .instPath = std::move(occurrence.path),
            .instLoc = toLocation(syntax ? syntax->sourceRange()
                                         : representative.getDefinition().getSyntax()->sourceRange(),
                                  m_sourceManager),
        });
    }
    return result;
}

std::optional<hier::QualifiedInstance> ServerCompilation::getActiveInstanceSelection(
    std::string_view moduleName) const {
    auto activeIt = m_activeInstancesByModule.find(std::string(moduleName));
    if (activeIt == m_activeInstancesByModule.end()) {
        return std::nullopt;
    }
    return activeIt->second;
}

ServerCompilation::ModuleInstancePaths ServerCompilation::getModuleInstancePaths(
    const std::string& moduleName, const lsp::RequestContext& ctx) const {
    ensureCurrent(ctx);
    ModuleInstancePaths view;
    if (const auto& projected = m_analysis->m_projectedInstances; projected &&
        m_analysis->instances.empty()) {
        auto entry = projected->modules().find(moduleName);
        if (entry == projected->modules().end())
            return view;
        auto& compilation = m_analysis->compilation;
        if (entry->second.count == 1) {
            const auto& path = entry->second.preferredPath;
            if (auto* active = lookupIndexedInstance(compilation, moduleName, path))
                return {{path}, active};
        }
        if (auto occurrences = projected->collect(moduleName, ctx)) {
            if (auto selection = getActiveInstanceSelection(moduleName))
                view.active = lookupIndexedInstance(compilation, moduleName, selection->instPath);
            if (!view.active)
                view.active =
                    lookupIndexedInstance(compilation, moduleName, entry->second.preferredPath);
            if (view.active) {
                view.paths.reserve(occurrences->size());
                for (auto& occurrence : *occurrences)
                    view.paths.push_back(std::move(occurrence.path));
                return view;
            }
        }
    }
    const auto& instances = getInstancesOfModule(moduleName, ctx);
    if (instances.empty())
        return view;
    view.active = getActiveInstanceSymbol(moduleName, ctx);
    view.paths.reserve(instances.size());
    for (const auto* instance : instances) {
        ctx.checkpoint("during module instance path listing");
        view.paths.push_back(instance->getHierarchicalPath());
    }
    return view;
}

const slang::ast::InstanceSymbol* ServerCompilation::getActiveInstanceSymbol(
    std::string_view moduleName, const lsp::RequestContext& ctx) const {
    ensureCurrent(ctx);
    if (m_analysis->m_instanceIndexDeferred) {
        if (auto selection = getActiveInstanceSelection(moduleName)) {
            if (auto* instance = lookupIndexedInstance(m_analysis->compilation, moduleName,
                                                       selection->instPath);
                instance && instance->getHierarchicalPath() == selection->instPath)
                return instance;
        }
        ensurePhysicalInstanceIndex(ctx);
    }
    if (const auto& projected = m_analysis->m_projectedInstances; projected &&
        m_analysis->instances.empty()) {
        auto entry = projected->modules().find(moduleName);
        if (entry == projected->modules().end())
            return nullptr;
        if (auto selection = getActiveInstanceSelection(moduleName)) {
            if (const auto* instance =
                    lookupIndexedInstance(m_analysis->compilation, moduleName, selection->instPath))
                return instance;
        }
        if (const auto* instance = lookupIndexedInstance(m_analysis->compilation, moduleName,
                                                         entry->second.preferredPath))
            return instance;
        ensurePhysicalInstanceIndex(ctx);
    }
    auto it = m_analysis->instances.moduleToInstances.find(moduleName);
    if (it == m_analysis->instances.moduleToInstances.end()) {
        return nullptr;
    }

    if (auto activeInstance = getActiveInstanceSelection(moduleName)) {
        for (const auto* instance : it->second) {
            if (instance->getHierarchicalPath() == activeInstance->instPath)
                return instance;
        }
    }

    if (!it->second.empty()) {
        return choosePreferredInstance(it->second, ctx);
    }

    return nullptr;
}

ActiveDesignContext ServerCompilation::createActiveDesignContext(
    std::span<const std::string_view> definitionNames, const lsp::RequestContext& ctx,
    InstanceIndexMode indexMode) const {
    UvmPhaseTrace phases;
    ensureCurrent(ctx, {}, false, indexMode);
    phases.mark("active-design-current");
    ActiveDesignContext result(m_analysis);
    for (auto name : definitionNames) {
        ctx.checkpoint("during active design projection");
        if (auto* instance = getActiveInstanceSymbol(name, ctx))
            result.bindInstance(*instance);
    }
    phases.mark("active-design-projection");
    return result;
}

std::optional<ActiveGenerateLoop> ServerCompilation::getActiveGenerateLoop(
    std::string_view moduleName, const syntax::LoopGenerateSyntax& loop,
    const lsp::RequestContext& ctx) const {
    ensureCurrent(ctx);
    auto* activeInstance = getActiveInstanceSymbol(moduleName, ctx);
    if (!activeInstance)
        return std::nullopt;

    std::vector<const ast::GenerateBlockArraySymbol*> arrays;
    collectGenerateArrays(activeInstance->body, loop, arrays);
    if (arrays.empty())
        return std::nullopt;

    auto* array = chooseGenerateArray(arrays, m_activeGenerateScopesByArray);
    if (!array || array->entries.empty())
        return std::nullopt;

    ActiveGenerateLoop result;
    result.iterationPaths.reserve(array->entries.size());
    auto selected = m_activeGenerateScopesByArray.find(array->getHierarchicalPath());
    for (auto* entry : array->entries) {
        auto path = entry->getHierarchicalPath();
        result.iterationPaths.push_back(path);
        if (selected != m_activeGenerateScopesByArray.end() && selected->second == path)
            result.activePath = path;
    }
    if (result.activePath.empty())
        result.activePath = result.iterationPaths.front();
    return result;
}

std::optional<std::string> ServerCompilation::getPreferredSymbolPath(
    std::string_view name, const lsp::RequestContext& ctx) const {
    if (m_refreshing && !m_analysis) {
        ctx.throwIfCancelled("during released model path lookup");
        auto found = m_releasedSymbolPaths.find(std::string(name));
        return found == m_releasedSymbolPaths.end() ? std::nullopt : std::optional(found->second);
    }
    ensureCurrent(ctx);
    auto& compilation = m_analysis->compilation;
    auto& root = compilation.getRoot();

    if (auto def = compilation.tryGetDefinition(name, root); def.definition) {
        auto loc = m_sourceManager.getFullyOriginalLoc(def.definition->location);
        auto fullPath = m_sourceManager.getFullPath(loc.buffer());
        if (!fullPath.empty()) {
            return fullPath.string();
        }
    }

    if (auto pkg = compilation.getPackage(name)) {
        auto syntax = pkg->getSyntax();
        if (syntax) {
            auto fullPath = m_sourceManager.getFullPath(
                m_sourceManager.getFullyOriginalLoc(syntax->sourceRange().start()).buffer());
            if (!fullPath.empty()) {
                return fullPath.string();
            }
        }
    }

    return std::nullopt;
}

bool ServerCompilation::setActiveInstance(const std::string& hierPath,
                                          const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    if (m_analysis->m_instanceIndexDeferred)
        ensurePhysicalInstanceIndex(ctx);
    auto preparedGenerate = m_activeGenerateScopesByArray;
    auto preparedInstances = m_activeInstancesByModule;
    auto commit = [&] {
        ctx.checkpoint("before active instance selection commit");
        m_activeGenerateScopesByArray.swap(preparedGenerate);
        m_activeInstancesByModule.swap(preparedInstances);
    };
    if (!prepareActiveInstanceSelection(m_analysis->compilation, m_sourceManager, hierPath,
                                         preparedGenerate, preparedInstances, ctx))
        return false;
    commit();
    return true;
}

std::optional<hier::QualifiedInstance> ServerCompilation::getActiveInstance(
    const std::string& moduleName, const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    if (m_analysis->m_instanceIndexDeferred)
        ensurePhysicalInstanceIndex(ctx);
    if (m_analysis->m_projectedInstances && m_analysis->instances.empty()) {
        if (!m_analysis->m_projectedInstances->modules().contains(moduleName))
            return std::nullopt;
        if (auto selected = getActiveInstanceSelection(moduleName))
            return selected;
        if (const auto* instance = getActiveInstanceSymbol(moduleName, ctx))
            return hier::toQualifiedInstance(*instance, m_sourceManager);
        return std::nullopt;
    }
    auto& byModule = m_analysis->instances.moduleToInstances;
    if (byModule.find(moduleName) == byModule.end()) {
        return std::nullopt;
    }
    // Prefer the stored path verbatim, even if the latest recompile dropped the
    // corresponding instance symbol; otherwise fall back to the preferred instance.
    if (auto activeInstance = getActiveInstanceSelection(moduleName)) {
        return activeInstance;
    }
    if (auto* inst = getActiveInstanceSymbol(moduleName, ctx)) {
        return hier::toQualifiedInstance(*inst, m_sourceManager);
    }
    return std::nullopt;
}

std::unordered_map<std::string, hier::QualifiedInstance> ServerCompilation::syncActiveInstances(
    const InstanceIndexer& index, const lsp::RequestContext& ctx) const {
    std::unordered_map<std::string, hier::QualifiedInstance> nextActiveInstances;
    for (const auto& [moduleName, instances] : index.moduleToInstances) {
        ctx.checkpoint("during full-model active selection");
        if (instances.empty()) {
            continue;
        }

        if (auto active = m_activeInstancesByModule.find(moduleName);
            active != m_activeInstancesByModule.end()) {
            auto stillExists = std::ranges::any_of(instances, [&](const auto* instance) {
                return instance->getHierarchicalPath() == active->second.instPath;
            });
            if (stillExists) {
                nextActiveInstances.emplace(moduleName, active->second);
                continue;
            }
        }

        if (instances.size() == 1) {
            nextActiveInstances.emplace(moduleName,
                                        hier::toQualifiedInstance(*instances[0], m_sourceManager));
        }
    }

    return nextActiveInstances;
}

std::vector<hier::HierItem_t> ServerCompilation::getScope(const std::string& hierPath,
                                                          const lsp::RequestContext& ctx) {
    std::vector<std::shared_ptr<syntax::SyntaxTree>> discovered;
    bool inheritedSyntaxSynchronized = false;
    auto certificate = certifyFrozenInstance(hierPath, ctx, discovered, inheritedSyntaxSynchronized);
    auto key = "scope:" + hierPath;
    if (certificate) {
        if (auto payload = m_frozenInstances->find(key, *certificate)) {
            auto values = rfl::json::read<std::vector<hier::HierItem_t>, rfl::NoExtraFields>(
                *payload);
            if (values)
                return std::move(*values);
            m_frozenInstances->clear("cached hierarchy values could not be decoded");
            certificate.reset();
        }
    }
    ensureCurrent(ctx, discovered, inheritedSyntaxSynchronized);
    auto scopeChildren = tryGetScopeChildren(m_analysis->compilation, m_sourceManager, hierPath,
                                             ctx);
    auto result = scopeChildren.value_or(std::vector<hier::HierItem_t>{});
    if (certificate && m_frozenInstances->selected(hierPath) &&
        m_analysis->matchesInputSyntax(discovered)) {
        auto payload = rfl::json::write(result);
        const auto decoded = rfl::json::read<decltype(result), rfl::NoExtraFields>(payload);
        if (decoded && rfl::json::write(*decoded) == payload)
            m_frozenInstances->store(std::move(key), std::move(payload), result, *certificate, ctx);
    }
    return result;
}

std::vector<hier::ScopeStep> ServerCompilation::getScopes(const std::string& hierPath,
                                                          const lsp::RequestContext& ctx) {
    std::vector<std::shared_ptr<syntax::SyntaxTree>> discovered;
    bool inheritedSyntaxSynchronized = false;
    auto certificate = certifyFrozenInstance(hierPath, ctx, discovered, inheritedSyntaxSynchronized);
    auto key = "scopes:" + hierPath;
    if (certificate) {
        if (auto payload = m_frozenInstances->find(key, *certificate)) {
            auto values = rfl::json::read<std::vector<hier::ScopeStep>, rfl::NoExtraFields>(
                *payload);
            if (values)
                return std::move(*values);
            m_frozenInstances->clear("cached hierarchy steps could not be decoded");
            certificate.reset();
        }
    }
    ensureCurrent(ctx, discovered, inheritedSyntaxSynchronized);
    std::vector<hier::ScopeStep> result;
    auto& compilation = m_analysis->compilation;

    ctx.throwIfCancelled("before resolving root hierarchy scope");
    auto rootChildren = tryGetScopeChildren(compilation, m_sourceManager, std::string_view{}, ctx);
    if (!rootChildren) {
        return result;
    }
    result.push_back({.path = "", .children = std::move(*rootChildren)});

    if (hierPath.empty()) {
        return result;
    }

    for (const auto* sym : lookupScopeChain(compilation, hierPath)) {
        ctx.throwIfCancelled("while resolving hierarchy scopes");
        result.push_back({
            .path = sym->getHierarchicalPath(),
            .children = getChildrenForScopeSymbol(*sym, m_sourceManager, ctx),
        });
    }

    if (certificate && m_frozenInstances->selected(hierPath) &&
        m_analysis->matchesInputSyntax(discovered)) {
        auto payload = rfl::json::write(result);
        const auto decoded = rfl::json::read<decltype(result), rfl::NoExtraFields>(payload);
        if (decoded && rfl::json::write(*decoded) == payload)
            m_frozenInstances->store(std::move(key), std::move(payload), {}, *certificate, ctx,
                                     result);
    }
    return result;
}

hier::HierarchySearchResult ServerCompilation::searchHierarchy(const std::string& query,
                                                               const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    constexpr size_t maxResults = 100;
    hier::HierarchySearchResult result{};

    auto& compilation = m_analysis->compilation;

    if (!m_hierarchySearchIndexed) {
        std::vector<hier::HierarchySearchItem> prepared;
        auto roots = tryGetScopeChildren(compilation, m_sourceManager, std::string_view{}, ctx);
        auto collect = [&](auto&& self, const std::vector<hier::HierItem_t>& items,
                           std::string_view parentPath, std::string_view parentLabel,
                           bool concatenateNames, std::string_view containerName) -> void {
            for (const auto& item : items) {
                ctx.checkpoint("during hierarchy search index");
                rfl::visit(
                    [&](const auto& entry) {
                        using Entry = std::decay_t<decltype(entry)>;
                        std::string path(parentPath);
                        if (!path.empty() && !concatenateNames)
                            path += '.';
                        if (!concatenateNames && parsing::LexerFacts::needsIdentifierEscape(
                                                     entry.instName,
                                                     parsing::KeywordVersion::v1800_2023))
                            path += fmt::format("\\{} ", entry.instName);
                        else
                            path += entry.instName;

                        const auto label = concatenateNames
                                               ? fmt::format("{}{}", parentLabel, entry.instName)
                                               : entry.instName;
                        std::optional<std::string> description;
                        if constexpr (std::is_same_v<Entry, hier::Var>) {
                            description = entry.type;
                            if (entry.value)
                                *description += fmt::format(" = {}", *entry.value);
                        }
                        else if constexpr (std::is_same_v<Entry, hier::Scope>) {
                            description = entry.type.value_or("scope");
                        }
                        else {
                            description = entry.declName;
                        }

                        prepared.push_back({
                            .name = label,
                            .path = path,
                            .kind = entry.kind,
                            .description = std::move(description),
                            .containerName = containerName.empty()
                                                 ? std::nullopt
                                                 : std::optional(std::string(containerName)),
                        });

                        if constexpr (std::is_same_v<Entry, hier::Scope>) {
                            std::string childContainerName(containerName);
                            if (entry.kind == hier::SlangKind::InterfacePort ||
                                entry.kind == hier::SlangKind::InterfacePortArray) {
                                if (entry.type)
                                    childContainerName = *entry.type;
                            }
                            else {
                                if (!childContainerName.empty() &&
                                    !entry.instName.starts_with("[")) {
                                    childContainerName += ".";
                                }
                                childContainerName += entry.instName;
                            }
                            self(self, entry.children, path, label,
                                 entry.kind == hier::SlangKind::ScopeArray ||
                                     entry.kind == hier::SlangKind::InterfacePortArray,
                                 childContainerName);
                        }
                        else if constexpr (std::is_same_v<Entry, hier::Instance>) {
                            if (!entry.children.empty()) {
                                self(self, entry.children, path, label,
                                     entry.kind == hier::SlangKind::InstanceArray, entry.declName);
                            }
                            else if (entry.hasChildren) {
                                if (auto* symbol = lookupHierSymbol(compilation, path)) {
                                    auto children = getChildrenForScopeSymbol(*symbol,
                                                                              m_sourceManager, ctx);
                                    self(self, children, path, label, false, entry.declName);
                                }
                            }
                        }
                    },
                    item);
            }
        };
        if (roots)
            collect(collect, *roots, {}, {}, false, {});
        ctx.checkpoint("before hierarchy search index commit");
        m_hierarchySearchItems = std::move(prepared);
        m_hierarchySearchIndexed = true;
    }

    auto lowercase = [](std::string_view text) {
        std::string lowered;
        lowered.reserve(text.size());
        for (char c : text)
            lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        return lowered;
    };
    auto lowerQuery = lowercase(query);
    auto fuzzyMatches = [](std::string_view needle, std::string_view haystack) {
        auto next = needle.begin();
        for (char c : haystack) {
            if (next != needle.end() && *next == c)
                ++next;
        }
        return next == needle.end();
    };

    struct Match {
        const hier::HierarchySearchItem* item;
        int rank;
    };
    std::vector<Match> matches;
    for (const auto& item : m_hierarchySearchItems) {
        ctx.checkpoint("during hierarchy search matching");
        auto lowerLabel = lowercase(item.name);
        auto lowerPath = lowercase(item.path);
        int rank;
        if (lowerQuery.empty())
            rank = 0;
        else if (lowerLabel == lowerQuery)
            rank = 0;
        else if (lowerLabel.starts_with(lowerQuery))
            rank = 1;
        else if (lowerLabel.find(lowerQuery) != std::string::npos)
            rank = 2;
        else if (lowerPath.find(lowerQuery) != std::string::npos)
            rank = 3;
        else if (fuzzyMatches(lowerQuery, lowerPath))
            rank = 4;
        else
            continue;
        matches.push_back({.item = &item, .rank = rank});
    }

    auto resultCount = std::min(matches.size(), maxResults);
    std::ranges::partial_sort(
        matches, matches.begin() + resultCount, [](const Match& left, const Match& right) {
            return std::tuple(left.rank, left.item->path.size(), left.item->path) <
                   std::tuple(right.rank, right.item->path.size(), right.item->path);
        });
    ctx.checkpoint("after hierarchy search ranking");
    result.totalResults = matches.size();
    result.matches.reserve(resultCount);
    for (const auto& match : matches | std::views::take(resultCount))
        result.matches.push_back(*match.item);
    return result;
}

std::optional<lsp::Location> ServerCompilation::getHierLocation(const std::string& hierPath,
                                                                const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    auto& comp = m_analysis->compilation;
    const slang::ast::Symbol* sym = lookupHierSymbol(comp, hierPath);

    // A source can be open outside the configured full design. If it does not
    // resolve in the refreshed compilation, split the path at
    // the deepest dot-segment that still resolves to an instance and look up the
    // remainder against that module's *shallow* compilation (which rebuilds per-edit).
    if (!sym) {
        for (auto dot = hierPath.rfind('.'); dot != std::string::npos;
             dot = hierPath.rfind('.', dot - 1)) {
            auto prefix = hierPath.substr(0, dot);
            auto* parentSym = lookupHierSymbol(comp, prefix);
            auto* inst = parentSym ? parentSym->as_if<slang::ast::InstanceSymbol>() : nullptr;
            if (!inst) {
                if (dot == 0) {
                    break;
                }
                continue;
            }
            auto* freshDefSym = toShallowSymbol(inst->getDefinition(), ctx);
            auto* freshDef = freshDefSym ? freshDefSym->as_if<slang::ast::DefinitionSymbol>()
                                         : nullptr;
            if (!freshDef) {
                break;
            }
            // Build a path rooted at the module name in its own shallow comp:
            //   "<moduleName>.<remainder>"
            std::string remainder = hierPath.substr(dot + 1);
            auto modulePath = fmt::format("{}.{}", freshDef->name, remainder);
            auto it = m_documentIndices.find(
                m_sourceManager.getFullPath(freshDef->location.buffer()).string());
            if (it == m_documentIndices.end()) {
                break;
            }
            auto& shallowComp = *m_documents[it->second]->getAnalysis(ctx)->getCompilation();
            sym = lookupHierSymbol(shallowComp, modulePath);
            break;
        }
    }

    if (!sym) {
        WARN("getHierLocation: {} was not found as a symbol or package", hierPath);
        return std::nullopt;
    }

    // Re-resolve to an open-document symbol when possible, so we land in a buffer the editor
    // actually has loaded.
    if (auto* freshSym = toShallowSymbol(*sym, ctx)) {
        sym = freshSym;
    }

    // Instances: prefer the instantiation site, fall back to the definition.
    std::optional<lsp::ShowDocumentParams> params;
    if (auto* inst = sym->as_if<slang::ast::InstanceSymbol>()) {
        auto* syntax = inst->getSyntax();
        if (!syntax) {
            syntax = inst->getDefinition().getSyntax();
        }
        if (!syntax) {
            return std::nullopt;
        }
        params = makeShowDocumentParams(syntax->sourceRange(), m_sourceManager);
    }
    else {
        // Non-instance: try .location first. Interface ports and other parameterized
        // symbols often have synthesized locations though, so fall back to the syntax
        // range when location-based fails (makeShowDocumentParams already walks
        // macro expansions / fully-original locs for both paths).
        params = makeShowDocumentParams(sym->location, sym->name.length(), m_sourceManager);
        if (!params || !params->selection) {
            if (auto* syntax = sym->getSyntax()) {
                params = makeShowDocumentParams(syntax->sourceRange(), m_sourceManager);
            }
        }
    }

    if (!params || !params->selection) {
        return std::nullopt;
    }
    return lsp::Location{.uri = params->uri, .range = *params->selection};
}

std::vector<std::string> ServerCompilation::getInstances(
    const lsp::TextDocumentPositionParams& params, const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    auto path = std::string(params.textDocument.uri.getPath());
    auto it = m_documentIndices.find(path);
    if (it == m_documentIndices.end()) {
        ERROR("Unknown doc: {}", path);
        return {};
    }
    auto& doc = m_documents[it->second];
    auto location = toSourceLocation(doc->getBuffer(), params.position, m_sourceManager);
    if (location) {
        inst::InstanceVisitor visitor(*location, ctx);
        m_analysis->compilation.getRoot().visit(visitor);
        return visitor.getInstances();
    }

    return {};
}

std::vector<lsp::CallHierarchyItem> ServerCompilation::getDocPrepareCallHierarchy(
    const lsp::CallHierarchyPrepareParams& params, const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    auto instances = getInstances(
        lsp::TextDocumentPositionParams{
            .textDocument = params.textDocument,
            .position = params.position,
        },
        ctx);
    if (instances.empty()) {
        m_client.showWarning("The selected signal is not part of the current design");
        return {};
    }

    std::vector<lsp::CallHierarchyItem> result;
    for (const auto& instance : instances) {
        // TODO -- trace aggregates too
        // TODO -- remove isWcpVariable once not needed here
        if (!isWcpVariable(instance, ctx)) {
            continue;
        }
        // TODO: change to doc of actual symbol, not the declToken
        result.emplace_back(
            lsp::CallHierarchyItem{.name = instance, .uri = params.textDocument.uri});
    }
    if (result.empty()) {
        m_client.showWarning("Only simple logic vectors are currently supported");
    }
    return result;
}

bool ServerCompilation::isWcpVariable(const std::string& path, const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    const auto& root = m_analysis->compilation.getRoot();
    slang::ast::LookupResult result;
    slang::ast::ASTContext context(root, ast::LookupLocation::max);
    slang::ast::Lookup::name(m_analysis->compilation.parseName(path), context,
                             ast::LookupFlags::None, result);

    if (!result.found) {
        return false;
    }

    if (const auto val = result.found->as_if<slang::ast::ValueSymbol>()) {
        const slang::ast::Type* type = &val->getType().getCanonicalType();
        for (size_t sel = 0; sel < result.selectors.size(); sel++) {
            if (type->isStruct()) {
                const auto scope = type->as_if<slang::ast::Scope>();
                if (!scope) {
                    return false;
                }
                const auto selector = std::get_if<slang::ast::LookupResult::MemberSelector>(
                    &result.selectors[sel]);
                if (!selector) {
                    return false;
                }
                const auto child = scope->find(selector->name);
                if (!child) {
                    return false;
                }
                const auto field = child->as_if<slang::ast::FieldSymbol>();
                if (!field) {
                    return false;
                }
                type = &field->getType().getCanonicalType();
            }
            else if (type->isArray()) {
                if (type->getArrayElementType()->isSimpleBitVector()) {
                    return true;
                }
            }
        }
        if (type->isSimpleBitVector()) {
            return true;
        }
    }

    return false;
}

std::optional<lsp::ShowDocumentParams> ServerCompilation::getHierDocParams(
    const std::string& path, const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    // TODO -- structs / nested structs -- currently taken to variable instance, not
    // type definition -- do we want both?
    slang::ast::LookupResult result;
    slang::ast::ASTContext context(m_analysis->compilation.getRoot(),
                                   slang::ast::LookupLocation::max);
    slang::ast::Lookup::name(m_analysis->compilation.parseName(path), context,
                             slang::ast::LookupFlags::None, result);
    if (!result.found) {
        return std::nullopt;
    }
    auto found = result.found;
    if (auto freshSym = toShallowSymbol(*found, ctx)) {
        found = freshSym;
    }

    auto params = makeShowDocumentParams(found->location, found->name.length(), m_sourceManager);
    if (!params) {
        return std::nullopt;
    }
    params->external = false;
    return params;
}

slang::Diagnostics ServerCompilation::issueDiagnosticsTo(
    slang::DiagnosticEngine& diagEngine, const lsp::RequestContext& ctx,
    const std::function<void(size_t, const slang::Diagnostic&)>& issue) {
    ensureCurrent(ctx);
    return m_analysis->issueDiagnosticsTo(diagEngine, ctx, issue);
}

ConeResult ServerCompilation::getDriverCone(const std::string& path,
                                            const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    return {m_analysis->getDriverCone(path, ctx), m_sourceManager};
}

ConeResult ServerCompilation::getLoadCone(const std::string& path, const lsp::RequestContext& ctx) {
    ensureCurrent(ctx);
    return {m_analysis->getLoadCone(path, ctx), m_sourceManager};
}

} // namespace server
