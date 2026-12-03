// SPDX-License-Identifier: MIT
#include "ServerDriver.h"
#include "util/ModelOwnerTrace.h"
#include "util/SlangExtensions.h"
#include "util/UvmPhaseTrace.h"
#include "ast/TrustedUvmLibrary.h"
#include "ast/ScopePreparationReport.h"
#include "ast/ClosedTypeContext.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <rfl/to_generic.hpp>

#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/ASTContext.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Lookup.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/parsing/ParserMetadata.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/util/OS.h"
#include "slang/util/SmallMap.h"

namespace server {
namespace {
struct LocalDefinitionNameProof {
    std::vector<std::string_view> names, packages;
    std::map<const syntax::SyntaxNode*, std::string_view> unprovenDeclarations;
};

struct NativeWildcardSurface {
    // The projected view of this unit retains the original declaration arena.
    const syntax::ModuleDeclarationSyntax* declaration = nullptr;
    std::set<std::string> names;
};

struct PackageClosure {
    std::shared_ptr<ast::Compilation> compilation;
    std::shared_ptr<syntax::SyntaxTree> tree;
    std::vector<std::string> packages;
    std::set<std::string> files;
    std::vector<std::string> definitions;
    std::shared_ptr<ScopePreparationReport> report;
    std::unordered_set<std::string> nativeRemainderFiles;
    bool deferInstanceEdges = false;
    std::vector<NativeWildcardSurface> nativeWildcardSurfaces;
    LocalDefinitionNameProof localDefinitionProof;
};

// A native package can provide a negative wildcard witness when its exported
// name surface is structural. Re-exports and declarations that can generate
// new names through binding need a semantic namespace and stay conservative.
bool collectStructuralWildcardNames(const syntax::ModuleDeclarationSyntax& package,
                                    std::set<std::string>& names) {
    using K = syntax::SyntaxKind;
    auto add = [&](parsing::Token token) {
        if (token && token.kind == parsing::TokenKind::Identifier)
            names.emplace(token.valueText());
    };
    auto addTokens = [&](auto&& self, const syntax::SyntaxNode& node) -> void {
        for (size_t i = 0; i < node.getChildCount(); ++i) {
            if (auto child = node.childNode(i))
                self(self, *child);
            else
                add(node.childToken(i));
        }
    };
    for (const auto* member : package.members) {
        switch (member->kind) {
            case K::PackageImportDeclaration:
            case K::TimeUnitsDeclaration:
            case K::EmptyMember:
                break;
            case K::DataDeclaration:
                for (auto declarator : member->as<syntax::DataDeclarationSyntax>().declarators)
                    add(declarator->name);
                break;
            case K::TypedefDeclaration:
                add(member->as<syntax::TypedefDeclarationSyntax>().name);
                break;
            case K::ForwardTypedefDeclaration:
                add(member->as<syntax::ForwardTypedefDeclarationSyntax>().name);
                break;
            case K::FunctionDeclaration:
            case K::TaskDeclaration:
                addTokens(addTokens, *member->as<syntax::FunctionDeclarationSyntax>().prototype->name);
                break;
            case K::ClassDeclaration:
                add(member->as<syntax::ClassDeclarationSyntax>().name);
                break;
            case K::ParameterDeclarationStatement:
            case K::NetTypeDeclaration:
            case K::DPIImport:
            case K::DPIExport:
            case K::SequenceDeclaration:
            case K::PropertyDeclaration:
            case K::LetDeclaration:
            case K::CheckerDeclaration:
            case K::CovergroupDeclaration:
                // Include possible introduction tokens even if the native
                // declaration has an error and lacks its resulting symbol.
                addTokens(addTokens, *member);
                break;
            default:
                return false;
        }
    }
    auto structural = [&](auto&& self, const syntax::SyntaxNode& node) -> bool {
        if (node.kind == K::EnumType)
            for (auto member : node.as<syntax::EnumTypeSyntax>().members) {
                if (!member->dimensions.empty())
                    return false;
                add(member->name);
            }
        for (size_t i = 0; i < node.getChildCount(); ++i) {
            if (auto child = node.childNode(i)) {
                if (!self(self, *child))
                    return false;
            }
            else if (auto token = node.childToken(i); token && token.isMissing() &&
                     token.kind != parsing::TokenKind::Placeholder) {
                return false;
            }
        }
        return true;
    };
    return structural(structural, package);
}

// Classify only the direct identifier token. Initializers, dimensions, types,
// and explicit connection expressions are separate child nodes and still need
// their lookup witnesses. Unclassified positions remain dependencies, including
// unresolved names in generic bodies and repeated macro expansions.
bool isNamespaceLookupIdentifier(const syntax::SyntaxNode& node, parsing::Token token) {
    if (!token || token.kind != parsing::TokenKind::Identifier)
        return false;
    using K = syntax::SyntaxKind;
    switch (node.kind) {
        case K::ClassDeclaration:
        case K::Declarator:
        case K::ForwardTypedefDeclaration:
        case K::InstanceName:
        case K::InterfaceHeader:
        case K::ModuleHeader:
        case K::NamedArgument:
        case K::NamedParamAssignment:
        case K::PackageHeader:
        case K::ProgramHeader:
        case K::TypeAssignment:
        case K::TypedefDeclaration:
            return false;
        case K::NamedPortConnection:
            // A shorthand .port also performs a lookup in the caller.
            return !node.as<syntax::NamedPortConnectionSyntax>().openParen;
        default:
            return true;
    }
}

// Only names that collide with an existing omitted design unit need this
// proof. Match each potential lookup to a unique bound value occurrence in
// the same ordinary package routine. A missing or ambiguous occurrence keeps
// the conservative name dependency, even when another use of the name is local.
LocalDefinitionNameProof proveLocalDefinitionNames(
    const ast::Compilation& compilation, const std::set<std::string_view>& candidates,
    bool deferInstanceEdges) {
    if (candidates.empty())
        return {};
    using K = syntax::SyntaxKind;
    struct Use {
        parsing::Token token;
        const syntax::SyntaxNode* routine;
        const syntax::SyntaxNode* declaration;
        const ast::PackageSymbol* package;
        bool proven = false;
    };
    LocalDefinitionNameProof result;
    std::map<SourceLocation, Use> uses;
    std::set<std::string_view> blocked, packages;
    std::set<std::pair<std::string_view, std::string_view>> packageShadows;
    std::set<const syntax::SyntaxNode*> routines;
    auto reject = [&](const syntax::SyntaxNode* declaration, std::string_view name) {
        result.unprovenDeclarations.try_emplace(declaration, name);
        blocked.insert(name);
    };
    auto collect = [&](auto&& self, const syntax::SyntaxNode& node,
                       const syntax::SyntaxNode* declaration, const ast::PackageSymbol* package,
                       const syntax::SyntaxNode* routine) -> void {
        if (node.kind == K::FunctionDeclaration || node.kind == K::TaskDeclaration)
            routine = &node;
        if (node.kind == K::ScopedName &&
            node.as<syntax::ScopedNameSyntax>().left->kind == K::UnitScope)
            package = nullptr;
        for (size_t i = 0; i < node.getChildCount(); ++i) {
            if (auto child = node.childNode(i))
                self(self, *child, declaration, package, routine);
            else if (auto token = node.childToken(i); isNamespaceLookupIdentifier(node, token) &&
                     candidates.contains(token.valueText())) {
                if (package && package->getNameMap().contains(token.valueText())) {
                    packageShadows.emplace(token.valueText(), package->name);
                    continue; // The package's direct binding shadows the unit name.
                }
                // A projected definition binds its instance type in the current
                // model. Another use of the same spelling may still be a
                // lexical dependency and must independently prove its binding.
                if (deferInstanceEdges && node.kind == K::HierarchyInstantiation)
                    continue;
                if (!routine || !package ||
                    (node.kind != K::IdentifierName && node.kind != K::IdentifierSelectName) ||
                    (node.parent && node.parent->kind == K::ScopedName)) {
                    reject(declaration, token.valueText());
                    continue;
                }
                auto [it, unique] = uses.try_emplace(token.location(),
                                                    Use{token, routine, declaration, package});
                if (!unique) {
                    reject(it->second.declaration, it->second.token.valueText());
                    reject(declaration, token.valueText());
                }
                routines.insert(routine);
                packages.insert(package->name);
            }
        }
    };
    for (const auto& tree : compilation.getSyntaxTrees())
        for (const auto* member : tree->root().as<syntax::CompilationUnitSyntax>().members) {
            auto package = member->kind == K::PackageDeclaration ? compilation.getPackage(
                member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText()) : nullptr;
            collect(collect, *member, member, package, nullptr);
        }

    auto visitor = ast::makeVisitor([&](auto& self, const auto& node) {
        using T = std::remove_cvref_t<decltype(node)>;
        if constexpr (std::same_as<T, ast::SubroutineSymbol>) {
            if (!routines.contains(node.getSyntax()) || &node.getCompilation() != &compilation)
                return;
            for (auto scope = node.getParentScope(); scope; scope = scope->asSymbol().getParentScope())
                if (auto cls = scope->asSymbol().template as_if<ast::ClassType>();
                    cls && (cls->genericClass || !cls->hasCompletedSemanticAnalysis()))
                    return;
            auto body = ast::makeVisitor([&](auto& visit, const auto& child) {
                if constexpr (std::same_as<std::remove_cvref_t<decltype(child)>, ast::NamedValueExpression>) {
                    auto use = uses.find(child.sourceRange.start());
                    if (use == uses.end() || use->second.routine != node.getSyntax() ||
                        use->second.token.range() != child.sourceRange ||
                        use->second.token.valueText() != child.symbol.name)
                        return;
                    for (auto scope = child.symbol.getParentScope(); scope;
                         scope = scope->asSymbol().getParentScope()) {
                        if (scope == &node) {
                            use->second.proven = true;
                            break;
                        }
                    }
                }
                else
                    visit.visitDefault(child);
            });
            node.getBody().visit(body);
        }
        else if constexpr (!std::same_as<T, ast::GenericClassDefSymbol> &&
                           !std::same_as<T, ast::InstanceSymbol> &&
                           !std::same_as<T, ast::CheckerInstanceSymbol>) {
            self.visitDefault(node);
        }
    });
    for (auto name : packages)
        if (auto package = compilation.getPackage(name))
            package->visit(visitor);

    for (const auto& [_, use] : uses)
        if (!use.proven)
            reject(use.declaration, use.token.valueText());
    for (const auto& [_, use] : uses)
        if (!blocked.contains(use.token.valueText())) {
            result.names.push_back(use.token.valueText());
            result.packages.push_back(use.package->name);
        }
    for (const auto& [name, package] : packageShadows)
        if (!blocked.contains(name)) {
            result.names.push_back(name);
            result.packages.push_back(package);
        }
    auto unique = [](auto& values) {
        std::ranges::sort(values);
        values.erase(std::unique(values.begin(), values.end()), values.end());
    };
    unique(result.names);
    unique(result.packages);
    return result;
}

void visitDeclarationOrigins(const syntax::SyntaxNode& declaration, auto&& record) {
    // Expansion sites are fixed per buffer. Spelling offsets can vary, but
    // they stay in the same original buffer and do not change file ownership.
    SmallSet<BufferID, 8> buffers;
    auto visit = [&](auto&& self, const syntax::SyntaxNode& node) -> void {
        for (size_t i = 0; i < node.getChildCount(); ++i) {
            if (auto child = node.childNode(i))
                self(self, *child);
            else if (auto token = node.childToken(i);
                     token && buffers.insert(token.location().buffer()).second)
                record(token.location());
        }
    };
    visit(visit, declaration);
}

// Pure RTL declaration closure: retain the selected definitions and their global
// child definitions in native input order, without making intervening roots fixed.
// Compilation-unit namespaces, scoped types and interface ports keep the existing
// complete-provider route. Their binding needs more than a definition-name graph.
std::optional<PackageClosure> rtlDeclarationClosure(
    const std::shared_ptr<syntax::SyntaxTree>& owner, std::span<const std::string> seeds,
    ast::CompilationOptions options, std::shared_ptr<const void> sourceOwner) {
    using K = syntax::SyntaxKind;
    if (owner->root().kind != K::CompilationUnit || seeds.empty() ||
        std::ranges::any_of(owner->diagnostics(), [](const auto& d) { return d.isError(); }))
        return std::nullopt;
    const auto& unit = owner->root().as<syntax::CompilationUnitSyntax>();
    std::map<std::string, std::vector<const syntax::MemberSyntax*>> candidates;
    std::set<std::string> globalNames, ordinaryNames;
    for (auto member : unit.members) {
        if (member->kind == K::EmptyMember || member->kind == K::BindDirective)
            continue;
        if (member->kind == K::PackageDeclaration) {
            auto name = member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText();
            globalNames.emplace(name);
            ordinaryNames.emplace(name);
            continue;
        }
        if (member->kind == K::PackageImportDeclaration) {
            for (auto item : member->as<syntax::PackageImportDeclarationSyntax>().items) {
                if (item->item.kind == parsing::TokenKind::Star)
                    return std::nullopt;
                globalNames.emplace(item->item.valueText());
                ordinaryNames.emplace(item->item.valueText());
            }
            continue; // Explicit imports are irrelevant only if no selected name uses them.
        }
        if (member->kind != K::ModuleDeclaration && member->kind != K::InterfaceDeclaration &&
            member->kind != K::ProgramDeclaration)
            return std::nullopt;
        const auto name = std::string(member->as<syntax::ModuleDeclarationSyntax>()
                                          .header->name.valueText());
        globalNames.insert(name);
        candidates[name].push_back(member);
    }
    std::set<std::string> wanted(seeds.begin(), seeds.end());
    std::shared_ptr<syntax::SyntaxTree> tree;
    std::vector<const syntax::MemberSyntax*> selected;
    for (;;) {
        selected.clear();
        for (const auto& name : wanted) {
            const auto found = candidates.find(name);
            if (found == candidates.end() || found->second.size() != 1)
                return std::nullopt;
            selected.push_back(found->second.front());
        }
        tree = syntax::SyntaxTree::selectCompilationUnitMembers(owner, selected);
        const auto& meta = tree->getMetadata();
        if (!meta.interfacePorts.empty() || !meta.virtualInterfaceTypes.empty() ||
            !meta.namedPortTypes.empty())
            return std::nullopt;
        bool scoped = false;
        auto inspect = [&](auto&& self, const syntax::SyntaxNode& node) -> void {
            if (node.kind == K::ScopedName || node.kind == K::PackageImportDeclaration ||
                (node.kind == K::ModuleDeclaration &&
                 node.parent && node.parent->kind != K::CompilationUnit))
                scoped = true;
            for (size_t i = 0; i < node.getChildCount(); ++i)
                if (auto child = node.childNode(i))
                    self(self, *child);
        };
        inspect(inspect, tree->root());
        if (scoped)
            return std::nullopt;
        bool added = false;
        for (const auto* instance : meta.globalInstances) {
            const auto name = std::string(instance->type.valueText());
            const auto found = candidates.find(name);
            if (found == candidates.end() || found->second.size() != 1)
                return std::nullopt;
            added |= wanted.insert(name).second;
        }
        if (!added)
            break;
    }
    // Unselected global names must not change a selected body's unqualified
    // lookup, even when native binding would produce an error instead of a value.
    bool globalConflict = false;
    auto checkNames = [&](auto&& self, const syntax::SyntaxNode& node) -> void {
        for (size_t i = 0; i < node.getChildCount(); ++i) {
            if (auto child = node.childNode(i))
                self(self, *child);
            else if (auto token = node.childToken(i);
                     token && token.kind == parsing::TokenKind::Identifier) {
                const auto name = std::string(token.valueText());
                if (globalNames.contains(name) && !wanted.contains(name) &&
                    (ordinaryNames.contains(name) || isNamespaceLookupIdentifier(node, token)))
                    globalConflict = true;
            }
        }
    };
    checkNames(checkNames, tree->root());
    if (globalConflict)
        return std::nullopt;
    auto& sm = owner->sourceManager();
    auto rootPath = [&](SourceLocation location) {
        location = sm.getFullyExpandedLoc(location);
        return sm.getFullPath(location.buffer()).lexically_normal().generic_string();
    };
    std::set<std::string> roots, knownRoots, files;
    for (auto id : owner->getSourceBufferIds())
        if (sm.isFileLoc(SourceLocation(id, 0)) && !sm.getFullPath(id).empty())
            knownRoots.insert(sm.getFullPath(id).lexically_normal().generic_string());
    for (auto member : selected) {
        roots.insert(rootPath(member->getFirstToken().location()));
        roots.insert(rootPath(member->getLastToken().location()));
        visitDeclarationOrigins(*member, [&](SourceLocation location) {
            auto expanded = rootPath(location);
            if (knownRoots.contains(expanded))
                roots.insert(std::move(expanded));
            auto path = rootPath(sm.getFullyOriginalLoc(location));
            if (knownRoots.contains(path))
                roots.insert(std::move(path));
        });
    }
    for (auto member : unit.members)
        if (member->kind != K::EmptyMember && std::ranges::find(selected, member) == selected.end())
            if (roots.contains(rootPath(member->getFirstToken().location())) ||
                roots.contains(rootPath(member->getLastToken().location())))
                return std::nullopt; // Mixed physical roots remain indivisible.
    for (auto id : owner->getSourceBufferIds())
        if (roots.contains(rootPath(SourceLocation(id, 0)))) {
            const auto& path = sm.getFullPath(id);
            if (!path.empty())
                files.insert(path.lexically_normal().generic_string());
        }
    auto compilation = std::make_shared<ast::Compilation>(options);
    compilation->retainSourceOwner(std::move(sourceOwner));
    compilation->addSyntaxTree(tree);
    if (std::ranges::any_of(compilation->getSemanticDiagnostics(),
                           [](const auto& d) { return d.isError(); }))
        return std::nullopt;
    PackageClosure result{std::move(compilation), std::move(tree), {}, std::move(files), {}};
    for (auto member : result.tree->root().as<syntax::CompilationUnitSyntax>().members)
        result.definitions.emplace_back(
            member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText());
    return result;
}

// A provider can span ordinary compilation units, but never moves declarations
// between them. Compute a greatest closed subset before binding any provider:
// unavailable dependencies and indivisible physical roots propagate rejection
// to parents, leaving independent descendants eligible.
std::optional<PackageClosure> rtlSubsetClosure(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> owners,
    std::span<const std::string> seeds, ast::CompilationOptions options,
    std::shared_ptr<const void> sourceOwner, std::string_view& failure,
    bool isolateNamedUnitDeclarations = false) {
    using K = syntax::SyntaxKind;
    auto decline = [&](std::string_view category) -> std::optional<PackageClosure> {
        failure = category;
        return std::nullopt;
    };
    struct Node {
        size_t unit;
        const syntax::MemberSyntax* syntax;
        std::string name;
        std::set<std::string> dependencies, identifiers, roots, declarationRoots, localNames, scopedNames, instanceDependencies;
        std::set<size_t> imports;
        bool eligible;
        std::string_view refusal, refusalBinding = {};
        bool unitType = false, unitSubroutine = false;
        std::set<std::string> definitionLookups;
        void reject(std::string_view category, std::string_view binding = {}) {
            if (eligible) { eligible = false; refusal = category; refusalBinding = binding; }
        }
    };
    std::vector<Node> nodes;
    std::map<std::string, std::vector<size_t>> names;
    struct GlobalNameHash {
        using is_transparent = void;
        size_t operator()(std::string_view name) const { return slang::hash<std::string_view>{}(name); }
    };
    flat_hash_set<std::string, GlobalNameHash, std::equal_to<>> globals;
    std::set<std::string> opaqueGlobals, declaredUnitGlobals;
    struct UnitImport {
        size_t unit;
        const syntax::MemberSyntax* syntax;
        std::set<std::string> packages, exports, roots;
        bool valid = true;
    };
    std::vector<UnitImport> unitImports;
    std::map<std::pair<size_t, std::string_view>, NativeWildcardSurface> wildcardSurfaces;
    std::map<std::string, std::set<size_t>> rootUnits;
    std::map<std::string, std::set<std::string>> inputContexts;
    std::map<std::string, std::vector<const syntax::MemberSyntax*>> rootMembers;
    // Physical ownership and compilation-input context are distinct: a shared
    // includer does not make every included sibling an immutable dependency.
    // Many expansion buffers map back to the same physical file. Reuse its
    // normalized path within this proof, with buffer IDs scoped to their manager.
    flat_hash_map<const SourceManager*, flat_hash_map<BufferID, std::string>> physicalPaths;
    auto rootPath = [&](const SourceManager& sm, SourceLocation loc) {
        loc = sm.getFullyExpandedLoc(loc);
        auto& paths = physicalPaths[&sm];
        auto [entry, inserted] = paths.try_emplace(loc.buffer());
        if (inserted)
            entry->second = sm.getFullPath(loc.buffer()).lexically_normal().generic_string();
        return entry->second;
    };
    for (size_t u = 0; u < owners.size(); ++u) {
        const auto& owner = owners[u];
        if (owner->root().kind != K::CompilationUnit)
            return decline("compilation-unit-root");
        auto unitOptions = owner->options().getOrDefault<ast::CompilationOptions>();
        // Native trees may carry only parsing options. Missing compilation
        // options inherit the driver, exactly as Compilation::addSyntaxTree.
        if (!owner->options().get<ast::CompilationOptions>())
            unitOptions = options;
        unitOptions.flags |= ast::CompilationFlags::PackageAnalysis;
        unitOptions.topModules.clear();
        bool unitEligible = !owner->isLibraryUnit && !owner->getSourceLibrary() &&
                            unitOptions == options;
        std::string_view unitReason = unitEligible ? "" :
            (owner->isLibraryUnit || owner->getSourceLibrary() ? "source-library-context" :
                                                               "compilation-unit-options");
        const auto& sm = owner->sourceManager();
        for (auto id : owner->getSourceBufferIds())
            if (sm.isFileLoc(SourceLocation(id, 0)) && !sm.getFullPath(id).empty()) {
                auto path = rootPath(sm, SourceLocation(id, 0));
                rootUnits[path].insert(u);
                auto input = SourceLocation(id, 0);
                while (auto from = sm.getIncludedFrom(input.buffer()))
                    input = sm.getFullyExpandedLoc(from);
                inputContexts[path].insert(rootPath(sm, input));
            }
        const auto& members = owner->root().as<syntax::CompilationUnitSyntax>().members;
        syntax::SyntaxTree::MemberViewValidator memberValidator(*owner);
        std::map<const syntax::MemberSyntax*, std::set<std::string>> declaredNames;
        std::unique_ptr<ast::Compilation> namespaceProbe;
        if (isolateNamedUnitDeclarations) {
            // Inspect names without visiting task / function bodies. These
            // declarations remain native; a retained node must not mention any
            // of their names, including through a deferred generic body.
            namespaceProbe = std::make_unique<ast::Compilation>(options);
            namespaceProbe->retainSourceOwner(sourceOwner);
            namespaceProbe->addSyntaxTree(owner);
            for (auto unit : namespaceProbe->getRoot().compilationUnits)
                for (const auto& symbol : unit->members())
                    if (!symbol.name.empty() && symbol.kind != ast::SymbolKind::Definition &&
                        symbol.kind != ast::SymbolKind::Package &&
                        symbol.kind != ast::SymbolKind::ExplicitImport) {
                        globals.emplace(symbol.name), opaqueGlobals.emplace(symbol.name),
                            declaredUnitGlobals.emplace(symbol.name);
                        if (auto declaration=namespaceProbe->findCompilationUnitDeclaration(symbol,
                                {members.begin(),members.size()}))
                            declaredNames[declaration].emplace(symbol.name);
                    }
        }
        std::set<const ast::PackageSymbol*> visitedImports;
        auto collectImportedNames = [&](auto&& self, const ast::PackageSymbol* package,
                                        std::set<std::string>& exports) -> bool {
            if (!package)
                return false;
            if (!visitedImports.insert(package).second)
                return true;
            // A wildcard import exposes package members and re-exports.
            // Private imports cannot add names to the importing unit. Keep
            // the recursive superset for packages with export declarations:
            // their exact wildcard exports can require lazy native binding.
            auto declaration = package->getSyntax();
            const bool mayReexport = !declaration || package->hasExportAll ||
                std::ranges::any_of(declaration->as<syntax::ModuleDeclarationSyntax>().members,
                                    [](const auto* member) {
                    return member->kind == K::PackageExportDeclaration ||
                           member->kind == K::PackageExportAllDeclaration;
                });
            for (const auto& symbol : package->members())
                if (!symbol.name.empty() && (mayReexport || symbol.kind != ast::SymbolKind::ExplicitImport))
                    globals.emplace(symbol.name), opaqueGlobals.emplace(symbol.name),
                        exports.emplace(symbol.name);
            if (mayReexport)
                if (auto data = package->getWildcardImportData())
                    for (auto import : data->wildcardImports)
                        if (!self(self, import->getPackage(), exports))
                            return false;
            return true;
        };
        for (auto member : members) {
            if (member->kind == K::PackageImportDeclaration) {
                UnitImport entry{u, member, {}, {},
                    {rootPath(sm, member->getFirstToken().location()),
                     rootPath(sm, member->getLastToken().location())}};
                for (auto item : member->as<syntax::PackageImportDeclarationSyntax>().items) {
                    entry.packages.emplace(item->package.valueText());
                    if (item->item.kind == parsing::TokenKind::Star) {
                        visitedImports.clear();
                        auto package = namespaceProbe
                            ? namespaceProbe->getPackage(item->package.valueText()) : nullptr;
                        std::set<std::string> names;
                        if (collectImportedNames(collectImportedNames, package, names)) {
                            entry.exports.insert(names.begin(), names.end());
                            if (auto declaration = package->getSyntax(); declaration &&
                                declaration->kind == K::PackageDeclaration &&
                                std::ranges::find(members, declaration) != members.end()) {
                                const auto& packageDecl = declaration->as<syntax::ModuleDeclarationSyntax>();
                                if (collectStructuralWildcardNames(packageDecl, names))
                                    wildcardSurfaces.try_emplace(
                                        std::pair{u, item->package.valueText()},
                                        NativeWildcardSurface{&packageDecl, std::move(names)});
                            }
                            continue;
                        }
                        entry.valid = false;
                        if (unitEligible) unitReason = "unit-wildcard-import";
                        unitEligible = false;
                    }
                    else {
                        auto name = item->item.valueText();
                        globals.emplace(name), opaqueGlobals.emplace(name);
                        entry.exports.emplace(name);
                        if (namespaceProbe) {
                            auto package = namespaceProbe->getPackage(item->package.valueText());
                            entry.valid &= package && package->findForImport(name);
                        }
                    }
                }
                unitImports.push_back(std::move(entry));
            }
            else if (isolateNamedUnitDeclarations &&
                     (member->kind == K::DataDeclaration ||
                      member->kind == K::ParameterDeclarationStatement ||
                      member->kind == K::TypedefDeclaration ||
                      member->kind == K::ForwardTypedefDeclaration ||
                      member->kind == K::ClassDeclaration ||
                      member->kind == K::FunctionDeclaration ||
                      member->kind == K::TaskDeclaration || member->kind == K::DPIImport)) {
                // Only named bindings are omitted. Ambient constructs retain
                // the existing whole-unit refusal below.
            }
            else if (member->kind != K::ModuleDeclaration &&
                     member->kind != K::InterfaceDeclaration &&
                     member->kind != K::ProgramDeclaration &&
                     member->kind != K::PackageDeclaration &&
                     member->kind != K::EmptyMember && member->kind != K::BindDirective)
                { if (unitEligible) unitReason = "unit-declaration-context";
                  unitEligible = false; } // Unmodeled $unit bindings stay native.
        }
        // Every declaration would inherit this refusal. No other unit can
        // contribute to the subset, so the dependency graph would be empty.
        if (!unitEligible && owners.size() == 1)
            return decline("no-safe-declarations");
        for (auto member : members) {
            if (member->kind == K::EmptyMember)
                continue;
            if (member->kind == K::PackageDeclaration) {
                auto name = member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText();
                globals.emplace(name);
                if (!isolateNamedUnitDeclarations)
                    opaqueGlobals.emplace(name);
            }
            const bool unitType=isolateNamedUnitDeclarations &&
                (member->kind==K::ClassDeclaration || member->kind==K::TypedefDeclaration);
            const bool unitSubroutine=isolateNamedUnitDeclarations &&
                (member->kind==K::FunctionDeclaration || member->kind==K::TaskDeclaration);
            if (unitSubroutine && member->as<syntax::FunctionDeclarationSyntax>().prototype->name->kind!=K::IdentifierName)
                continue; // Out-of-line class bodies require their own complete binding unit.
            if (member->kind != K::ModuleDeclaration && member->kind != K::InterfaceDeclaration &&
                member->kind != K::ProgramDeclaration &&
                !(isolateNamedUnitDeclarations && member->kind == K::PackageDeclaration) && !unitType && !unitSubroutine)
                continue;
            auto name=member->kind==K::ClassDeclaration
                ? member->as<syntax::ClassDeclarationSyntax>().name.valueText()
                : member->kind==K::TypedefDeclaration
                ? member->as<syntax::TypedefDeclarationSyntax>().name.valueText()
                : unitSubroutine
                ? member->as<syntax::FunctionDeclarationSyntax>().prototype->name->as<syntax::IdentifierNameSyntax>().identifier.valueText()
                : member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText();
            Node node{u, member, std::string(name),
                      {}, {}, {}, {}, {}, {}, {}, {}, unitEligible, unitReason};
            node.unitType=unitType;
            node.unitSubroutine=unitSubroutine;
            if (unitType || unitSubroutine) {
                node.localNames=declaredNames[member];
                node.localNames.insert(node.name);
                if (std::ranges::any_of(members,[&](const auto* other) {
                        return other->kind==K::ForwardTypedefDeclaration &&
                            other->template as<syntax::ForwardTypedefDeclarationSyntax>().name.valueText()==name;
                    }))
                    node.reject("forward-unit-type-context");
            }
            const auto meta = parsing::ParserMetadata::fromSyntax(*member);
            if (!meta.interfacePorts.empty() || !meta.virtualInterfaceTypes.empty() ||
                (!isolateNamedUnitDeclarations && !meta.namedPortTypes.empty()))
                node.reject("interface-or-named-port-context");
            for (const auto* instance : meta.globalInstances)
                (isolateNamedUnitDeclarations ? node.instanceDependencies : node.dependencies)
                    .emplace(instance->type.valueText());
            if (node.eligible && !memberValidator.canSelect(*member, meta))
                node.reject("syntax-error-root");
            if (member->kind == K::PackageDeclaration) {
                if (auto package = namespaceProbe->getPackage(node.name))
                    for (const auto& symbol : package->members())
                        if (!symbol.name.empty())
                            node.localNames.emplace(symbol.name);
            }
            if (isolateNamedUnitDeclarations) {
                // A::B can name a class (including a type parameter or std
                // class), not just a package. Classify known providers after
                // every native unit has been inventoried below.
                for (auto name : meta.namedPortTypes)
                    node.scopedNames.emplace(name->identifier.valueText());
                for (auto name : meta.classPackageNames)
                    node.scopedNames.emplace(name->identifier.valueText());
                for (auto import : meta.packageImports)
                    for (auto item : import->items)
                        node.dependencies.emplace(item->package.valueText());
            }
            if (unitType || unitSubroutine) {
                for (const auto& exported:node.localNames) {
                    globals.insert(exported);
                    names[exported].push_back(nodes.size());
                }
            }
            else {
                globals.insert(node.name);
                names[node.name].push_back(nodes.size());
            }
            nodes.push_back(std::move(node));
        }
    }
    // Every dependency check below concerns a name declared or imported at
    // compilation-unit scope. Inventory all units before filtering identifiers
    // so that forward references and imports from later files still participate.
    // The inventory above appends candidate nodes in unit/member order.
    auto nextNode = nodes.begin();
    for (size_t u = 0; u < owners.size(); ++u) {
        const auto& sm = owners[u]->sourceManager();
        const auto& unit = owners[u]->root().as<syntax::CompilationUnitSyntax>();
        auto knownRoot = [&](const std::string& path) {
            const auto found = rootUnits.find(path);
            return found != rootUnits.end() && found->second.contains(u);
        };
        for (auto member : unit.members) {
            if (member->kind == K::EmptyMember)
                continue;
            Node* candidate = nullptr;
            if (nextNode != nodes.end() && nextNode->unit == u && nextNode->syntax == member) {
                candidate = &*nextNode;
                ++nextNode;
            }
            std::set<std::string> declarationRoots{
                rootPath(sm, member->getFirstToken().location()),
                rootPath(sm, member->getLastToken().location())};
            auto roots = declarationRoots;
            auto recordOrigin = [&](SourceLocation location) {
                auto expanded = rootPath(sm, location);
                if (knownRoot(expanded)) {
                    declarationRoots.insert(expanded);
                    roots.insert(std::move(expanded));
                }
                auto original = rootPath(sm, sm.getFullyOriginalLoc(location));
                if (knownRoot(original))
                    roots.insert(std::move(original));
            };
            if (candidate) {
                auto& node = *candidate;
                // Check provenance and name dependencies on the same tokens.
                SmallSet<BufferID, 8> buffers;
                auto inspect = [&](auto&& self, const syntax::SyntaxNode& syntax) -> void {
                    if (isolateNamedUnitDeclarations && syntax.kind == K::UnitScope)
                        node.reject("explicit-unit-context");
                    if (node.unitType && syntax.kind == K::ClassMethodPrototype &&
                        std::ranges::any_of(syntax.as<syntax::ClassMethodPrototypeSyntax>().qualifiers,
                                            [](const auto& token) {
                            return token.kind == parsing::TokenKind::ExternKeyword;
                        }))
                        node.reject("external-unit-method-context");
                    if (((syntax.kind == K::ScopedName || syntax.kind == K::PackageImportDeclaration) &&
                         !isolateNamedUnitDeclarations) ||
                        ((syntax.kind == K::ModuleDeclaration || syntax.kind == K::InterfaceDeclaration ||
                          syntax.kind == K::ProgramDeclaration) && &syntax != node.syntax))
                        node.reject("scoped-or-nested-context");
                    const auto count = syntax.getChildCount();
                    for (size_t i = 0; i < count; ++i) {
                        if (auto child = syntax.childNode(i)) {
                            self(self, *child);
                        }
                        else if (auto token = syntax.childToken(i)) {
                            if (buffers.insert(token.location().buffer()).second)
                                recordOrigin(token.location());
                            if (token.kind == parsing::TokenKind::Identifier &&
                                globals.contains(token.valueText())) {
                                node.identifiers.emplace(token.valueText());
                                if (isNamespaceLookupIdentifier(syntax, token))
                                    node.definitionLookups.emplace(token.valueText());
                            }
                        }
                    }
                };
                inspect(inspect, *node.syntax);
            }
            else {
                visitDeclarationOrigins(*member, recordOrigin);
            }
            // Macro definition roots are dependencies, not declaration owners.
            // Other consumers of the same macro must remain editable.
            for (const auto& root : declarationRoots)
                rootMembers[root].push_back(member);
            if (candidate) {
                candidate->roots = std::move(roots);
                candidate->declarationRoots = std::move(declarationRoots);
            }
        }
    }
    SLANG_ASSERT(nextNode == nodes.end());
    if (isolateNamedUnitDeclarations)
        for (auto& node : nodes)
            for (size_t i=0; i<unitImports.size(); ++i) {
                const auto& import=unitImports[i];
                if (import.unit!=node.unit || std::ranges::none_of(import.exports,[&](const auto& name) {
                        return node.identifiers.contains(name) && !node.localNames.contains(name) &&
                               !declaredUnitGlobals.contains(name);
                    }))
                    continue;
                node.imports.insert(i);
                if (!import.valid) node.reject("unit-import-context");
                for (const auto& name:import.packages)
                    if (name!="std" || names.contains(name)) node.dependencies.insert(name);
                node.roots.insert(import.roots.begin(),import.roots.end());
            }
    for (auto& node : nodes)
        for (const auto& name : node.scopedNames)
            if (names.contains(name) && !node.localNames.contains(name))
                node.dependencies.insert(name);
    for (auto& node:nodes)
        for (const auto& name:node.identifiers) {
            auto found=names.find(name);
            if (!node.localNames.contains(name) && found!=names.end() && found->second.size()==1 &&
                (nodes[found->second.front()].unitType || nodes[found->second.front()].unitSubroutine) &&
                nodes[found->second.front()].unit==node.unit)
                node.dependencies.insert(name);
        }
    std::set<size_t> wanted;
    auto visit = [&](auto&& self, const std::string& name) -> void {
        auto found = names.find(name);
        if (found == names.end() || found->second.size() != 1)
            return;
        auto i = found->second.front();
        if (!wanted.insert(i).second)
            return;
        for (const auto& dependency : nodes[i].dependencies)
            self(self, dependency);
        for (const auto& dependency : nodes[i].instanceDependencies)
            self(self, dependency);
    };
    for (const auto& name : seeds)
        visit(visit, name);
    std::set<std::string> selectedDesignRoots;
    for (auto i:wanted)
        if (!nodes[i].unitType && !nodes[i].unitSubroutine)
            selectedDesignRoots.insert(nodes[i].declarationRoots.begin(),nodes[i].declarationRoots.end());
    std::set<std::string> selectedInputContexts;
    for (const auto& root : selectedDesignRoots)
        selectedInputContexts.insert(inputContexts[root].begin(), inputContexts[root].end());
    for (auto i:wanted)
        if (nodes[i].unitType || nodes[i].unitSubroutine)
            for (const auto& root:nodes[i].roots)
                if (!selectedDesignRoots.contains(root) &&
                    std::ranges::none_of(inputContexts[root], [&](const auto& input) {
                        return selectedInputContexts.contains(input);
                    }) && (nodes[i].unitSubroutine ||
                    std::ranges::any_of(rootMembers[root],[](const auto* member) {
                        return member->kind!=K::ClassDeclaration && member->kind!=K::TypedefDeclaration &&
                               member->kind!=K::PackageImportDeclaration;
                    })))
                    nodes[i].reject("unit-provider-root-context");
    // Dependencies may add pure package files, but must not turn an editable
    // consumer sharing that file into a fixed sibling during root expansion.
    std::set<const syntax::MemberSyntax*> dependencyMembers;
    for (auto i : wanted)
        dependencyMembers.insert(nodes[i].syntax);
    for (auto i : wanted)
        for (auto import:nodes[i].imports)
            dependencyMembers.insert(unitImports[import].syntax);
    for (auto i : wanted)
        for (auto import:nodes[i].imports)
            for (const auto& root:unitImports[import].roots)
                if (std::ranges::any_of(rootMembers[root],[&](const auto* member) {
                        return member->kind!=K::PackageImportDeclaration &&
                               !dependencyMembers.contains(member);
                    }))
                    nodes[i].reject("mixed-unit-import-root");
    for (auto i : wanted) {
        auto& node = nodes[i];
        if (node.syntax->kind != K::PackageDeclaration)
            continue;
        for (const auto& root : node.roots)
            if (std::ranges::any_of(rootMembers[root], [&](const auto* member) {
                    return member->kind != K::PackageDeclaration &&
                           !dependencyMembers.contains(member);
                }))
                node.reject("mixed-package-root");
    }
    // Selecting a stable declaration fixes its physical input roots. Close over
    // other module-like declarations in those same roots instead of treating a
    // harmless sibling as editable code. The root set is fixed before expansion:
    // a sibling must never pull an unrelated mutable provider into the library.
    std::set<std::string> fixedRoots;
    for (auto i : wanted)
        if (nodes[i].eligible)
            fixedRoots.insert(nodes[i].roots.begin(), nodes[i].roots.end());
    for (size_t i = 0; i < nodes.size(); ++i) {
        auto& node = nodes[i];
        if (std::ranges::none_of(node.declarationRoots, [&](const auto& root) { return fixedRoots.contains(root); }))
            continue;
        wanted.insert(i);
        if (std::ranges::any_of(node.roots, [&](const auto& root) { return !fixedRoots.contains(root); }))
            node.reject("outside-fixed-root-context");
        else if (names[node.name].size() != 1)
            node.reject("ambiguous-declaration");
    }
    for (;;) {
        for (;;) {
            std::set<const syntax::MemberSyntax*> selected;
            for (auto i : wanted)
                if (nodes[i].eligible)
                    selected.insert(nodes[i].syntax);
            for (auto i:wanted)
                if (nodes[i].eligible)
                    for (auto import:nodes[i].imports)
                        selected.insert(unitImports[import].syntax);
            bool changed = false;
            for (auto i : wanted) {
                auto& node = nodes[i];
                if (!node.eligible)
                    continue;
                std::string_view refusal, refusedBinding;
                auto require = [&](bool valid, std::string_view category, std::string_view binding = {}) {
                    if (!valid && refusal.empty()) { refusal = category; refusedBinding = binding; }
                };
                for (const auto& name : node.dependencies) {
                    const auto found = names.find(name);
                    if (found == names.end()) require(false, "unavailable-dependency", name);
                    else if (found->second.size() != 1) require(false, "ambiguous-dependency", name);
                    else if (!wanted.contains(found->second.front()))
                        require(false, "outside-fixed-root-dependency", name);
                    else require(nodes[found->second.front()].eligible, "dependency-refused", name);
                }
                for (const auto& name : node.identifiers) {
                    if (!globals.contains(name) || node.localNames.contains(name)) continue;
                    const auto found = names.find(name);
                    if (!node.definitionLookups.contains(name) && !opaqueGlobals.contains(name) &&
                        found != names.end() && std::ranges::all_of(found->second, [&](auto i) {
                            const auto kind = nodes[i].syntax->kind;
                            return kind == K::ModuleDeclaration || kind == K::InterfaceDeclaration ||
                                   kind == K::ProgramDeclaration;
                        }))
                        continue;
                    if (node.instanceDependencies.contains(name) && !node.dependencies.contains(name) &&
                        !opaqueGlobals.contains(name))
                        continue; // Prove actual child bindings in the parameterized body, not syntax.
                    // An ordinary identifier inside a package cannot acquire
                    // a module-definition binding. Only actual scoped /
                    // instantiated provider references create those edges.
                    // Keep all $unit bindings conservative, including deferred
                    // class bodies; native binding validates the projection.
                    if (node.syntax->kind == K::PackageDeclaration &&
                        found != names.end() && !opaqueGlobals.contains(name) &&
                        !node.scopedNames.contains(name) && !node.dependencies.contains(name) &&
                        std::ranges::all_of(found->second, [&](auto i) {
                            return nodes[i].syntax->kind != K::PackageDeclaration;
                        }))
                        continue;
                    const bool retainedUnitBinding=found!=names.end() && found->second.size()==1 &&
                        nodes[found->second.front()].unit==node.unit &&
                        (nodes[found->second.front()].unitType || nodes[found->second.front()].unitSubroutine) &&
                        selected.contains(nodes[found->second.front()].syntax) && node.dependencies.contains(name);
                    if (retainedUnitBinding) continue;
                    const bool restoredImport = !declaredUnitGlobals.contains(name) &&
                        std::ranges::any_of(node.imports,[&](auto i) {
                            return unitImports[i].valid && unitImports[i].exports.contains(name);
                        });
                    if (restoredImport) continue;
                    if (opaqueGlobals.contains(name)) require(false, "opaque-unit-name", name);
                    else if (found == names.end()) require(false, "unavailable-global-name", name);
                    else if (found->second.size() != 1) require(false, "ambiguous-global-name", name);
                    else require(selected.contains(nodes[found->second.front()].syntax),
                                 "unclosed-global-name", name);
                }
                for (const auto& root : node.roots) {
                    // Macro text can be shared by independent native units;
                    // declaration ownership / nominal bindings cannot be merged.
                    if (node.declarationRoots.contains(root))
                        require(rootUnits[root].size() == 1, "shared-unit-root");
                    if (node.syntax->kind == K::PackageDeclaration)
                        require(std::ranges::all_of(rootMembers[root], [&](const auto* member) {
                            return selected.contains(member);
                        }), "mixed-package-root");
                }
                if (!refusal.empty()) {
                    node.reject(refusal, refusedBinding);
                    changed = true;
                }
            }
            if (!changed)
                break;
        }
        // The native CU-declaration import API currently preserves one unit.
        // Omit affected nodes rather than merging namespaces or throwing away
        // independent providers that do not need those imports.
        std::set<size_t> retainedUnits;
        bool importsNeeded=false;
        for (auto i:wanted)
            if (nodes[i].eligible) {
                retainedUnits.insert(nodes[i].unit);
                importsNeeded |= !nodes[i].imports.empty() || nodes[i].unitType || nodes[i].unitSubroutine;
            }
        if (importsNeeded && (retainedUnits.size()>1 || owners.size()>1)) {
            for (auto i:wanted)
                if (nodes[i].eligible && (!nodes[i].imports.empty() || nodes[i].unitType || nodes[i].unitSubroutine))
                    nodes[i].reject("multi-unit-import-context");
            continue;
        }
        auto compilation = std::make_shared<ast::Compilation>(options);
        compilation->retainSourceOwner(sourceOwner);
        compilation->beginTrackingMissingPackageLookups();
        PackageClosure result{compilation, {}, {}, {}, {}};
        result.deferInstanceEdges=isolateNamedUnitDeclarations;
        std::set<const syntax::MemberSyntax*> retainedMembers;
        for (auto i : wanted)
            if (nodes[i].eligible)
                retainedMembers.insert(nodes[i].syntax);
        for (auto i:wanted)
            if (nodes[i].eligible)
                for (auto import:nodes[i].imports)
                    retainedMembers.insert(unitImports[import].syntax);
        std::set<std::string> partialRoots;
        for (auto i : wanted)
            if (nodes[i].eligible)
                for (const auto& root : nodes[i].roots)
                    if (std::ranges::any_of(rootMembers[root], [&](const auto* member) {
                            return !retainedMembers.contains(member);
                        }))
                        partialRoots.insert(root);
        for (size_t u = 0; u < owners.size(); ++u) {
            std::vector<const syntax::MemberSyntax*> selected;
            std::set<std::string> roots;
            for (auto i : wanted) {
                const auto& node = nodes[i];
                if (node.unit == u && node.eligible) {
                    selected.push_back(node.syntax);
                    roots.insert(node.roots.begin(), node.roots.end());
                    if (node.syntax->kind == K::PackageDeclaration)
                        result.packages.push_back(node.name);
                    else if (!node.unitType && !node.unitSubroutine)
                        result.definitions.push_back(node.name);
                }
            }
            if (selected.empty())
                continue;
            for (const auto& import:unitImports)
                if (import.unit==u && retainedMembers.contains(import.syntax)) {
                    selected.push_back(import.syntax);
                    roots.insert(import.roots.begin(),import.roots.end());
                }
            auto tree = syntax::SyntaxTree::selectCompilationUnitMembers(owners[u], selected, true);
            if (!result.tree)
                result.tree = tree;
            compilation->addSyntaxTree(tree);
            const auto& sm = owners[u]->sourceManager();
            for (auto id : tree->getSourceBufferIds()) {
                const auto root = rootPath(sm, SourceLocation(id, 0));
                if (roots.contains(root)) {
                    auto path = sm.getFullPath(id).lexically_normal().generic_string();
                    result.files.insert(path);
                    if (partialRoots.contains(root))
                        result.nativeRemainderFiles.insert(std::move(path));
                }
            }
        }
        if (!result.tree)
            return decline("no-safe-declarations");
        bool errors = false;
        std::set<std::string> rejectedRoots;
        std::set<size_t> rejectedDeclarations;
        const auto& diagnosticSources = owners.front()->sourceManager();
        auto physicalLocation = [&](SourceLocation location) {
            location = diagnosticSources.getFullyExpandedLoc(location);
            return location;
        };
        const auto& semanticDiagnostics = compilation->getSemanticDiagnostics();
        const auto missingPackages = compilation->endTrackingMissingPackageLookups();
        for (const auto& diagnostic : semanticDiagnostics) {
            if (!diagnostic.isError())
                continue;
            errors = true;
            if (!diagnostic.location || diagnostic.location == SourceLocation::NoLocation)
                return decline("unattributed-semantic-error"); // No safe local attribution.
            // Unique declaration ownership permits independent native remainders.
            // Overlapping macro expansions and global contexts stay root-wide.
            const auto point = physicalLocation(diagnostic.location);
            std::vector<size_t> matches;
            for (auto i : wanted) {
                const auto& node = nodes[i];
                if (!node.eligible && !rejectedDeclarations.contains(i))
                    continue;
                const auto range = node.syntax->sourceRange();
                if (!range.start() || !range.end())
                    continue;
                const auto first = physicalLocation(range.start());
                const auto last = physicalLocation(range.end());
                if (point.buffer() == first.buffer() && point.buffer() == last.buffer() &&
                    point.offset() >= first.offset() && point.offset() <= last.offset())
                    matches.push_back(i);
            }
            if (matches.size() == 1) {
                nodes[matches.front()].reject("semantic-error-declaration");
                rejectedDeclarations.insert(matches.front());
                continue;
            }
            const auto path = rootPath(owners.front()->sourceManager(), diagnostic.location);
            bool attributed = rejectedRoots.contains(path);
            for (auto i : wanted) {
                auto& node = nodes[i];
                if (node.eligible && node.roots.contains(path)) {
                    node.reject("semantic-error-root");
                    attributed = true;
                    rejectedRoots.insert(path);
                }
            }
            if (!attributed)
                return decline("unattributed-semantic-error"); // Never guess a declaration.
        }
        if (!errors) {
            std::vector<const syntax::MemberSyntax*> unitDeclarations;
            for (const auto& tree:compilation->getSyntaxTrees())
                for (auto member:tree->root().as<syntax::CompilationUnitSyntax>().members)
                    if (member->kind==K::ClassDeclaration || member->kind==K::TypedefDeclaration ||
                        member->kind==K::FunctionDeclaration || member->kind==K::TaskDeclaration ||
                        member->kind==K::PackageImportDeclaration)
                        unitDeclarations.push_back(member);
            bool mapped=true;
            if (!unitDeclarations.empty())
                for (auto unit:compilation->getRoot().compilationUnits)
                    for (const auto& symbol:unit->members())
                        if (!symbol.name.empty() && symbol.kind!=ast::SymbolKind::Definition &&
                            symbol.kind!=ast::SymbolKind::Package && symbol.location &&
                            symbol.location!=SourceLocation::NoLocation &&
                            !compilation->findCompilationUnitDeclaration(symbol,unitDeclarations))
                            mapped=false;
            if (!mapped) {
                bool removed=false;
                for (auto i:wanted)
                    if (nodes[i].eligible && (nodes[i].unitType || nodes[i].unitSubroutine ||
                                              !nodes[i].imports.empty())) {
                        nodes[i].reject("unit-export-ownership"); removed=true;
                    }
                if (removed) continue;
                return decline("unit-export-ownership");
            }
        }
        if (!errors) {
            if (isolateNamedUnitDeclarations) {
                // A type token of a deferred instance can share a spelling
                // with a lexical lookup. Attribute unproven lexical uses to
                // their declaring nodes before certifying the projection.
                const std::set<std::string_view> retainedDefinitions(result.definitions.begin(),
                                                                     result.definitions.end());
                std::set<std::string_view> collisions;
                for (const auto& [name, declarations] : names)
                    if (!retainedDefinitions.contains(name) &&
                        std::ranges::any_of(declarations, [&](auto candidate) {
                            const auto kind = nodes[candidate].syntax->kind;
                            return kind == K::ModuleDeclaration || kind == K::InterfaceDeclaration ||
                                   kind == K::ProgramDeclaration;
                        }))
                        collisions.insert(name);
                auto proof = proveLocalDefinitionNames(*compilation, collisions, true);
                if (!proof.unprovenDeclarations.empty()) {
                    bool changed = false;
                    for (auto i : wanted) {
                        auto& node = nodes[i];
                        if (!node.eligible)
                            continue;
                        auto blocked = proof.unprovenDeclarations.find(node.syntax);
                        if (blocked == proof.unprovenDeclarations.end())
                            for (auto import : node.imports) {
                                blocked = proof.unprovenDeclarations.find(unitImports[import].syntax);
                                if (blocked != proof.unprovenDeclarations.end())
                                    break;
                            }
                        if (blocked != proof.unprovenDeclarations.end()) {
                            node.reject("unclosed-global-name", blocked->second);
                            changed = true;
                        }
                    }
                    if (!changed)
                        return decline("unattributed-namespace-lookup");
                    continue;
                }
                result.localDefinitionProof = std::move(proof);
            }
            // Native class lookup can speculatively try a package of the same
            // name before resolving a type parameter or class. Unknown guesses
            // are not dependency edges; actual errors were handled above.
            // A known provider that is absent from this projection is different.
            if (std::ranges::any_of(missingPackages, [&](const auto& name) {
                    return names.contains(name);
                }))
                return decline("unclosed-package-dependency");
            result.report = std::make_shared<ScopePreparationReport>();
            for (auto& [key, surface] : wildcardSurfaces)
                if (retainedUnits.contains(key.first))
                    result.nativeWildcardSurfaces.push_back(std::move(surface));
            result.report->candidateDeclarations = wanted.size();
            for (auto i:wanted)
                if (nodes[i].eligible && nodes[i].unitType) ++result.report->preparedUnitTypes;
            for (auto i : wanted)
                if (!nodes[i].eligible)
                    result.report->exclude(nodes[i].refusal, nodes[i].name, nodes[i].refusalBinding);
            return result;
        }
        // Every retry excludes a declaration or an ambiguously attributed root.
        // Propagate dependency rejection before rebuilding a fresh provider;
        // the current native compilation retains remaining declarations and errors.
    }
}

struct MacroLocationProjection {
    SourceLocation invocation;
    SourceLocation originalBase;

    static std::optional<MacroLocationProjection> forBuffer(const SourceManager& sources,
                                                            BufferID buffer) {
        const SourceLocation base(buffer, 0);
        if (!sources.isMacroLoc(base))
            return std::nullopt;
        // SourceManager follows the same original buffer chain at every offset.
        // Each hop adds the current offset to its recorded original location.
        return MacroLocationProjection{sources.getFullyExpandedLoc(base),
                                       sources.getFullyOriginalLoc(base)};
    }
};

struct ProjectedBufferWitness {
    std::optional<MacroLocationProjection> leftMacro, rightMacro;
    bool samePath = false;
};
using ProjectedBufferWitnesses = flat_hash_map<uint64_t, ProjectedBufferWitness>;

bool sameProjectedSyntax(const syntax::SyntaxNode& left, const syntax::SyntaxNode& right,
                         const SourceManager& aSources, const SourceManager& bSources,
                         ProjectedBufferWitnesses& pathMatches,
                         bool relocatedParserDirective = false) {
    if (&left == &right)
        return true;
    if (left.kind != right.kind || left.getChildCount() != right.getChildCount())
        return false;
    // Reuse paths across declarations from this pair of source managers while
    // retaining the expanded/original location and offset checks for each token.
    auto buffers = [&](SourceLocation a, SourceLocation b) -> const ProjectedBufferWitness& {
        const auto key = (uint64_t(a.buffer().getId()) << 32) | b.buffer().getId();
        auto [entry, inserted] = pathMatches.try_emplace(key);
        if (inserted) {
            auto& witness = entry->second;
            witness.leftMacro = MacroLocationProjection::forBuffer(aSources, a.buffer());
            witness.rightMacro = MacroLocationProjection::forBuffer(bSources, b.buffer());
            if (!witness.leftMacro && !witness.rightMacro)
                witness.samePath = aSources.getFullPath(a.buffer()) == bSources.getFullPath(b.buffer());
        }
        return entry->second;
    };
    auto locationMatches = [&](SourceLocation a, SourceLocation b) {
        if (&aSources == &bSources && a == b)
            return true;
        const auto& witness = buffers(a, b);
        // Physical locations are already fully original and expanded. The
        // buffer kind is immutable, so do not acquire four source-manager locks
        // per physical token merely to rediscover this identity projection.
        if (!witness.leftMacro && !witness.rightMacro)
            return (relocatedParserDirective || a.offset() == b.offset()) && witness.samePath;
        // Comparing projected buffers can grow the hash table, so take the
        // projected locations before making another lookup.
        const auto left = witness.leftMacro;
        const auto right = witness.rightMacro;
        auto same = [&](SourceLocation x, SourceLocation y) {
            if (!relocatedParserDirective && x.offset() != y.offset())
                return false;
            return buffers(x, y).samePath;
        };
        return same(left ? left->invocation : a, right ? right->invocation : b) &&
               same(left ? left->originalBase + a.offset() : a,
                    right ? right->originalBase + b.offset() : b);
    };
    for (size_t i = 0; i < left.getChildCount(); ++i) {
        if (auto child = left.childNode(i)) {
            auto other = right.childNode(i);
            if (!other || !sameProjectedSyntax(*child, *other, aSources, bSources,
                                                pathMatches, relocatedParserDirective))
                return false;
        }
        else {
            auto a = left.childToken(i), b = right.childToken(i);
            if (right.childNode(i) || a.kind != b.kind || a.rawText() != b.rawText())
                return false;
            if (!a)
                continue;
            if (!locationMatches(a.location(), b.location()))
                return false;
            auto at = a.trivia(), bt = b.trivia();
            if (at.size() != bt.size()) {
                const auto onlyLeadingNewlines = [](const auto& trivia) {
                    return !trivia.empty() && std::ranges::all_of(trivia, [](const auto& item) {
                        return item.kind == parsing::TriviaKind::EndOfLine &&
                               item.getRawText() == "\n" && !item.getExplicitLocation();
                    });
                };
                // Only the already validated external parser-state directive can
                // move across blank lines. Both forms still begin on a new line.
                if (relocatedParserDirective && a.kind == parsing::TokenKind::Directive &&
                    onlyLeadingNewlines(at) && onlyLeadingNewlines(bt))
                    continue;
                return false;
            }
            for (size_t n = 0; n < at.size(); ++n) {
                if (at[n].kind != bt[n].kind || at[n].getRawText() != bt[n].getRawText())
                    return false;
                auto an = at[n].syntax(), bn = bt[n].syntax();
                if (bool(an) != bool(bn))
                    return false;
                if (an) {
                    // A preceding root's trailing parser-state directive can be
                    // attached to this fixed declaration. Editing that other file
                    // can move the directive without moving any fixed token. Its
                    // spelling, source paths and effective declaration metadata
                    // remain strict witnesses; its byte offset is not a dependency.
                    // Macro, line-map and conditional directives are not admitted.
                    auto parserStateDirective = [](syntax::SyntaxKind kind) {
                        using K = syntax::SyntaxKind;
                        switch (kind) {
                            case K::ResetAllDirective:
                            case K::DefaultNetTypeDirective:
                            case K::TimeScaleDirective:
                            case K::UnconnectedDriveDirective:
                            case K::NoUnconnectedDriveDirective:
                            case K::CellDefineDirective:
                            case K::EndCellDefineDirective:
                                return true;
                            default:
                                return false;
                        }
                    };
                    auto outsideTokenFile = [](const SourceManager& sm,
                                               const syntax::SyntaxNode& directive,
                                               SourceLocation token) {
                        auto path = sm.getFullPath(sm.getFullyExpandedLoc(
                            directive.getFirstToken().location()).buffer());
                        auto tokenPath = sm.getFullPath(sm.getFullyExpandedLoc(token).buffer());
                        return !path.empty() && !tokenPath.empty() && path != tokenPath;
                    };
                    const bool relocate = parserStateDirective(an->kind) &&
                        outsideTokenFile(aSources, *an, a.location()) &&
                        outsideTokenFile(bSources, *bn, b.location());
                    if (!sameProjectedSyntax(*an, *bn, aSources, bSources, pathMatches, relocate))
                        return false;
                }
                // Error-recovery trivia is not a valid provider proof.
                if (!at[n].getSkippedTokens().empty() || !bt[n].getSkippedTokens().empty())
                    return false;
            }
        }
    }
    return true;
}

// Bootstrap only: observe native package queries, including suppressed errors.
// Looking at every A::B token would incorrectly freeze an unrelated package named like a local
// class. Each retry adds at least one uniquely declared package, so the number of
// bindings is bounded by the original unit's package declarations.
std::optional<PackageClosure> packageClosure(const std::shared_ptr<syntax::SyntaxTree>& owner,
                                             std::span<const std::string> seeds,
                                             ast::CompilationOptions options,
                                             std::shared_ptr<const void> sourceOwner) {
    if (owner->root().kind != syntax::SyntaxKind::CompilationUnit ||
        std::ranges::any_of(owner->diagnostics(), [](const auto& d) { return d.isError(); }))
        return std::nullopt;
    const auto& unit = owner->root().as<syntax::CompilationUnitSyntax>();
    std::map<std::string, std::vector<const syntax::MemberSyntax*>> candidates;
    for (auto member : unit.members) {
        if (member->kind == syntax::SyntaxKind::PackageImportDeclaration)
            return std::nullopt; // Compilation-unit import routing needs a separate boundary.
        if (member->kind == syntax::SyntaxKind::PackageDeclaration)
            candidates[std::string(
                           member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText())]
                .push_back(member);
    }
    std::set<std::string> wanted(seeds.begin(), seeds.end());
    for (;;) {
        std::vector<const syntax::MemberSyntax*> selected;
        for (const auto& name : wanted) {
            auto found = candidates.find(name);
            if (found == candidates.end() || found->second.size() != 1)
                return std::nullopt;
            selected.push_back(found->second.front());
        }
        auto tree = syntax::SyntaxTree::selectCompilationUnitMembers(owner, selected);
        // A package-only owner cannot bind virtual interface definitions. Keep
        // their existing whole-prefix route without speculatively binding a
        // large package graph that must then be bound again on fallback.
        if (!tree->getMetadata().virtualInterfaceTypes.empty())
            return std::nullopt;
        auto compilation = std::make_shared<ast::Compilation>(options);
        compilation->retainSourceOwner(sourceOwner);
        compilation->beginTrackingMissingPackageLookups();
        compilation->addSyntaxTree(tree);
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        bool added = false;
        for (const auto& name : compilation->endTrackingMissingPackageLookups()) {
            auto found = candidates.find(name);
            if (found == candidates.end())
                continue;
            if (found->second.size() != 1)
                return std::nullopt;
            added |= wanted.emplace(name).second;
        }
        if (added)
            continue;
        if (std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }))
            return std::nullopt;

        auto& sources = owner->sourceManager();
        auto rootPath = [&](SourceLocation location) {
            location = sources.getFullyExpandedLoc(location);
            return sources.getFullPath(location.buffer()).lexically_normal().generic_string();
        };
        std::set<std::string> roots, knownRoots;
        for (auto id : owner->getSourceBufferIds())
            if (sources.isFileLoc(SourceLocation(id, 0)) && !sources.getFullPath(id).empty())
                knownRoots.emplace(sources.getFullPath(id).lexically_normal().generic_string());
        for (auto member : selected) {
            roots.emplace(rootPath(member->getFirstToken().location()));
            roots.emplace(rootPath(member->getLastToken().location()));
            visitDeclarationOrigins(*member, [&](SourceLocation location) {
                auto expanded = rootPath(location);
                if (knownRoots.contains(expanded))
                    roots.emplace(std::move(expanded));
                auto path = rootPath(sources.getFullyOriginalLoc(location));
                if (knownRoots.contains(path))
                    roots.emplace(std::move(path));
            });
        }
        // Whole-file query routing remains valid only when these physical roots
        // contain no unselected siblings. Mixed files await location projection.
        for (auto member : unit.members) {
            if (member->kind == syntax::SyntaxKind::EmptyMember ||
                std::ranges::find(selected, member) != selected.end())
                continue;
            if (roots.contains(rootPath(member->getFirstToken().location())) ||
                roots.contains(rootPath(member->getLastToken().location())))
                return std::nullopt;
        }
        PackageClosure result{std::move(compilation), std::move(tree), {}, {}};
        for (auto member : result.tree->root().as<syntax::CompilationUnitSyntax>().members)
            result.packages.emplace_back(
                member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText());
        for (auto id : owner->getSourceBufferIds())
            if (roots.contains(rootPath(SourceLocation(id, 0)))) {
                const auto& path = sources.getFullPath(id);
                if (!path.empty())
                    result.files.emplace(path.lexically_normal().generic_string());
            }
        return result;
    }
}
} // namespace

struct ProjectedNamespaceProviderIndex {
    using Metadata = std::unordered_map<const syntax::SyntaxNode*,
                                        const parsing::ParserMetadata::Node*>;
    using Position = std::pair<std::filesystem::path, size_t>;
    struct UnitDeclaration {
        const syntax::SyntaxNode* node;
        const syntax::SyntaxTree* tree;
        BufferID source;
        BufferID includeRoot;
    };
    struct Definition {
        const ast::Symbol* symbol;
        BufferID source;
    };
    std::unordered_map<const syntax::SyntaxNode*, const syntax::SyntaxTree*> owners;
    Metadata metadata;
    std::vector<UnitDeclaration> declarations;
    std::map<Position, size_t> positions;
    // Names are backed by the frozen library's ordered definitions vector.
    std::unordered_map<std::string_view, Definition> definitions;

    const Definition* findDefinition(std::string_view name) const {
        auto found = definitions.find(name);
        return found == definitions.end() ? nullptr : &found->second;
    }

    static void addMetadata(Metadata& index, const syntax::SyntaxTree& tree) {
        for (const auto& [declaration, metadata] : tree.getMetadata().nodeMeta)
            index.try_emplace(declaration, &metadata);
    }

    ProjectedNamespaceProviderIndex(ast::Compilation& compilation,
                                   std::span<const std::string> definitionNames) {
        if (!definitionNames.empty()) {
            definitions.reserve(definitionNames.size());
            const auto& root = compilation.getRoot();
            const auto* sources = compilation.getSourceManager();
            for (const auto& name : definitionNames) {
                const auto* symbol = compilation.tryGetDefinition(name, root).definition;
                const auto source = symbol ? sources->getFullyExpandedLoc(symbol->location).buffer()
                                           : BufferID{};
                definitions.try_emplace(name, Definition{symbol, source});
            }
        }
        flat_hash_map<BufferID, BufferID> includeRoots;
        for (const auto& tree : compilation.getSyntaxTrees()) {
            // A projected tree can retain metadata from another view of the
            // same unit. First metadata and lexical owner are indexed separately.
            addMetadata(metadata, *tree);
            if (tree->root().kind != syntax::SyntaxKind::CompilationUnit)
                continue;
            const auto& sources = *compilation.getSourceManager();
            for (const auto* member : tree->root().as<syntax::CompilationUnitSyntax>().members) {
                owners.try_emplace(member, tree.get());
                using K = syntax::SyntaxKind;
                switch (member->kind) {
                    case K::PackageImportDeclaration:
                    case K::ClassDeclaration:
                    case K::TypedefDeclaration:
                    case K::FunctionDeclaration:
                    case K::TaskDeclaration:
                        break;
                    default:
                        continue;
                }
                const auto location = sources.getFullyExpandedLoc(
                    member->getFirstToken().location());
                const auto source = location.buffer();
                auto [root, inserted] = includeRoots.try_emplace(source, source);
                if (inserted) {
                    auto entry = source;
                    while (auto parent = sources.getIncludedFrom(entry))
                        entry = sources.getFullyExpandedLoc(parent).buffer();
                    root->second = entry;
                }
                // Position lookup preserves the first match. Absence checks
                // still visit every declaration in compilation order.
                positions.try_emplace(Position{sources.getFullPath(source),
                                               location.offset()}, declarations.size());
                declarations.push_back({member, tree.get(), source, root->second});
            }
        }
    }

    size_t chargedBytes() const {
        auto hashBytes = [](const auto& table) {
            return table.bucket_count() * sizeof(void*) +
                   table.size() * (sizeof(typename std::decay_t<decltype(table)>::value_type) +
                                   2 * sizeof(void*));
        };
        size_t bytes = sizeof(*this) + hashBytes(owners) + hashBytes(metadata) +
                       hashBytes(definitions) +
                       declarations.capacity() * sizeof(UnitDeclaration);
        for (const auto& entry : positions)
            bytes += sizeof(entry) + 4 * sizeof(void*) +
                     entry.first.first.native().capacity() * sizeof(std::filesystem::path::value_type);
        return bytes;
    }
};

namespace {
struct NamespaceSyntaxProof {
    flat_hash_set<const syntax::SyntaxTree*> verifiedTrees;
    size_t completedTreeCount = 0;
    size_t reusedComparisons = 0;
};

bool checkTrustedLibraryNamespace(const TrustedUvmLibrary& library, const SourceManager& sources,
                                  std::span<const std::shared_ptr<syntax::SyntaxTree>> trees,
                                  NamespaceSyntaxProof& syntaxProof, std::string_view* refusal) {
    if (refusal) *refusal = {};
    auto decline = [&](std::string_view category) {
        if (refusal) *refusal = category;
        return false;
    };
    std::set<std::string_view> seenDefinitions;
    std::set<const syntax::SyntaxNode*> seenUnitDeclarations;
    ProjectedBufferWitnesses projectedPaths;
    std::optional<flat_hash_set<std::string_view>> fixedPackages, fixedDefinitions;
    auto isFixedName = [&](std::string_view name, bool package) {
        const auto& names = package ? library.packages : library.definitions;
        if (names.size() <= 1)
            return !names.empty() && names.front() == name;
        auto& lookup = package ? fixedPackages : fixedDefinitions;
        if (!lookup) {
            auto& index = lookup.emplace();
            index.reserve(names.size());
            for (const auto& fixed : names)
                index.emplace(fixed);
        }
        return lookup->contains(name);
    };
    std::map<std::string_view, const syntax::SyntaxNode*> currentBindingPackages;
    std::map<std::string_view, bool> nativeWildcardWitnesses;
    std::optional<std::unordered_map<std::string_view, const syntax::ModuleDeclarationSyntax*>>
        currentWildcardPackages;
    bool usedLocalBindingProof = false;
    std::map<const syntax::SyntaxTree*, const syntax::SyntaxTree*> unitCorrespondence;
    std::optional<ProjectedNamespaceProviderIndex::Metadata> currentMetadata;
    std::optional<ProjectedNamespaceProviderIndex> localProviderIndex;
    const syntax::SyntaxTree* currentTree = nullptr;
    bool currentTreeVerified = false;
    auto bindUnit = [&](const syntax::SyntaxTree* provider) {
        auto [found, inserted] = unitCorrespondence.emplace(provider, currentTree);
        return inserted || found->second == currentTree || decline("compilation-unit-context");
    };
    auto getProviderUnits = [&]() -> const ProjectedNamespaceProviderIndex& {
        if (library.projectedNamespaceIndex)
            return *library.projectedNamespaceIndex;
        if (!localProviderIndex)
            localProviderIndex.emplace(*library.compilation, library.definitions);
        return *localProviderIndex;
    };
    auto matchesNativeWildcard = [&](std::string_view name) {
        auto [witness, inserted] = nativeWildcardWitnesses.try_emplace(name, false);
        if (!inserted)
            return witness->second;
        auto original = std::ranges::lower_bound(library.nativeWildcardPackages, name, {},
            [](const auto* declaration) { return declaration->header->name.valueText(); });
        if (original == library.nativeWildcardPackages.end() ||
            (*original)->header->name.valueText() != name)
            return false;
        if (!currentWildcardPackages) {
            auto& packages = currentWildcardPackages.emplace();
            for (const auto& tree : trees) {
                if (tree->root().kind != syntax::SyntaxKind::CompilationUnit)
                    continue;
                for (auto member : tree->root().as<syntax::CompilationUnitSyntax>().members) {
                    if (member->kind != syntax::SyntaxKind::PackageDeclaration)
                        continue;
                    const auto& declaration = member->as<syntax::ModuleDeclarationSyntax>();
                    auto [it, unique] =
                        packages.emplace(declaration.header->name.valueText(), &declaration);
                    if (!unique)
                        it->second = nullptr; // Duplicate packages can change native exports.
                }
            }
        }
        auto current = currentWildcardPackages->find(name);
        if (current != currentWildcardPackages->end() && current->second)
            witness->second = *original == current->second || sameProjectedSyntax(
                **original, *current->second, *library.compilation->getSourceManager(), sources,
                projectedPaths);
        return witness->second;
    };
    auto compatible = [&](const syntax::SyntaxNode& member) {
        const bool package = member.kind == syntax::SyntaxKind::PackageDeclaration;
        const bool definition = member.kind == syntax::SyntaxKind::ModuleDeclaration ||
                                member.kind == syntax::SyntaxKind::InterfaceDeclaration ||
                                member.kind == syntax::SyntaxKind::ProgramDeclaration;
        if (!package && !definition) {
            if ((library.definitions.empty() && !library.hasUnitDeclarations) ||
                member.kind == syntax::SyntaxKind::EmptyMember ||
                member.kind == syntax::SyntaxKind::BindDirective)
                return true; // Bind effects are resolved in the current consumer, not its lexical
                             // namespace.
            // Imported definitions keep their provider compilation-unit scope.
            // A later mutable $unit function / type / variable / import can be
            // visible in native single-unit binding but absent from that scope.
            // Lazy bodies prevent proving the absence of every such dependency.
            if (library.projectedDefinitions) {
                const auto& units = getProviderUnits();
                if (!units.positions.empty()) {
                    const auto point = sources.getFullyExpandedLoc(member.getFirstToken().location());
                    auto found = units.positions.find({sources.getFullPath(point.buffer()),
                                                       point.offset()});
                    if (found != units.positions.end()) {
                        const auto& declaration = units.declarations[found->second];
                        const auto* original = declaration.node;
                        const auto& providerSources = *library.compilation->getSourceManager();
                        if (currentTreeVerified)
                            ++syntaxProof.reusedComparisons;
                        else if (!sameProjectedSyntax(*original, member, providerSources, sources,
                                                      projectedPaths))
                            return decline(original->kind == syntax::SyntaxKind::PackageImportDeclaration
                                ? "unit-import-syntax" : "unit-type-syntax");
                        if (!bindUnit(declaration.tree))
                            return false;
                        seenUnitDeclarations.insert(original);
                        return true;
                    }
                }
            }
            if (library.projectedDefinitions) {
                using K=syntax::SyntaxKind;
                switch (member.kind) {
                    case K::DataDeclaration: case K::ParameterDeclarationStatement:
                    case K::TypedefDeclaration: case K::ForwardTypedefDeclaration:
                    case K::ClassDeclaration: case K::FunctionDeclaration: case K::TaskDeclaration: {
                        // A token superset also covers deferred class bodies,
                        // enum exports and declarations with several names.
                        // Ambient constructs and DPI's C namespace stay separate.
                        auto touches=[&](auto&& self,const syntax::SyntaxNode& node)->bool {
                            for (size_t i=0;i<node.getChildCount();++i) {
                                if (auto child=node.childNode(i)) {
                                    if (self(self,*child)) return true;
                                }
                                else if (auto token=node.childToken(i);
                                    token && token.kind==parsing::TokenKind::Identifier &&
                                    std::ranges::binary_search(library.unitLookupNames,token.valueText()))
                                    return true;
                            }
                            return false;
                        };
                        if (!touches(touches,member)) return true;
                        return decline("mutable-unit-binding");
                    }
                    default: break;
                }
            }
            if (member.kind == syntax::SyntaxKind::DPIImport) {
                const auto& name = *member.as<syntax::DPIImportSyntax>().method->name;
                if (name.kind == syntax::SyntaxKind::IdentifierName) {
                    const auto value =
                        name.as<syntax::IdentifierNameSyntax>().identifier.valueText();
                    const auto cName =
                        member.as<syntax::DPIImportSyntax>().c_identifier.valueText();
                    if (!std::ranges::binary_search(library.unitLookupNames, value) &&
                        (cName.empty() ||
                         !std::ranges::binary_search(library.unitLookupNames, cName)) &&
                        !std::ranges::binary_search(library.unitDpiCNames,
                                                    cName.empty() ? value : cName))
                        return true; // Cannot change any fixed SV or C import binding.
                }
            }
            if (member.kind == syntax::SyntaxKind::PackageImportDeclaration) {
                if (library.projectedDefinitions) {
                    bool unrelated = true;
                    for (auto item : member.as<syntax::PackageImportDeclarationSyntax>().items)
                        unrelated &= item->item.kind != parsing::TokenKind::Star &&
                                     !std::ranges::binary_search(library.unitLookupNames,
                                                                item->item.valueText());
                    if (unrelated)
                        return true;
                }
                bool safe = true;
                for (auto item : member.as<syntax::PackageImportDeclarationSyntax>().items) {
                    auto name = item->package.valueText();
                    if (item->item.kind == parsing::TokenKind::Star)
                        safe &= std::ranges::find(library.safeUnitWildcardImports, name) !=
                                library.safeUnitWildcardImports.end() ||
                                (!library.nativeWildcardPackages.empty() && matchesNativeWildcard(name));
                    else
                        safe &= library.compilation->getPackage(name) &&
                                !std::ranges::binary_search(library.unitLookupNames,
                                                            item->item.valueText());
                }
                if (safe)
                    return true;
                if (library.projectedDefinitions)
                    return decline("mutable-unit-binding");
            }
            const auto location = sources.getFullyExpandedLoc(member.getFirstToken().location());
            const auto path = sources.getFullPath(location.buffer()).lexically_normal();
            const bool fixed = !path.empty() && library.files.contains(path.generic_string());
            return fixed || decline("mutable-unit-binding");
        }
        const auto& declaration = member.as<syntax::ModuleDeclarationSyntax>();
        const auto name = declaration.header->name.valueText();
        const bool projectedDefinition = library.projectedDefinitions && definition;
        const auto* projected = projectedDefinition ? getProviderUnits().findDefinition(name)
                                                    : nullptr;
        if (projectedDefinition ? !projected : !isFixedName(name, package)) {
            if (definition && std::ranges::binary_search(library.locallyBoundDefinitionNames, name)) {
                usedLocalBindingProof = true;
                return true;
            }
            return (definition &&
                    (std::ranges::binary_search(library.deferredDefinitionNames, name) ||
                     std::ranges::binary_search(library.definitionIndependentNames, name))) ||
                   !library.projectedDefinitions ||
                   !std::ranges::binary_search(library.unitLookupNames, name) ||
                   decline("unclosed-global-name");
        }
        if (package && std::ranges::binary_search(library.localBindingPackages, name)) {
            auto [it, inserted] = currentBindingPackages.emplace(name, &member);
            if (!inserted)
                it->second = nullptr;
        }
        const ast::Symbol* original = nullptr;
        if (package)
            original = library.compilation->getPackage(name);
        else if (projected)
            original = projected->symbol;
        else
            original = library.compilation->tryGetDefinition(name, library.compilation->getRoot())
                           .definition;
        if (!original)
            return decline("missing-provider-declaration");
        const auto* ownerSources = library.compilation->getSourceManager();
        const bool verifiedDefinition = projectedDefinition && currentTreeVerified;
        if (!verifiedDefinition && original->getSyntax() != &member) {
            const auto& provider = ownerSources->getFullPath(
                projected ? projected->source :
                            ownerSources->getFullyExpandedLoc(original->location).buffer());
            const auto& current = sources.getFullPath(
                sources.getFullyExpandedLoc(declaration.header->name.location()).buffer());
            if (current.empty() || current != provider)
                return decline("provider-path-conflict");
        }
        if (library.projectedDefinitions) {
            const auto& units = getProviderUnits().owners;
            auto owner = units.find(original->getSyntax());
            if (owner == units.end())
                return decline("provider-metadata");
            if (!bindUnit(owner->second))
                return false;
        }
        if (projectedDefinition) {
            if (!seenDefinitions.insert(name).second)
                return decline("duplicate-projected-definition");
            if (verifiedDefinition) {
                ++syntaxProof.reusedComparisons;
                return true;
            }
            const auto* providerDeclaration = original->getSyntax();
            if (!providerDeclaration || !currentTree)
                return decline("provider-metadata");
            const auto& providerMetadata = getProviderUnits().metadata;
            if (!currentMetadata)
                ProjectedNamespaceProviderIndex::addMetadata(currentMetadata.emplace(),
                                                             *currentTree);
            auto before = providerMetadata.find(providerDeclaration);
            auto after = currentMetadata->find(&declaration);
            if (before == providerMetadata.end() || after == currentMetadata->end())
                return decline("provider-metadata");
            const auto& a = *before->second;
            const auto& b = *after->second;
            if (a.defaultNetType != b.defaultNetType || a.unconnectedDrive != b.unconnectedDrive ||
                a.cellDefine != b.cellDefine || a.timeScale != b.timeScale)
                return decline("parser-context");
            if (!sameProjectedSyntax(*providerDeclaration, member, *ownerSources, sources,
                                     projectedPaths))
                return decline("projected-syntax");
        }
        return true;
    };
    for (const auto& tree : trees) {
        currentTree = tree.get();
        currentTreeVerified = syntaxProof.verifiedTrees.contains(currentTree);
        currentMetadata.reset();
        const auto& root = tree->root();
        if (root.kind == syntax::SyntaxKind::CompilationUnit) {
            for (auto member : root.as<syntax::CompilationUnitSyntax>().members)
                if (!compatible(*member)) {
                    if (std::getenv("SLANG_SCOPE_NAMESPACE_TRACE")) {
                        auto location = sources.getFullyExpandedLoc(
                            member->getFirstToken().location());
                        std::fprintf(stderr, "scope-unit-decline: %s %s\n",
                                     std::string(syntax::toString(member->kind)).c_str(),
                                     sources.getFullPath(location.buffer()).string().c_str());
                    }
                    return false;
                }
        }
        else if (!compatible(root)) {
            if (std::getenv("SLANG_SCOPE_NAMESPACE_TRACE")) {
                auto location = sources.getFullyExpandedLoc(root.getFirstToken().location());
                std::fprintf(stderr, "scope-root-decline: %s %s\n",
                             std::string(syntax::toString(root.kind)).c_str(),
                             sources.getFullPath(location.buffer()).string().c_str());
            }
            return false;
        }
        // The full namespace can still be refused after this unit. Its local
        // declaration checks have already finished and remain reusable.
        ++syntaxProof.completedTreeCount;
    }
    if (usedLocalBindingProof) {
        const auto& ownerSources = *library.compilation->getSourceManager();
        for (auto name : library.localBindingPackages) {
            auto current = currentBindingPackages.find(name);
            const auto* original = library.compilation->getPackage(name)->getSyntax();
            if (current == currentBindingPackages.end() || !current->second ||
                (original != current->second &&
                 !sameProjectedSyntax(*original, *current->second, ownerSources, sources,
                                      projectedPaths)))
                return decline("local-binding-package-context");
        }
    }
    if (library.projectedDefinitions) {
        const auto& providerSources = *library.compilation->getSourceManager();
        const auto& provider = getProviderUnits();
        std::optional<std::unordered_set<std::filesystem::path>> currentPaths;
        auto hasCurrentPath = [&](const std::filesystem::path& path) {
            if (!currentPaths) {
                auto& paths = currentPaths.emplace();
                for (const auto& tree : trees)
                    for (auto id : tree->getSourceBufferIds())
                        paths.insert(sources.getFullPath(id));
            }
            return currentPaths->contains(path);
        };
        for (const auto& declaration : provider.declarations) {
            if (seenUnitDeclarations.contains(declaration.node))
                continue;
            if (hasCurrentPath(providerSources.getFullPath(declaration.source)) ||
                (declaration.includeRoot != declaration.source &&
                 hasCurrentPath(providerSources.getFullPath(declaration.includeRoot))))
                return decline(declaration.node->kind == syntax::SyntaxKind::PackageImportDeclaration
                    ? "missing-current-unit-import" : "missing-current-unit-type");
        }
        // A direct provider import may precede adding consumer-only syntax.
        // Require the declaration when its physical input is actually present;
        // this also catches an earlier mutable conditional removing that module.
        for (const auto& name : library.definitions) {
            if (seenDefinitions.contains(name))
                continue;
            const auto* definition = provider.findDefinition(name);
            if (!definition || !definition->symbol)
                return decline("missing-provider-declaration");
            if (hasCurrentPath(providerSources.getFullPath(definition->source)))
                return decline("missing-current-definition");
        }
    }
    return true;
}
} // namespace

bool trustedLibraryNamespaceMatches(const TrustedUvmLibrary& library, const SourceManager& sources,
                                    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees,
                                    std::string_view* refusal) {
    NamespaceSyntaxProof syntaxProof;
    return checkTrustedLibraryNamespace(library, sources, trees, syntaxProof, refusal);
}

bool cachedTrustedLibraryNamespaceMatches(
    const TrustedUvmImport& setting, const SourceManager& sources,
    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees, std::string_view* refusal) {
    const auto& library = *setting.library;
    auto owner = setting.sourceOwner.lock();
    if (!owner)
        return trustedLibraryNamespaceMatches(library, sources, trees, refusal);
    NamespaceSyntaxProof syntaxProof;
    {
        std::lock_guard lock(library.namespaceWitnessMutex);
        auto& witnesses = library.namespaceWitnesses;
        std::erase_if(witnesses, [](const auto& entry) {
            return entry.sourceOwner.expired() ||
                   (!entry.trees.empty() && std::ranges::all_of(
                       entry.trees, [](const auto& tree) { return tree.expired(); }));
        });
        const TrustedUvmLibrary::NamespaceWitness* previous = nullptr;
        for (const auto& entry : witnesses | std::views::reverse) {
            if (entry.sources != &sources || entry.sourceOwner.owner_before(owner) ||
                owner.owner_before(entry.sourceOwner))
                continue;
            if (std::ranges::equal(entry.trees, trees, [](const auto& oldTree, const auto& tree) {
                    return oldTree.lock() == tree;
                })) {
                ++library.namespaceWitnessHits;
                if (refusal)
                    *refusal = entry.refusal;
                return entry.compatible;
            }
            if (library.projectedDefinitions && !previous && entry.completedTreeCount)
                previous = &entry;
        }
        if (previous) {
            for (size_t i = 0; i < previous->completedTreeCount; ++i)
                if (const auto tree = previous->trees[i].lock())
                    syntaxProof.verifiedTrees.insert(tree.get());
        }
    }
    std::string_view reason;
    const bool compatible = checkTrustedLibraryNamespace(library, sources, trees, syntaxProof,
                                                          &reason);
    ++library.namespaceWitnessBuilds;
    if (syntaxProof.reusedComparisons)
        library.projectedSyntaxReuseCount += syntaxProof.reusedComparisons;
    TrustedUvmLibrary::NamespaceWitness entry{
        owner, &sources, {}, syntaxProof.completedTreeCount, compatible, reason};
    entry.trees.reserve(trees.size());
    for (const auto& tree : trees)
        entry.trees.emplace_back(tree);
    {
        std::lock_guard lock(library.namespaceWitnessMutex);
        // Only a few full / shallow views coexist. Bound bookkeeping even when
        // a client retains many old trees; eviction merely repeats the proof.
        if (library.namespaceWitnesses.size() >= 8)
            library.namespaceWitnesses.erase(library.namespaceWitnesses.begin());
        library.namespaceWitnesses.push_back(std::move(entry));
    }
    if (refusal)
        *refusal = reason;
    return compatible;
}

bool ServerDriver::hasCompatibleTrustedNamespace() const {
    const auto setting = options.get<TrustedUvmImport>();
    if (!setting || !setting->library)
        return true;
    std::span<const std::shared_ptr<syntax::SyntaxTree>> trees = m_currentConfiguredTrees;
    const bool current = m_configuredUnitRevision == m_snapshotRevision &&
        std::ranges::equal(m_configuredUnits, trees, [&](const auto& unit, const auto& tree) {
            return unit->isNativeCompilationUnit() && !unit->m_includeCompilation &&
                   unit->getCachedSyntaxTree() == tree && hasValidBuffers(sm, tree);
        });
    std::vector<std::shared_ptr<syntax::SyntaxTree>> refreshedTrees;
    if (!current) {
        // An edited input or deferred include view still needs the normal
        // per-unit lookup / SourceLoader replay before comparing namespaces.
        refreshedTrees.reserve(m_configuredUnits.size());
        for (const auto& unit : m_configuredUnits)
            refreshedTrees.push_back(unit->getSyntaxTree());
        trees = refreshedTrees;
    }
    if (m_trustedNamespaceWitness &&
        m_trustedNamespaceWitness->library.lock() == setting->library &&
        m_trustedNamespaceWitness->units.size() == trees.size()) {
        bool same = true;
        for (size_t i = 0; i < trees.size(); ++i)
            same &= m_trustedNamespaceWitness->units[i].lock() == trees[i];
        if (same)
            return m_trustedNamespaceWitness->compatible;
    }
    // The import checks the ordered set of configured units together. A name
    // collision and the fixed package that proves its local binding may occur
    // in different units.
    TrustedNamespaceWitness witness{setting->library, {},
        cachedTrustedLibraryNamespaceMatches(*setting, sm, trees)};
    witness.units.reserve(trees.size());
    for (const auto& tree : trees)
        witness.units.emplace_back(tree);
    const bool compatible = witness.compatible;
    m_trustedNamespaceWitness = std::move(witness);
    return compatible;
}

// A module reached from the selected top must have a declaration in this
// ordinary unit. Roots that are named only by their own declarations and
// instantiated by explicit top options cannot be reached as descendants.
static std::optional<FrozenSourcePlans> boundWholeTopScope(
    const std::shared_ptr<syntax::SyntaxTree>& tree, const ast::RootSymbol& root,
    const ast::InstanceSymbol& top, size_t checkpointRoots) {
    using K = syntax::SyntaxKind;
    const auto& metadata = tree->getMetadata();
    const auto* unit = tree->root().as_if<syntax::CompilationUnitSyntax>();
    if (!unit || metadata.hasBindDirectives || metadata.hasDefparams || tree->isLibraryUnit ||
        tree->getSourceLibrary() || top.resolvedConfig ||
        std::ranges::any_of(unit->members, [](auto* node) {
            return node->kind == K::ConfigDeclaration;
        }))
        return {};

    std::vector<std::string> lower{std::string(top.getDefinition().name)};
    for (const auto& member : top.body.members())
        if (const auto* child = member.as_if<ast::InstanceSymbol>();
            child && child->getDefinition().definitionKind == ast::DefinitionKind::Module)
            lower.emplace_back(child->getDefinition().name);
    const auto sortUnique = [](auto& names) {
        std::ranges::sort(names);
        names.erase(std::unique(names.begin(), names.end()), names.end());
    };
    sortUnique(lower);
    const auto resolved = [](const FrozenSourcePlans& plans) {
        return plans.units.size() == 1 && std::ranges::all_of(
            plans.selections, [](const auto& selection) { return selection.resolved; });
    };
    const auto units = std::span(&tree, 1);
    auto plan = planFrozenSources(units, {}, lower);
    if (!resolved(plan) || (checkpointRoots && checkpointRoots != plan.units.front().frozenRootCount))
        return {};

    flat_hash_map<std::string_view, size_t> otherTops;
    for (const auto* other : root.topInstances)
        if (other != &top)
            otherTops.try_emplace(other->name, 0);
    if (!otherTops.empty()) {
        SmallVector<const syntax::SyntaxNode*, 64> pending{&tree->root()};
        while (!pending.empty()) {
            const auto* node = pending.back();
            pending.pop_back();
            if (auto preview = node->previewNode())
                pending.push_back(preview);
            for (size_t i = 0; i < node->getChildCount(); ++i) {
                if (auto child = node->childNode(i))
                    pending.push_back(child);
                else if (auto token = node->childToken(i);
                         token && token.kind == parsing::TokenKind::Identifier) {
                    if (auto found = otherTops.find(token.valueText()); found != otherTops.end())
                        ++found->second;
                }
            }
        }
    }
    std::vector<std::string> upper;
    for (const auto& [declaration, _] : metadata.nodeMeta) {
        if (declaration->kind != K::ModuleDeclaration)
            continue;
        const auto name = declaration->header->name.valueText();
        const auto other = otherTops.find(name);
        if (other == otherTops.end() || other->second != 1)
            upper.emplace_back(name);
    }
    sortUnique(upper);
    const auto all = planFrozenSources(units, {}, upper);
    if (!resolved(all) || all.units.front().roots != plan.units.front().roots ||
        all.units.front().frozenRootCount != plan.units.front().frozenRootCount)
        return {};
    return plan;
}

bool ServerDriver::prepareScopeLibrary(
    const std::shared_ptr<syntax::SyntaxTree>& initialCheckpointTree, size_t initialCheckpointRoots,
    bool allowNativePlan) {
    if (m_trustedScopes) {
        m_scopePreparationReport = m_trustedScopes->preparationReport;
        options.set(TrustedUvmImport{m_trustedScopes, m_driverOwner->getSourceOwner()});
        if (m_scopeBodies)
            options.set(ScopeBodyImport{m_scopeBodies, driver.sourceLoader.getLibraryOwner()});
        m_scopeReason = "retained fixed package semantic generation";
        return true;
    }
    auto report = std::make_shared<ScopePreparationReport>();
    m_scopePreparationReport = report;
    std::shared_ptr<ast::Compilation> reusableNativePlan;
    auto decline = [&](std::string reason, std::string_view category = "preparation-context") {
        if (reusableNativePlan)
            m_declinedScopePlan = std::move(reusableNativePlan);
        report->decline(category);
        m_scopeReason = std::move(reason);
        return false;
    };
    auto describeError = [&](std::string reason, const Diagnostic& error) {
        reason += "; native analysis; first error: ";
        if (error.location.valid() && error.location != SourceLocation::NoLocation) {
            const auto location = sm.getFullyOriginalLoc(error.location);
            reason += sm.getFullPath(location.buffer()).string() + ":" +
                      std::to_string(sm.getLineNumber(location)) + ": ";
        }
        return reason + diagEngine.formatMessage(error);
    };
    auto declineError = [&](std::string reason, const Diagnostic& error) {
        return decline(describeError(std::move(reason), error), "native-error");
    };
    const auto config = m_config.frozenSources.value().value_or(Config::FrozenSourcesConfig{});
    if (m_config.experimentalFrozenSources.value() ||
        m_config.experimentalMethodScopeOverlay.value())
        return decline("scope semantics cannot combine with certified syntax or method overlays", "incompatible-experiment");
    const auto limit = m_config.scopeSemanticBudgetMiB();
    if (limit && (!*limit || *limit > 512))
        return decline("frozenSources.maxMiB is zero or outside 1..512; using native analysis",
                       "budget");
    auto modules = config.modules.value();
    const auto unresolvedScope = [](const FrozenSourcePlans& plans) {
        return std::ranges::find_if(plans.selections, [](const auto& entry) {
            return !entry.resolved;
        });
    };
    const auto declineScope = [&](const auto& unresolved) {
        return decline("fixed scope selection " +
                           (unresolved.module.empty() ? unresolved.package : unresolved.module) +
                           ": " + unresolved.reason,
                       "unresolved-scope-selection");
    };
    if (allowNativePlan && isCooperativeAnalysisEnabled() &&
        options.getOrDefault<ast::CompilationOptions>().errorLimit == 0 &&
        !config.instances.value().empty() && (!config.packages.value().empty() || !modules.empty()) &&
        std::ranges::all_of(config.instances.value(), [&](const auto& path) {
            return path.find('.') == std::string::npos &&
                   std::ranges::find(driver.options.topModules, path) != driver.options.topModules.end();
        })) {
        auto declared = planFrozenSources(driver.syntaxTrees, config.packages.value(), modules);
        if (auto unresolved = unresolvedScope(declared); unresolved != declared.selections.end()) {
            // The failed declaration rules out a provider. Finish the
            // hierarchy report from the native model before publishing it.
            m_finishScopeHierarchyFromModel = true;
            return declineScope(*unresolved);
        }
    }
    bool contextualInitial = false;
    std::shared_ptr<ast::Compilation> planning;
    auto preparePlanning = [&] {
        if (!planning) {
            planning = std::make_shared<ast::Compilation>(options);
            if (allowNativePlan)
                planning->retainSourceOwner(driver.getSourceOwner());
            for (const auto& tree : driver.syntaxTrees)
                planning->addSyntaxTree(tree);
        }
    };
    auto recordContextualTop = [&](const ast::InstanceSymbol& instance) {
        // Contextual or open types keep the reconstructed-owner route.
        for (auto parameter : instance.body.getParameters())
            if (auto type = parameter->symbol.as_if<ast::TypeParameterSymbol>())
                contextualInitial |= !ClosedTypeContext{}.add(
                    type->targetType.getType()).has_value();
    };
    auto resolveInstances = [&] {
        if (config.instances.value().empty())
            return true;
        // A clean refusal can hand the original native graph to the configured
        // compilation. A successful provider keeps only the value selectors.
        try {
            preparePlanning();
            FrozenInstanceCache selection(config.instances.value(), 0, sm, {});
            std::vector<const ast::InstanceSymbol*> resolvedInstances;
            resolvedInstances.reserve(config.instances.value().size());
            bool onlyDirectPaths = false;
            selection.commitSelections(selection.prepareSelections(
                *planning, {}, [&](const ast::InstanceSymbol& instance) {
                    resolvedInstances.push_back(&instance);
                }, /*deferLeafElaboration=*/true, allowNativePlan ? &onlyDirectPaths : nullptr));
            m_scopeInstanceSelections = selection.selections();
            for (auto& item : m_scopeInstanceSelections) {
                if (!item.resolved || item.modules.empty()) {
                    if (onlyDirectPaths && !planning->hasFatalErrors())
                        m_declinedScopePlan = std::move(planning);
                    return decline(
                        "fixed RTL selection does not resolve to a canonical module subtree: " +
                        item.instance, "unresolved-hierarchy-selection");
                }
                item.reason = "fixed definition closure planned; eligible integral subtrees use "
                              "independent owners";
            }
            for (const auto* instance : resolvedInstances)
                recordContextualTop(*instance);
            for (const auto& name : selection.modules())
                if (std::ranges::find(modules, name) == modules.end())
                    modules.push_back(name);
            if (onlyDirectPaths && !planning->hasFatalErrors())
                reusableNativePlan = std::move(planning);
        }
        catch (const std::exception& error) {
            return decline(std::string("cannot resolve fixed RTL subtree: ") + error.what(),
                           "hierarchy-selection-error");
        }
        return true;
    };
    auto compilationOptions = options.getOrDefault<ast::CompilationOptions>();
    compilationOptions.flags |= ast::CompilationFlags::PackageAnalysis;
    compilationOptions.topModules.clear();
    std::shared_ptr<syntax::SyntaxTree> completePrefixTree;
    std::shared_ptr<ast::Compilation> completePrefixCompilation;
    auto supportedPrefixMember = [](const auto* member) {
        using K = syntax::SyntaxKind;
        switch (member->kind) {
            case K::ModuleDeclaration: case K::InterfaceDeclaration:
            case K::ProgramDeclaration: case K::PackageDeclaration:
            case K::PackageImportDeclaration: case K::DPIImport:
            case K::ClassDeclaration: case K::TypedefDeclaration:
            case K::ForwardTypedefDeclaration: case K::FunctionDeclaration:
            case K::TaskDeclaration: case K::DataDeclaration:
            case K::ParameterDeclarationStatement: case K::EmptyMember:
                return true;
            default: return false;
        }
    };
    struct PrefixRefusal {
        std::string reason;
        std::string_view category;
        bool trySubset = true;
    };
    std::optional<PrefixRefusal> wholeTopRefusal;
    auto bindCompletePrefix = [&](const std::shared_ptr<syntax::SyntaxTree>& candidate,
                                  std::optional<PrefixRefusal>* refusal = nullptr)
        -> std::shared_ptr<ast::Compilation> {
        auto refuse = [&](std::string reason, std::string_view category,
                          bool trySubset = true) -> std::shared_ptr<ast::Compilation> {
            if (refusal)
                refusal->emplace(PrefixRefusal{std::move(reason), category, trySubset});
            return {};
        };
        if (!candidate->isPrefixResumeSafe().value_or(false))
            return refuse("fixed package prefix has unsupported preprocessing state",
                          "preprocessing-context");
        if (const auto error = std::ranges::find_if(candidate->diagnostics(),
                                                  [](const auto& d) { return d.isError(); });
            error != candidate->diagnostics().end())
            return refuse(refusal ? describeError("fixed scope prefix has syntax errors", *error)
                                  : std::string{},
                          "native-error");
        const auto& members = candidate->root().as<syntax::CompilationUnitSyntax>().members;
        if (!std::ranges::all_of(members, supportedPrefixMember))
            return refuse("fixed scope roots contain unsupported compilation-unit declarations",
                          "unit-declaration-context");
        auto proof = std::make_shared<ast::Compilation>(compilationOptions);
        proof->retainSourceOwner(m_driverOwner->getSourceOwner());
        proof->addSyntaxTree(candidate);
        const auto& diagnostics = proof->getSemanticDiagnostics();
        if (const auto error = std::ranges::find_if(diagnostics, [](const auto& d) { return d.isError(); });
            error != diagnostics.end()) {
            if (!refusal)
                return {};
            // The ordinary prefix route checks global declaration uniqueness
            // before attributing an isolated binding failure.
            flat_hash_set<std::string_view> packages, definitions;
            for (const auto* member : members)
                if (const auto* declaration = member->as_if<syntax::ModuleDeclarationSyntax>()) {
                    auto& names = member->kind == syntax::SyntaxKind::PackageDeclaration
                                      ? packages : definitions;
                    if (!names.insert(declaration->header->name.valueText()).second)
                        return refuse("fixed scope dependency declarations are ambiguous; native analysis",
                                      "ambiguous-declarations", false);
                }
            return refuse(describeError("fixed package dependency closure has semantic errors", *error),
                          "native-error");
        }
        return proof;
    };
    std::weak_ptr<syntax::SyntaxTree> scopedStartupPrefix;
    auto capturedPrefix = [&](const FrozenSourcePlan& plan) -> std::shared_ptr<syntax::SyntaxTree> {
        if (!initialCheckpointTree || driver.syntaxTrees.size() != 1 ||
            initialCheckpointTree != driver.syntaxTrees.front() ||
            (initialCheckpointRoots && initialCheckpointRoots != plan.frozenRootCount) ||
            initialCheckpointTree->isLibraryUnit || initialCheckpointTree->getSourceLibrary())
            return {};
        if (initialCheckpointRoots == plan.roots.size())
            return initialCheckpointTree;
        try {
            const bool sealed = !initialCheckpointRoots && initialCheckpointTree->hasSealedDeferredCheckpoints();
            auto prefix = initialCheckpointRoots
                ? syntax::SyntaxTree::preparedSourcePrefix(initialCheckpointTree)
                : sealed
                    ? syntax::SyntaxTree::prepareDeferredSourcePrefix(initialCheckpointTree,
                                                                       plan.frozenRootCount)
                    : syntax::SyntaxTree::takeDeferredSourcePrefix(initialCheckpointTree,
                                                                    plan.frozenRootCount);
            // The archive already supplies the first root. The journal
            // records boundaries in the native suffix, not inside UVM.
            if (sealed && !prefix && plan.frozenRootCount == 1 && plan.roots.front() == m_uvmEntryPath) {
                const auto* archive = initialCheckpointTree->options().get<syntax::PrecompiledUvmSyntax>();
                if (archive && archive->tree == driver.precompiledUvm)
                    prefix = archive->tree;
            }
            if (!prefix || !prefix->isPrefixResumeSafe().value_or(false))
                return {};
            if (sealed)
                scopedStartupPrefix = prefix;
            return prefix;
        }
        catch (const std::exception&) {
            // Keep the ordinary preparation path if the captured view cannot be built.
        }
        return {};
    };
    // The bounded route still proves the ordinary ordered prefix. It can
    // defer only the exact instance-name report, which the bound model can
    // populate without constructing a second hierarchy.
    const bool wholeTop = config.modules.value().empty() && config.instances.value().size() == 1 &&
                          config.instances.value().front().find('.') == std::string::npos;
    FrozenSourcePlans plans;
    if (wholeTop && allowNativePlan && isCooperativeAnalysisEnabled() && !limit &&
        config.packages.value().empty() && m_uvmEntryPath.empty() &&
        driver.syntaxTrees.size() == 1 && initialCheckpointTree &&
        initialCheckpointTree == driver.syntaxTrees.front() &&
        (initialCheckpointRoots || initialCheckpointTree->hasSealedDeferredCheckpoints()) &&
        std::ranges::find(driver.options.topModules, config.instances.value().front()) !=
            driver.options.topModules.end()) {
        try {
            preparePlanning();
            const auto& root = planning->getRoot();
            const auto top = std::ranges::find(root.topInstances, config.instances.value().front(),
                                               &ast::InstanceSymbol::name);
            if (top != root.topInstances.end() && !planning->hasFatalErrors() &&
                (*top)->getHierarchicalPath() == config.instances.value().front() &&
                (*top)->getDefinition().definitionKind == ast::DefinitionKind::Module) {
                if (auto bounded = boundWholeTopScope(driver.syntaxTrees.front(), root, **top,
                                                      initialCheckpointRoots)) {
                    if (auto candidate = capturedPrefix(bounded->units.front())) {
                        if (auto compiled = bindCompletePrefix(candidate)) {
                            recordContextualTop(**top);
                            modules = bounded->units.front().modules;
                            plans = std::move(*bounded);
                            completePrefixTree = std::move(candidate);
                            completePrefixCompilation = std::move(compiled);
                            m_finishScopeHierarchyFromModel = true;
                        }
                    }
                }
            }
        }
        catch (const std::exception&) {
            // The ordinary hierarchy selection and refusal handling still apply.
        }
    }
    if (!completePrefixTree) {
        if (!resolveInstances())
            return false;
        if (config.packages.value().empty() && modules.empty())
            return decline("no stable scopes selected", "empty-selection");
        plans = planFrozenSources(driver.syntaxTrees, config.packages.value(), modules);
        if (auto unresolved = unresolvedScope(plans); unresolved != plans.selections.end())
            return declineScope(*unresolved);
    }
    planning.reset();
    const bool rtlOnly = config.packages.value().empty() && !modules.empty() && m_uvmEntryPath.empty();
    // A complete fixed physical prefix needs no declaration projection. Prove
    // this route first and keep that exact syntax / declaration compilation.
    // On refusal the isolated-subset routes below retain their existing scope.
    if (!completePrefixTree && rtlOnly && wholeTop && driver.syntaxTrees.size() == 1 &&
        plans.units.size() == 1 && plans.units.front().frozenRootCount &&
        !driver.syntaxTrees.front()->isLibraryUnit &&
        !driver.syntaxTrees.front()->getSourceLibrary()) {
        const auto& plan = plans.units.front();
        try {
            if (auto candidate = capturedPrefix(plan)) {
                auto* refusal = candidate == initialCheckpointTree ? &wholeTopRefusal : nullptr;
                if (auto proof = bindCompletePrefix(candidate, refusal)) {
                    completePrefixTree = std::move(candidate);
                    completePrefixCompilation = std::move(proof);
                }
            }
        }
        catch (const std::exception&) {
            // The standalone parse retains its original refusal handling.
        }
        if (!completePrefixTree && !wholeTopRefusal) {
            try {
                std::vector<SourceBuffer> fixed;
                for (size_t n = 0; n < plan.frozenRootCount; ++n) {
                    auto buffer = sm.readSource(plan.roots[n]);
                    if (!buffer)
                        break;
                    fixed.push_back(*buffer);
                }
                if (fixed.size() == plan.frozenRootCount) {
                    auto candidate = syntax::SyntaxTree::fromBuffersWithCheckpoint(fixed, sm, options);
                    if (auto proof = bindCompletePrefix(candidate, &wholeTopRefusal)) {
                        completePrefixTree = std::move(candidate);
                        completePrefixCompilation = std::move(proof);
                    }
                }
            }
            catch (const std::exception&) {
                // An invalid prefix must still get the existing subset / Native path.
            }
        }
        if (wholeTopRefusal)
            report->attempt("whole-top-prefix", false, wholeTopRefusal->category);
    }
    std::optional<PackageClosure> closure;
    bool isolatedSubsetRefused = false;
    auto attemptIsolatedSubset = [&]() -> std::optional<PackageClosure> {
        // Both callers plan from the same configured trees and options. A
        // rejected ordered prefix cannot change the isolated closure inputs.
        if (isolatedSubsetRefused)
            return {};
        auto packageSeeds = config.packages.value();
        if (m_config.experimentalUvmSemanticCache.value() && !m_uvmEntryPath.empty() &&
            std::ranges::find(packageSeeds, "uvm_pkg") == packageSeeds.end())
            packageSeeds.emplace_back("uvm_pkg");
        auto selected = packageSeeds;
        selected.insert(selected.end(), modules.begin(), modules.end());
        std::string_view failure;
        auto subset = rtlSubsetClosure(driver.syntaxTrees, selected, compilationOptions,
                                       m_driverOwner->getSourceOwner(), failure, true);
        if (subset && std::ranges::any_of(packageSeeds, [&](const auto& name) {
                return std::ranges::find(subset->packages, name) == subset->packages.end();
            })) {
            if (subset->report)
                for (const auto& refusal : subset->report->refusals)
                    if (std::ranges::any_of(packageSeeds, [&](const auto& name) {
                            return std::ranges::find(refusal.sampleDeclarations, name) !=
                                   refusal.sampleDeclarations.end();
                        })) {
                        isolatedSubsetRefused = true;
                        report->attempt("closed-unit-subset", false, refusal.category);
                        return std::optional<PackageClosure>{};
                    }
            subset.reset();
            failure = "selected-package-dependency-refused";
        }
        isolatedSubsetRefused = !subset;
        report->attempt("closed-unit-subset", bool(subset), failure);
        return subset;
    };
    if (!completePrefixTree && rtlOnly && driver.syntaxTrees.size() == 1) {
        closure = rtlDeclarationClosure(driver.syntaxTrees.front(), modules, compilationOptions,
                                        m_driverOwner->getSourceOwner());
        report->attempt("rtl-closed", bool(closure), closure ? "" : "closed-proof-unavailable");
    }
    if (!completePrefixTree && rtlOnly && !closure) {
        std::string_view failure;
        closure = rtlSubsetClosure(driver.syntaxTrees, modules, compilationOptions,
                                   m_driverOwner->getSourceOwner(), failure);
        report->attempt("rtl-subset", bool(closure), failure);
    }
    auto hasIncludedSelection = [&] {
        for (const auto& tree : driver.syntaxTrees) {
            for (const auto& entry : tree->getMetadata().nodeMeta) {
                const auto* node = entry.first;
                if (node->kind != syntax::SyntaxKind::ModuleDeclaration &&
                    node->kind != syntax::SyntaxKind::InterfaceDeclaration &&
                    node->kind != syntax::SyntaxKind::ProgramDeclaration)
                    continue;
                const auto& decl = node->as<syntax::ModuleDeclarationSyntax>();
                if (std::ranges::find(modules, decl.header->name.valueText()) != modules.end()) {
                    auto location = sm.getFullyExpandedLoc(decl.header->name.location());
                    if (sm.getIncludedFrom(location.buffer()))
                        return true;
                }
            }
        }
        return false;
    };
    if (!completePrefixTree && !closure &&
        ((!rtlOnly && (driver.syntaxTrees.size() > 1 || plans.units.size() != 1)) ||
         hasIncludedSelection()))
        closure = attemptIsolatedSubset();
    if (!closure && driver.options.singleUnit.value_or(false) && driver.syntaxTrees.size() > 1)
        return decline("inherited compilation-unit preprocessing requires native analysis", "compilation-unit-preprocessing");
    if (!closure && (plans.units.size() != 1 || !plans.units.front().frozenRootCount))
        return decline("no closed RTL declaration subset; fixed scopes span configured units", "no-closed-declaration-subset");
    FrozenSourcePlan plan;
    if (plans.units.size() == 1)
        plan = plans.units.front();
    else {
        for (const auto& unit : plans.units)
            for (const auto& root : unit.roots)
                if (std::ranges::find(plan.roots, root) == plan.roots.end())
                    plan.roots.push_back(root);
    }
    if (!closure)
        for (const auto& tree : driver.syntaxTrees) {
            if (!tree->isLibraryUnit && !tree->getSourceLibrary())
                continue;
            for (auto id : tree->getSourceBufferIds())
                if (std::ranges::find(plan.roots, sm.getFullPath(id)) != plan.roots.end())
                    return decline("fixed scope source-library contexts require native analysis", "source-library-context");
        }
    if (!closure && !completePrefixTree && !wholeTopRefusal)
        completePrefixTree = capturedPrefix(plan);
    std::vector<SourceBuffer> roots;
    // A prefix borrowed from the configured unit already has its exact ordered roots.
    if (!closure && !completePrefixTree)
        for (size_t i = 0; i < plan.frozenRootCount; ++i) {
            auto buffer = sm.readSource(plan.roots[i]);
            if (!buffer)
                return decline("cannot read a fixed package root", "source-read");
            roots.push_back(*buffer);
        }
    if (closure && !wholeTopRefusal && plans.units.size() == 1 && driver.syntaxTrees.size() == 1) {
        bool separated = false;
        for (size_t i = 0; i < plan.roots.size() && !separated; ++i) {
            const bool fixed = closure->files.contains(plan.roots[i].lexically_normal().generic_string());
            separated = (i < plan.frozenRootCount) != fixed;
        }
        // A fixed wrapper file can include both fixed providers and separate
        // editable consumers. Prefix promotion must not expand that physical
        // footprint merely because all top-level input paths are fixed.
        if (!separated && plan.frozenRootCount) {
            const auto prefixRoots = std::span(plan.roots).first(plan.frozenRootCount);
            const flat_hash_set<std::filesystem::path> fixedRoots(prefixRoots.begin(),
                                                                 prefixRoots.end());
            for (auto id : driver.syntaxTrees.front()->getSourceBufferIds()) {
                if (!sm.isFileLoc(SourceLocation(id, 0)) || sm.getFullPath(id).empty())
                    continue;
                auto origin = SourceLocation(id, 0);
                while (auto from = sm.getIncludedFrom(origin.buffer()))
                    origin = sm.getFullyExpandedLoc(from);
                if (fixedRoots.contains(sm.getFullPath(origin.buffer())) &&
                    !closure->files.contains(sm.getFullPath(id).lexically_normal().generic_string())) {
                    separated = true;
                    break;
                }
            }
        }
        if (!separated) {
            for (size_t i = 0; i < plan.frozenRootCount; ++i) {
                auto buffer = sm.readSource(plan.roots[i]);
                if (!buffer)
                    return decline("cannot read a fixed package root", "source-read");
                roots.push_back(*buffer);
            }
            bool completePrefix = closure->nativeRemainderFiles.empty();
            if (!completePrefix) {
                // Prefer the complete fixed namespace when the ordinary prefix
                // route can prepare it. A subset's conservative closure can
                // omit packages or context-dependent sibling definitions that
                // this route already supports. Never replace it with an invalid
                // prefix: declaration errors must retain native remainders.
                try {
                    auto candidate = syntax::SyntaxTree::fromBuffersWithCheckpoint(roots, sm, options);
                    if (auto proof = bindCompletePrefix(candidate)) {
                        completePrefix = true;
                        completePrefixTree = std::move(candidate);
                        completePrefixCompilation = std::move(proof);
                    }
                }
                catch (const std::exception&) {
                    completePrefix = false;
                }
            }
            if (completePrefix)
                closure.reset(); // Preserve the existing contiguous-prefix fast path.
            else
                roots.clear();
        }
    }
    bool projectedRtl = closure.has_value();
    std::shared_ptr<syntax::SyntaxTree> prefix;
    auto adoptIsolatedSubset = [&] {
        if (projectedRtl)
            return false;
        auto subset = attemptIsolatedSubset();
        if (!subset)
            return false;
        closure = std::move(subset);
        prefix = closure->tree;
        projectedRtl = true;
        return true;
    };
    // The early whole-top probe used these same roots and options. Keep only
    // its refusal, so discarded syntax and semantic storage need not coexist
    // with the isolated closure search or be rebuilt for the same decision.
    if (!projectedRtl && wholeTopRefusal &&
        (!wholeTopRefusal->trySubset || !adoptIsolatedSubset()))
        return decline(std::move(wholeTopRefusal->reason), wholeTopRefusal->category);
    try {
        if (projectedRtl)
            prefix = closure->tree;
        else if (completePrefixTree)
            prefix = completePrefixTree;
        else if (driver.precompiledUvm && !roots.empty() &&
            sm.getFullPath(roots.front().id) == m_uvmEntryPath) {
            prefix = driver.precompiledUvm;
            if (roots.size() > 1) {
                auto extensionOptions = options;
                auto pp = extensionOptions.getOrDefault<parsing::PreprocessorOptions>();
                pp.undefines.clear();
                extensionOptions.set(pp);
                prefix = syntax::SyntaxTree::extendCachedPrefix(prefix, std::span(roots).subspan(1),
                                                                extensionOptions);
            }
        }
        else
            prefix = syntax::SyntaxTree::fromBuffersWithCheckpoint(roots, sm, options);
    }
    catch (const std::exception& error) {
        if (!adoptIsolatedSubset())
            return decline(std::string("package preprocessing is not reusable: ") + error.what(),
                           "preprocessing-error");
    }
    if (!projectedRtl && !prefix->isPrefixResumeSafe().value_or(false) && !adoptIsolatedSubset())
        return decline("fixed package prefix has unsupported preprocessing state", "preprocessing-context");
    if (const auto error = std::ranges::find_if(prefix->diagnostics(),
                                               [](const auto& d) { return d.isError(); });
        error != prefix->diagnostics().end() && !adoptIsolatedSubset())
        return declineError("fixed scope prefix has syntax errors", *error);
    if (!projectedRtl &&
        !std::ranges::all_of(prefix->root().as<syntax::CompilationUnitSyntax>().members,
                            supportedPrefixMember) &&
        !adoptIsolatedSubset())
        return decline("fixed scope roots contain unsupported compilation-unit declarations",
                       "unit-declaration-context");
    std::vector<std::string> packages, definitions;
    bool hasUnitDeclarations = false;
    for (const auto* member : prefix->root().as<syntax::CompilationUnitSyntax>().members) {
        if (member->kind == syntax::SyntaxKind::PackageDeclaration)
            packages.emplace_back(
                member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText());
        else if (member->kind == syntax::SyntaxKind::ModuleDeclaration ||
                 member->kind == syntax::SyntaxKind::InterfaceDeclaration ||
                 member->kind == syntax::SyntaxKind::ProgramDeclaration)
            definitions.emplace_back(
                member->as<syntax::ModuleDeclarationSyntax>().header->name.valueText());
        else {
            switch (member->kind) {
                case syntax::SyntaxKind::PackageImportDeclaration:
                case syntax::SyntaxKind::DPIImport:
                case syntax::SyntaxKind::ClassDeclaration:
                case syntax::SyntaxKind::TypedefDeclaration:
                case syntax::SyntaxKind::ForwardTypedefDeclaration:
                case syntax::SyntaxKind::FunctionDeclaration:
                case syntax::SyntaxKind::TaskDeclaration:
                case syntax::SyntaxKind::DataDeclaration:
                case syntax::SyntaxKind::ParameterDeclarationStatement:
                    hasUnitDeclarations = true;
                    break;
                case syntax::SyntaxKind::EmptyMember:
                    break;
                default:
                    return decline(
                        "fixed scope roots contain unsupported compilation-unit declarations", "unit-declaration-context");
            }
        }
    }
    if (hasUnitDeclarations && driver.syntaxTrees.size() != 1 && !closure)
        return decline("fixed compilation-unit declarations require a single configured unit", "compilation-unit-context");
    if (std::set<std::string>(packages.begin(), packages.end()).size() != packages.size() ||
        std::set<std::string>(definitions.begin(), definitions.end()).size() != definitions.size())
        return decline("fixed scope dependency declarations are ambiguous; native analysis", "ambiguous-declarations");
    if (m_config.experimentalUvmSemanticCache.value() && !m_uvmEntryPath.empty() &&
        std::ranges::find(packages, "uvm_pkg") == packages.end())
        return decline("UVM and fixed packages must share one ordered package closure", "uvm-package-closure");
    auto compilation = projectedRtl ? closure->compilation : completePrefixCompilation
        ? completePrefixCompilation : std::make_shared<ast::Compilation>(compilationOptions);
    if (!projectedRtl && !completePrefixCompilation) {
        compilation->retainSourceOwner(m_driverOwner->getSourceOwner());
        compilation->addSyntaxTree(prefix);
    }
    auto seeds = config.packages.value();
    if (m_config.experimentalUvmSemanticCache.value() && !m_uvmEntryPath.empty() &&
        std::ranges::find(seeds, "uvm_pkg") == seeds.end())
        seeds.emplace_back("uvm_pkg");
    // A package-only projection cannot discard the fixed $unit namespace that
    // its declarations (including deferred generic bodies) can depend on.
    const bool packageOnly = modules.empty() && !hasUnitDeclarations && !seeds.empty() &&
                             driver.syntaxTrees.size() == 1;
    const bool exactPrefix = definitions.empty() &&
                             std::set<std::string>(packages.begin(), packages.end()) ==
                                 std::set<std::string>(seeds.begin(), seeds.end());
    // Keep the existing exact-prefix fast path, including its UVM distribution
    // policy. Resolve a declaration closure only when a prefix includes extra
    // packages, or native binding requests dependencies after that prefix.
    if (packageOnly && !exactPrefix)
        closure = packageClosure(prefix, seeds, compilationOptions,
                                 m_driverOwner->getSourceOwner());
    if (!closure && !completePrefixCompilation) {
        const auto& diagnostics = compilation->getSemanticDiagnostics();
        if (std::ranges::any_of(diagnostics, [](const auto& d) { return d.isError(); }) &&
            packageOnly)
            closure = packageClosure(driver.syntaxTrees.front(), seeds, compilationOptions,
                                     m_driverOwner->getSourceOwner());
        if (!closure) {
            const auto error = std::ranges::find_if(diagnostics,
                                                   [](const auto& d) { return d.isError(); });
            if (error != diagnostics.end()) {
                // An unrelated $unit task / initializer can invalidate a
                // contiguous prefix without being a dependency of any selected
                // declaration. Try the same declaration graph with those named
                // bindings kept native. Identifier collisions and ambient unit
                // contexts still refuse; never suppress their native errors.
                if (!adoptIsolatedSubset())
                    return declineError("fixed package dependency closure has semantic errors", *error);
            }
        }
    }
    bool selective = false;
    if (closure) {
        selective = std::set<std::string>(closure->packages.begin(), closure->packages.end()) !=
                        std::set<std::string>(packages.begin(), packages.end()) ||
                    !definitions.empty();
        for (size_t i = 0; i < plan.frozenRootCount; ++i)
            selective |= !closure->files.contains(
                plan.roots[i].lexically_normal().generic_string());
        compilation = closure->compilation;
        packages = closure->packages;
        definitions = closure->definitions;
    }
    bool providerHasUnitDeclarations=false;
    size_t retainedUnitTypes=0, retainedUnitSubroutines=0;
    for (const auto& tree:compilation->getSyntaxTrees())
        if (tree->root().kind==syntax::SyntaxKind::CompilationUnit)
            for (auto member:tree->root().as<syntax::CompilationUnitSyntax>().members) {
                using K=syntax::SyntaxKind;
                if (member->kind==K::ClassDeclaration || member->kind==K::TypedefDeclaration ||
                    member->kind==K::ForwardTypedefDeclaration) ++retainedUnitTypes;
                if (member->kind==K::FunctionDeclaration || member->kind==K::TaskDeclaration)
                    ++retainedUnitSubroutines;
                providerHasUnitDeclarations |= member->kind==K::PackageImportDeclaration ||
                    member->kind==K::ClassDeclaration || member->kind==K::TypedefDeclaration ||
                    member->kind==K::FunctionDeclaration || member->kind==K::TaskDeclaration;
            }
    if (providerHasUnitDeclarations && (compilation->getRoot().compilationUnits.size()!=1 ||
                                       driver.syntaxTrees.size()!=1))
        return decline("fixed unit declarations require one configured compilation unit", "compilation-unit-import-context");
    std::vector<std::string_view> deferredDefinitionNames;
    if (closure && closure->deferInstanceEdges) {
        for (const auto& tree:compilation->getSyntaxTrees())
            for (auto instance:tree->getMetadata().globalInstances)
                deferredDefinitionNames.push_back(instance->type.valueText());
        std::ranges::sort(deferredDefinitionNames);
        deferredDefinitionNames.erase(std::unique(deferredDefinitionNames.begin(),deferredDefinitionNames.end()),
                                      deferredDefinitionNames.end());
        std::set<std::string_view> eagerNames;
        auto collectEager=[&](auto&& self,const syntax::SyntaxNode& node)->void {
            for (size_t i=0;i<node.getChildCount();++i) {
                if (auto child=node.childNode(i)) self(self,*child);
                else if (auto token=node.childToken(i);
                    isNamespaceLookupIdentifier(node, token) &&
                    node.kind!=syntax::SyntaxKind::HierarchyInstantiation)
                    eagerNames.insert(token.valueText());
            }
        };
        // HierarchyInstantiation has exactly one direct identifier token: its
        // type. Audit all parameter / instance / attribute child nodes normally.
        // Matching token locations is insufficient for repeated macro arguments.
        for (const auto& tree:compilation->getSyntaxTrees()) collectEager(collectEager,tree->root());
        std::erase_if(deferredDefinitionNames,[&](auto name) {return eagerNames.contains(name);});
    }
    std::vector<std::string_view> unitLookupNames, definitionIndependentNames,
                                  safeUnitWildcardImports, unitDpiCNames;
    std::vector<const syntax::ModuleDeclarationSyntax*> nativeWildcardPackages;
    LocalDefinitionNameProof localBindingProof;
    if (!definitions.empty() || hasUnitDeclarations || providerHasUnitDeclarations) {
        // One lookup occurrence is enough for a name to affect binding.
        // Combine occurrences during the walk and sort only distinct names.
        flat_hash_map<std::string_view, bool> lookupRoles;
        auto collect = [&](auto&& self, const syntax::SyntaxNode& node,
                           const ast::PackageSymbol* package) -> void {
            if (node.kind == syntax::SyntaxKind::PackageDeclaration)
                package = compilation->getPackage(
                    node.as<syntax::ModuleDeclarationSyntax>().header->name.valueText());
            if (node.kind == syntax::SyntaxKind::ScopedName &&
                node.as<syntax::ScopedNameSyntax>().left->kind == syntax::SyntaxKind::UnitScope)
                package = nullptr; // Explicit $unit lookup bypasses package-local shadows.
            if (node.kind == syntax::SyntaxKind::DPIImport) {
                const auto& dpi = node.as<syntax::DPIImportSyntax>();
                auto name = dpi.c_identifier.valueText();
                if (name.empty() && dpi.method->name->kind == syntax::SyntaxKind::IdentifierName)
                    name =
                        dpi.method->name->as<syntax::IdentifierNameSyntax>().identifier.valueText();
                if (!name.empty())
                    unitDpiCNames.push_back(name);
            }
            for (size_t i = 0; i < node.getChildCount(); ++i) {
                if (auto child = node.childNode(i))
                    self(self, *child, package);
                else if (auto token = node.childToken(i);
                         token && token.kind == parsing::TokenKind::Identifier) {
                    auto name = token.valueText();
                    // Direct package declarations shadow every CU binding,
                    // independent of declaration order. Keep all other names,
                    // including unresolved generic and wildcard dependencies.
                    if (!package || !package->getNameMap().contains(name))
                        lookupRoles.try_emplace(name, false).first->second |=
                            isNamespaceLookupIdentifier(node, token);
                }
            }
        };
        for (const auto& tree : compilation->getSyntaxTrees())
            collect(collect, tree->root(), nullptr);
        std::ranges::sort(unitDpiCNames);
        unitDpiCNames.erase(std::unique(unitDpiCNames.begin(), unitDpiCNames.end()),
                            unitDpiCNames.end());
        std::vector<std::pair<std::string_view, bool>> namesByLookupRole;
        namesByLookupRole.reserve(lookupRoles.size());
        for (const auto& entry : lookupRoles)
            namesByLookupRole.emplace_back(entry.first, entry.second);
        std::ranges::sort(namesByLookupRole);
        for (const auto& [name, requiresLookup] : namesByLookupRole) {
            unitLookupNames.push_back(name);
            if (!requiresLookup)
                definitionIndependentNames.push_back(name);
        }
        auto checkPackage = [&](std::string_view name) {
            if (auto package = compilation->getPackage(name))
                if (std::ranges::none_of(unitLookupNames, [&](auto lookup) {
                        return package->findForImport(lookup) != nullptr;
                    }))
                    safeUnitWildcardImports.push_back(package->name);
        };
        for (const auto& name : packages)
            checkPackage(name);
        checkPackage("std");
        if (closure) {
            auto nameOf = [](const auto* declaration) { return declaration->header->name.valueText(); };
            for (const auto& surface : closure->nativeWildcardSurfaces) {
                if (std::ranges::find(packages, nameOf(surface.declaration)) != packages.end())
                    continue;
                if (std::ranges::none_of(surface.names, [&](const auto& name) {
                        return std::ranges::binary_search(unitLookupNames, name);
                    }))
                    nativeWildcardPackages.push_back(surface.declaration);
            }
            std::ranges::sort(nativeWildcardPackages, {}, nameOf);
        }
        if (closure && closure->deferInstanceEdges) {
            localBindingProof = std::move(closure->localDefinitionProof);
        }
        else if (projectedRtl && !packages.empty()) {
            std::set<std::string_view> collisions;
            for (const auto& tree : driver.syntaxTrees)
                for (const auto& [declaration, _] : tree->getMetadata().nodeMeta) {
                    if (declaration->kind == syntax::SyntaxKind::PackageDeclaration)
                        continue;
                    auto name = declaration->header->name.valueText();
                    if (std::ranges::find(definitions, name) == definitions.end() &&
                        std::ranges::binary_search(unitLookupNames, name) &&
                        !std::ranges::binary_search(definitionIndependentNames, name) &&
                        !std::ranges::binary_search(deferredDefinitionNames, name))
                        collisions.insert(name);
                }
            localBindingProof = proveLocalDefinitionNames(
                *compilation, collisions, closure && closure->deferInstanceEdges);
        }
    }
    size_t retainedTreeBytes = 0;
    for (const auto& tree : compilation->getSyntaxTrees())
        retainedTreeBytes += tree->getRetainedSyntaxBytes() + tree->getRetainedSourceBytes();
    if (closure && closure->report) {
        report->candidateDeclarations = closure->report->candidateDeclarations;
        report->excludedDeclarations = closure->report->excludedDeclarations;
        report->uncategorizedDeclarations = closure->report->uncategorizedDeclarations;
        report->samples = closure->report->samples;
        report->bindings = closure->report->bindings;
        report->preparedUnitTypes = closure->report->preparedUnitTypes;
        report->samplesTruncated = closure->report->samplesTruncated;
        report->refusals = std::move(closure->report->refusals);
    }
    report->deferredModuleNames = deferredDefinitionNames.size();
    report->preparedUnitTypes=retainedUnitTypes;
    report->preparedUnitSubroutines=retainedUnitSubroutines;
    report->preparedDeclarations = packages.size() + definitions.size() + retainedUnitTypes + retainedUnitSubroutines;
    if (!report->candidateDeclarations)
        report->candidateDeclarations = report->preparedDeclarations;
    report->choose(projectedRtl ? (closure->report ? "rtl-subset" : "rtl-closed") :
                                 (closure ? "package-projection" : "ordered-prefix"));
    size_t remainderBytes = 0;
    if (closure) {
        const auto& paths = closure->nativeRemainderFiles;
        remainderBytes = sizeof(paths) + paths.bucket_count() * sizeof(void*) +
                         paths.size() * (sizeof(std::string) + 2 * sizeof(void*));
        for (const auto& path : paths)
            remainderBytes += path.capacity();
    }
    auto charged = compilation->getTotalBytesAllocated() +
                         retainedTreeBytes + sm.getSourceLocationTableBytes() +
                         sm.getMemoryUsage() + report->chargedBytes() + remainderBytes +
                         nativeWildcardPackages.capacity() * sizeof(nativeWildcardPackages.front()) +
                         (unitLookupNames.capacity() + safeUnitWildcardImports.capacity() +
                          unitDpiCNames.capacity() + deferredDefinitionNames.capacity() +
                          definitionIndependentNames.capacity() + localBindingProof.names.capacity() +
                          localBindingProof.packages.capacity()) *
                             sizeof(std::string_view);
    const auto semanticBudget = limit ? size_t(*limit) * 1024 * 1024
                                      : std::numeric_limits<size_t>::max();
    if (charged > semanticBudget)
        return decline("fixed package owner exceeds frozenSources.maxMiB", "budget");
    std::shared_ptr<const ProjectedNamespaceProviderIndex> projectedNamespaceIndex;
    if (projectedRtl) {
        auto index = std::make_shared<ProjectedNamespaceProviderIndex>(*compilation, definitions);
        const auto indexBytes = index->chargedBytes();
        if (indexBytes > semanticBudget - charged)
            return decline("fixed namespace index exceeds frozenSources.maxMiB", "budget");
        charged += indexBytes;
        projectedNamespaceIndex = std::move(index);
    }
    auto library = std::make_shared<TrustedUvmLibrary>();
    library->sourceOwner = m_driverOwner->getSourceOwner();
    library->preparationReport = report;
    if (closure)
        library->nativeRemainderFiles = std::move(closure->nativeRemainderFiles);
    library->compilation = std::move(compilation);
    library->packages = std::move(packages);
    library->definitions = std::move(definitions);
    library->hasUnitDeclarations = (hasUnitDeclarations && !closure) || providerHasUnitDeclarations;
    library->projectedDefinitions = projectedRtl;
    library->projectedNamespaceIndex = std::move(projectedNamespaceIndex);
    library->deferredDefinitionNames = std::move(deferredDefinitionNames);
    library->definitionIndependentNames = std::move(definitionIndependentNames);
    library->locallyBoundDefinitionNames = std::move(localBindingProof.names);
    library->localBindingPackages = std::move(localBindingProof.packages);
    library->unitLookupNames = std::move(unitLookupNames);
    library->safeUnitWildcardImports = std::move(safeUnitWildcardImports);
    library->nativeWildcardPackages = std::move(nativeWildcardPackages);
    library->unitDpiCNames = std::move(unitDpiCNames);
    library->uvmParseTree = driver.precompiledUvm;
    library->shippedProfile = m_shippedUvmProfile;
    library->preparseDependencies = m_uvmPreparseDependencies;
    library->parseCachePath = m_uvmParseCachePath;
    library->preparseKey = m_uvmPreparseKey;
    library->editorSyntax = m_uvmEditorSyntax;
    static std::atomic<uint64_t> generation = 0;
    library->generation = ++generation;
    library->semanticBytes = charged;
    if (closure)
        library->files.insert(closure->files.begin(), closure->files.end());
    else
        for (auto id : prefix->getSourceBufferIds()) {
            const auto& path = sm.getFullPath(id);
            if (!path.empty())
                library->files.emplace(path.lexically_normal().generic_string());
        }
    std::shared_ptr<ScopeBodyCache> scopeBodies;
    if (!config.modules.value().empty() || !config.instances.value().empty()) {
        // A module selector covers arbitrary caller type identities. Explicit
        // instance selectors above can use their actual argument provenance.
        for (const auto& name : config.modules.value()) {
            const auto found = library->compilation->tryGetDefinition(
                name, library->compilation->getRoot());
            if (found.definition)
                contextualInitial |= std::ranges::any_of(
                    found.definition->as<ast::DefinitionSymbol>().parameters,
                    [](const auto& parameter) { return parameter.isTypeParam; });
        }
        scopeBodies = std::make_shared<ScopeBodyCache>(
            library, semanticBudget, config.modules.value(),
            config.instances.value(), m_sourceRegistry, contextualInitial,
            ScopeBodyCache::InstancePolicy::FreezeSelected);
        if (std::getenv("SLANG_SCOPE_BODY_TRACE"))
            fmt::print(stderr, "scope-body initial-plan\tcontextual={} direct={}\n",
                       contextualInitial, scopeBodies->wantsInitialModel());
        if (scopeBodies->status().baseBytes > semanticBudget)
            return decline("fixed scope owner and bounded report exceed frozenSources.maxMiB", "budget");
    }
    std::vector<BufferID> fixedBuffers;
    {
        flat_hash_set<BufferID> seen;
        for (const auto& tree : library->compilation->getSyntaxTrees()) {
            for (auto id : tree->getSourceBufferIds()) {
                if (seen.insert(id).second &&
                    library->files.contains(sm.getFullPath(id).lexically_normal().generic_string()))
                    fixedBuffers.push_back(id);
            }
        }
    }
    // Capture only after admission. The namespace preserves all location IDs,
    // while only fixed provider paths enter the inherited lookup cache.
    library->sources = sm.captureImmutablePrefix(fixedBuffers);
    m_scopeRoots = plan.roots;
    m_scopeRootCount = selective ? 0 : plan.frozenRootCount;
    m_scopePrefix = selective ? nullptr : std::move(prefix);
    // Extend only the exact syntax owner admitted for fixed semantics. A
    // reparsed or projected provider cannot inherit this startup journal.
    if (m_scopePrefix && scopedStartupPrefix.lock() == m_scopePrefix &&
        m_config.experimentalSyntaxPrefixCache.value() && !m_config.syntaxPrefixBudgetMiB() &&
        isCooperativeAnalysisEnabled()) {
        m_pendingSyntaxPrefix = initialCheckpointTree;
        m_syntaxPrefixBase = m_scopePrefix;
    }
    m_trustedScopes = std::move(library);
    if (modelOwnerTraceEnabled())
        traceModelOwner("scope-provider", m_trustedScopes->compilation.get(), nullptr,
                        m_trustedScopes->compilation->getTotalBytesAllocated());
    options.set(TrustedUvmImport{m_trustedScopes, m_driverOwner->getSourceOwner()});
    m_scopeBodies = std::move(scopeBodies);
    if (m_scopeBodies)
        options.set(ScopeBodyImport{m_scopeBodies, driver.sourceLoader.getLibraryOwner()});
    m_scopeReason =
        m_trustedScopes->definitions.empty()
            ? "prepared whole package closure; dependencies fixed until explicit rebuild"
            : "prepared fixed semantics; eligible integral subtrees use the independent semantic "
              "registry";
    if (selective)
        m_scopeReason = projectedRtl
                            ? "prepared RTL declaration dependency closure; mutable roots parse natively"
                            : "prepared package declaration dependency closure; mutable roots parse natively";
    if (!m_scopeBodies && !m_trustedScopes->definitions.empty())
        m_scopeReason =
            "prepared package semantics and fixed definition identities; no RTL body selectors";
    report->commit();
    return true;
}

void ServerDriver::finishScopeHierarchy() {
    if (!std::exchange(m_finishScopeHierarchyFromModel, false))
        return;
    auto decline = [&](std::string reason, std::string_view category) {
        auto report = std::make_shared<ScopePreparationReport>(*m_scopePreparationReport);
        report->decline(category);
        m_scopePreparationReport = std::move(report);
        m_scopeReason = std::move(reason);
    };
    try {
        const auto& config = *m_config.frozenSources.value();
        FrozenInstanceCache selection(config.instances.value(), 0, sm, {});
        auto context = comp->createActiveDesignContext({});
        bool onlyDirectPaths = false;
        auto instances = selection.prepareSelections(context.getAnalysis().compilation, {}, {},
                                                     true, &onlyDirectPaths, true);
        if (!onlyDirectPaths) {
            // Resolve names that require general lookup without registering
            // synthetic references in the live native model.
            ast::Compilation planning(options);
            for (const auto& tree : driver.syntaxTrees)
                planning.addSyntaxTree(tree);
            instances = selection.prepareSelections(planning, {}, {}, true, &onlyDirectPaths);
        }
        m_scopeInstanceSelections = std::move(instances);
        for (auto& item : m_scopeInstanceSelections) {
            if (!item.resolved || item.modules.empty()) {
                decline("fixed RTL selection does not resolve to a canonical module subtree: " +
                            item.instance,
                        "unresolved-hierarchy-selection");
                break;
            }
            item.reason = "fixed definition closure planned; eligible integral subtrees use "
                          "independent owners";
        }
    }
    catch (const std::exception& error) {
        decline(std::string("cannot resolve fixed RTL subtree: ") + error.what(),
                "hierarchy-selection-error");
    }
}

void ServerDriver::discardPendingSyntaxPrefix() {
    if (m_pendingSyntaxPrefix && !m_pendingSyntaxRoots)
        m_pendingSyntaxPrefix->discardDeferredCheckpoints();
    m_pendingSyntaxPrefix.reset();
    m_pendingSyntaxRoots = 0;
}

namespace {
struct SyntaxPrefixLineDirectives : syntax::SyntaxVisitor<SyntaxPrefixLineDirectives> {
    bool found = false;

    void visitToken(parsing::Token token) {
        for (auto trivia : token.trivia()) {
            if (found)
                return;
            if (trivia.kind == parsing::TriviaKind::SkippedTokens) {
                for (auto skipped : trivia.getSkippedTokens())
                    visitToken(skipped);
            }
            else if (trivia.kind == parsing::TriviaKind::Directive) {
                auto& directive = *trivia.syntax();
                found = directive.kind == syntax::SyntaxKind::LineDirective;
                if (!found)
                    directive.visit(*this);
            }
        }
    }
};
}

size_t ServerDriver::startupSyntaxBoundary(std::span<const std::filesystem::path> paths,
                                           const syntax::SyntaxTree& tree,
                                           function_ref<void()> check,
                                           bool allowCurrentOpenRoots) const {
    flat_hash_map<std::filesystem::path, size_t> positions;
    positions.reserve(paths.size());
    for (size_t i = 0; i < paths.size(); ++i)
        positions.try_emplace(paths[i], i);
    size_t earliest = paths.size();
    auto consider = [&](const std::filesystem::path& path) {
        const auto found = positions.find(path);
        if (found != positions.end())
            earliest = std::min(earliest, found->second);
    };
    flat_hash_map<std::filesystem::path, SmallVector<BufferID, 2>> unverifiedOpenRoots;
    for (const auto& uri : m_openDocs) {
        check();
        if (const auto doc = docs.find(uri); doc != docs.end()) {
            auto id = doc->second->getBuffer();
            const auto& path = sm.getFullPath(id);
            if (allowCurrentOpenRoots)
                unverifiedOpenRoots[path].push_back(id);
            else
                consider(path);
        }
    }
    for (auto id : tree.getSourceBufferIds()) {
        check();
        if (sm.isLatestData(id)) {
            if (!unverifiedOpenRoots.empty() && !sm.getIncludedFrom(id)) {
                if (auto open = unverifiedOpenRoots.find(sm.getFullPath(id));
                    open != unverifiedOpenRoots.end()) {
                    // Opening a file may create a new BufferID for the same
                    // live source storage. Either occurrence proves the root.
                    const auto parsed = sm.getSourceText(id);
                    auto& candidates = open->second;
                    candidates.erase(std::ranges::remove_if(candidates, [&](BufferID editor) {
                        if (editor == id)
                            return true;
                        if (parsed.empty() || !sm.isLatestData(editor))
                            return false;
                        const auto current = sm.getSourceText(editor);
                        return current.data() == parsed.data() && current.size() == parsed.size();
                    }).begin(), candidates.end());
                    if (candidates.empty())
                        unverifiedOpenRoots.erase(open);
                }
            }
            continue;
        }
        while (auto from = sm.getIncludedFrom(id))
            id = sm.getFullyExpandedLoc(from).buffer();
        consider(sm.getFullPath(id));
    }
    for (const auto& [path, _] : unverifiedOpenRoots)
        consider(path);
    return earliest;
}

std::shared_ptr<syntax::SyntaxTree> ServerDriver::resumeScopeLibrary(
    std::span<const std::filesystem::path> paths, std::span<const SourceBuffer> buffers,
    const Bag& parseOptions, bool nativeReplay, const lsp::RequestContext& ctx,
    bool frozenFallback, bool* usedNativeUvmArchive) {
    if (usedNativeUvmArchive)
        *usedNativeUvmArchive = false;
    if (m_syntaxInputFailure)
        throw lsp::RequestFailed("Syntax prefix inputs changed; fresh input context required: " +
                                 *m_syntaxInputFailure);
    if (!frozenFallback && m_trustedScopes)
        (void)trustedLibrarySourceContext(URI{});
    if (nativeReplay)
        return {};
    const auto* archive = parseOptions.get<syntax::PrecompiledUvmSyntax>();
    const bool bundledNative = usedNativeUvmArchive && !frozenFallback && !m_trustedScopes &&
        !isFrozenSourcesEnabled() && isUvmPrefixCacheEnabled() &&
        m_config.experimentalSyntaxPrefixCache.value() && isCooperativeAnalysisEnabled() &&
        m_currentConfiguredTrees.size() == 1 && buffers.size() > 2 && paths.size() == buffers.size() &&
        archive && archive->tree &&
        archive->forbidSourceParsing && &archive->tree->sourceManager() == &sm &&
        paths.front() == (archive->entry.empty() ? archive->root / "uvm_pkg.sv" : archive->entry) &&
        std::ranges::count(paths, paths.front()) == 1;
    const auto* preprocessor = parseOptions.get<parsing::PreprocessorOptions>();
    const bool standaloneNative = m_config.experimentalSyntaxPrefixCache.value() &&
        !frozenFallback && !m_trustedScopes && !isFrozenSourcesEnabled() && !archive &&
        m_uvmEntryPath.empty() && isCooperativeAnalysisEnabled() &&
        driver.options.singleUnit.value_or(false) && m_currentConfiguredTrees.size() == 1 &&
        buffers.size() > 1 && paths.size() == buffers.size() &&
        (!preprocessor || !preprocessor->trackMacroAccesses);
    const bool nativeCheckpoint = bundledNative || standaloneNative;
    const auto inputRevision = m_snapshotRevision;
    if (frozenFallback) {
        if (m_trustedScopes || !m_frozenWitnessUsable ||
            (!m_pendingSyntaxPrefix && !m_syntaxPrefix))
            return {};
    }
    else if (!nativeCheckpoint) {
        if (!m_trustedScopes || !std::ranges::equal(paths, m_scopeRoots) ||
            buffers.size() < m_scopeRootCount)
            return {};
        // Fixed semantic dependencies do not need a file witness on each edit.
        if (buffers.size() == m_scopeRootCount)
            return m_scopePrefix;
    }
    auto prefix = m_scopePrefix;
    auto rootCount = m_scopeRootCount;
    size_t captureCount = 0;
    const auto limit = m_config.syntaxPrefixBudgetMiB();
    const auto syntaxBudget = uint64_t(limit.value_or(0)) * 1024 * 1024;
    const bool probeEnabled = (frozenFallback || m_config.experimentalSyntaxPrefixCache.value()) &&
                              isCooperativeAnalysisEnabled() && (!limit || syntaxBudget != 0);
    if (!prefix) {
        const auto pp = parseOptions.get<parsing::PreprocessorOptions>();
        if (!probeEnabled || (pp && (pp->bufferChangeCB || !pp->keywordMapping.empty())))
            return {};
    }
    const auto baseSyntaxBytes = prefix ? prefix->getRetainedSyntaxBytes() : 0;
    auto fitsBudget = [&](size_t bytes) {
        return bytes >= baseSyntaxBytes && (!limit || bytes - baseSyntaxBytes <= syntaxBudget);
    };
    UvmPhaseTrace probe(probeEnabled);
    auto check = [&] {
        if (const auto* pp = parseOptions.get<parsing::PreprocessorOptions>();
            pp && pp->parseCheckpoint)
            pp->parseCheckpoint();
    };
    auto witnessNativeInputs = [&](SourceManager::RecordedLookupProof* proof)
        -> std::optional<std::string> {
        std::vector<std::filesystem::path> overlays;
        for (const auto& uri : m_openDocs) {
            if (auto doc = docs.find(uri); doc != docs.end())
                overlays.push_back(sm.getFullPath(doc->second->getBuffer()));
        }
        if (m_scopePrefix)
            return sm.sourceWitnessFailure(overlays, check, {}, proof);
        if (auto failure = driver.sourceLoader.sourceAndInputWitnessFailure(overlays, check, proof))
            return failure;
        SmallVector<char> bytes;
        for (const auto& input : m_config.inputSources.value()) {
            check();
            std::error_code error;
            auto status = std::filesystem::status(input.path, error);
            if (!input.bytes && error == std::errc::no_such_file_or_directory)
                continue;
            bytes.clear();
            if (input.bytes && !error && std::filesystem::is_regular_file(status) &&
                !OS::readFile(input.path, bytes) && !bytes.empty() &&
                std::string_view(bytes.data(), bytes.size() - 1) == *input.bytes)
                continue;
            return "configuration input changed: " + input.path;
        }
        return std::nullopt;
    };
    auto rejectInputs = [&](std::string reason) {
        ++m_syntaxPrefixWitnessFailures;
        m_syntaxPrefix.reset();
        m_syntaxPrefixBytes = 0;
        m_syntaxPrefixRoots = 0;
        discardPendingSyntaxPrefix();
        m_syntaxDeclinedInputs.clear();
        m_syntaxDeclinedRoots = 0;
        m_syntaxInputFailure = std::move(reason);
        // A native parse through this manager would consult the same stale
        // inputs. Recovery replaces it while preserving unsaved editor text.
        throw lsp::RequestFailed("Syntax prefix inputs changed; fresh input context required: " +
                                 *m_syntaxInputFailure);
    };
    bool scopedLookupProof = false;
    auto certifyNativeSuffix = [&] {
        ctx.checkpoint(bundledNative ? "before bundled native suffix witness"
                                     : standaloneNative ? "before standalone native suffix witness"
                                     : scopedLookupProof ? "before scoped native suffix witness"
                                                        : "before native frozen suffix witness");
        if ((nativeCheckpoint || scopedLookupProof) && inputRevision != m_snapshotRevision)
            throw lsp::RequestFailed("Configured syntax changed during native suffix parsing");
        auto failure = frozenFallback ? frozenInputWitnessFailure(check)
                                      : witnessNativeInputs(nullptr);
        if (failure)
            rejectInputs(std::move(*failure));
        probe.mark("native-syntax-suffix-witness");
    };
    std::optional<std::unordered_map<std::filesystem::path, size_t>> rootPositions;
    auto rootIndex = [&](const std::filesystem::path& path) -> size_t {
        if (!rootPositions) {
            rootPositions.emplace();
            rootPositions->reserve(paths.size());
            for (size_t i = 0; i < paths.size(); ++i)
                rootPositions->try_emplace(paths[i], i);
        }
        const auto found = rootPositions->find(path);
        return found == rootPositions->end() ? paths.size() : found->second;
    };
    auto containingRootIndex = [&](BufferID id) {
        while (auto from = sm.getIncludedFrom(id))
            id = sm.getFullyExpandedLoc(from).buffer();
        return rootIndex(sm.getFullPath(id));
    };
    auto rememberDecline = [&](std::span<const BufferID> graph, size_t count) {
        m_syntaxDeclinedRoots = count;
        m_syntaxDeclinedInputs.clear();
        for (auto id : graph)
            if (containingRootIndex(id) < count)
                m_syntaxDeclinedInputs.push_back(id);
    };
    SourceManager::RecordedLookupProof lookupProof;
    const bool admitted = frozenFallback && ctx.hasInputWitness(m_snapshotOwner, m_snapshotRevision);
    if (admitted && m_frozenLookupProofRequest == ctx.id())
        lookupProof = m_frozenLookupProof;
    if (probeEnabled) {
        if (m_syntaxPrefixBase.lock() != m_scopePrefix) {
            m_syntaxPrefix.reset();
            m_syntaxPrefixBytes = 0;
            discardPendingSyntaxPrefix();
            m_syntaxPrefixRoots = m_syntaxDeclinedRoots = 0;
            m_syntaxDeclinedInputs.clear();
            m_syntaxPrefixBase = m_scopePrefix;
        }
        if (m_syntaxPrefix && !hasValidBuffers(sm, m_syntaxPrefix)) {
            m_syntaxPrefix.reset();
            m_syntaxPrefixBytes = 0;
            m_syntaxPrefixRoots = 0;
        }
        // Only the pending checkpoint owned by the initial driver inputs may
        // extend an already usable prefix. A normal edit captures directly at
        // its own boundary; extending it on every replay would retain a chain.
        const bool growingInitialCapture = m_pendingSyntaxPrefix && driver.syntaxTrees.size() == 1 &&
                                           m_pendingSyntaxPrefix == driver.syntaxTrees.front();
        if (!growingInitialCapture && !m_pendingSyntaxRoots)
            discardPendingSyntaxPrefix();
        size_t pendingRoots = m_pendingSyntaxRoots;
        if (growingInitialCapture && !pendingRoots) {
            // Check every old include occurrence as well as open roots. An edit
            // in an include can rule out a later boundary in the same unit.
            // An open root with the same live storage as the startup parse
            // cannot invalidate its boundary. Changed roots and includes
            // still limit the journal to the preceding source roots.
            const auto earliest =
                startupSyntaxBoundary(paths, *m_pendingSyntaxPrefix, check,
                                      standaloneNative || bool(m_scopePrefix));
            if (earliest > rootCount && earliest < paths.size())
                pendingRoots = earliest;
            else
                discardPendingSyntaxPrefix();
        }
        else if (growingInitialCapture && !m_openDocs.empty()) {
            // A current editor overlay can already disprove the startup
            // checkpoint. Discard just that candidate before checking disk
            // inputs; any remaining prefix still needs the full witness.
            const bool editedPrefix = std::ranges::any_of(
                m_pendingSyntaxPrefix->getSourceBufferIds(), [&](BufferID id) {
                    if (sm.isLatestData(id) || containingRootIndex(id) >= m_pendingSyntaxRoots)
                        return false;
                    const auto& path = sm.getFullPath(id);
                    return std::ranges::any_of(m_openDocs, [&](const URI& uri) {
                        const auto doc = docs.find(uri);
                        return doc != docs.end() && sm.getFullPath(doc->second->getBuffer()) == path;
                    });
                });
            if (editedPrefix) {
                ++m_syntaxPrefixRefusals;
                discardPendingSyntaxPrefix();
                probe.mark("startup-prefix-overlay-refusal");
            }
        }
        if ((m_syntaxPrefix || m_pendingSyntaxPrefix) && !admitted) {
            ctx.checkpoint("before syntax prefix physical witness");
            std::optional<std::string> failure;
            if (frozenFallback) {
                failure = frozenInputWitnessFailure(check, &lookupProof);
            }
            else {
                // The prefix's required physical witness already resolved the
                // recorded paths. Reuse that proof only for this suffix parse.
                // A short suffix is unlikely to repay a second witness of the
                // full input context. Leave it on ordinary path resolution.
                const auto retainedRoots = std::max({rootCount, pendingRoots, m_syntaxPrefixRoots});
                scopedLookupProof = !nativeCheckpoint && retainedRoots <= paths.size() / 2;
                failure = witnessNativeInputs((nativeCheckpoint || scopedLookupProof) ?
                                                   &lookupProof : nullptr);
            }
            if (nativeCheckpoint && failure && failure->starts_with("source context cannot")) {
                ++m_syntaxPrefixRefusals;
                const auto roots = m_syntaxPrefix ? m_syntaxPrefixRoots : m_pendingSyntaxRoots;
                auto graph = m_syntaxPrefix ? m_syntaxPrefix : m_pendingSyntaxPrefix;
                rememberDecline(graph->getSourceBufferIds(), roots);
                discardPendingSyntaxPrefix();
                m_syntaxPrefix.reset();
                m_syntaxPrefixRoots = m_syntaxPrefixBytes = 0;
                return {};
            }
            if (failure)
                rejectInputs(std::move(*failure));
            probe.mark("captured-prefix-physical-witness");
        }
        if (m_pendingSyntaxPrefix) {
            check();
            auto candidate = m_pendingSyntaxRoots
                ? syntax::SyntaxTree::preparedSourcePrefix(m_pendingSyntaxPrefix)
                : syntax::SyntaxTree::prepareDeferredSourcePrefix(m_pendingSyntaxPrefix, pendingRoots);
            const auto bytes = candidate ? candidate->getRetainedSyntaxBytes() : 0;
            bool safe = candidate && candidate->isPrefixResumeSafe().value_or(false);
            if (safe && nativeCheckpoint && candidate->getPrefixSourceEffects().value_or(true)) {
                // A resumable prefix admits only balanced plain protection pragmas.
                // Source line mappings still belong to the native document parse.
                SyntaxPrefixLineDirectives lines;
                candidate->root().visit(lines);
                safe = !lines.found;
            }
            if (safe && fitsBudget(bytes)) {
                ctx.checkpoint("before syntax prefix cache commit");
                check();
                if (nativeCheckpoint && inputRevision != m_snapshotRevision)
                    throw lsp::RequestFailed("Configured syntax changed before native prefix commit");
                m_syntaxPrefix = std::move(candidate);
                m_syntaxPrefixBytes = bytes - baseSyntaxBytes;
                m_syntaxPrefixRoots = pendingRoots;
                m_syntaxDeclinedInputs.clear();
                m_syntaxDeclinedRoots = 0;
            }
            else {
                ++m_syntaxPrefixRefusals;
                m_syntaxPrefixBytes = m_syntaxPrefix
                    ? m_syntaxPrefix->getRetainedSyntaxBytes() - baseSyntaxBytes
                    : 0;
                const auto graph = candidate ? candidate->getSourceBufferIds()
                                             : m_pendingSyntaxPrefix->getSourceBufferIds();
                rememberDecline(graph, pendingRoots);
            }
            discardPendingSyntaxPrefix();
            probe.mark("captured-prefix-delayed-extraction");
        }
        if (m_syntaxPrefix) {
            prefix = m_syntaxPrefix;
            rootCount = m_syntaxPrefixRoots;
            ++m_syntaxPrefixHits;
            probe.mark("captured-prefix-use");
        }
        if (!m_syntaxPrefix || growingInitialCapture) {
            size_t earliest = paths.size();
            if (nativeCheckpoint) {
                ++m_syntaxPrefixBoundaryScans;
                earliest = startupSyntaxBoundary(paths, *m_currentConfiguredTrees.front(), check,
                                                 standaloneNative);
            }
            else {
                // A direct root document may already have replaced its old native
                // recipe. Prefer the earliest open root when choosing where to capture.
                for (const auto& uri : m_openDocs) {
                    check();
                    const auto found = std::ranges::find(paths, std::filesystem::path(uri.getPath()));
                    const auto index = size_t(found - paths.begin());
                    if (index >= rootCount)
                        earliest = std::min(earliest, index);
                }
                // A later open root can hide an edit to an earlier include.
                // Keep the checkpoint before both kinds of editable input.
                if (earliest > rootCount) {
                    ++m_syntaxPrefixBoundaryScans;
                    for (const auto& tree : m_currentConfiguredTrees) {
                        for (auto id : tree->getSourceBufferIds()) {
                            check();
                            if (sm.isLatestData(id))
                                continue;
                            const auto index = containingRootIndex(id);
                            earliest = std::min(earliest, index == paths.size() ? 0 : index);
                            if (earliest <= rootCount)
                                break;
                        }
                        if (earliest <= rootCount)
                            break;
                    }
                }
            }
            const bool refused = earliest == m_syntaxDeclinedRoots &&
                !m_syntaxDeclinedInputs.empty() &&
                std::ranges::all_of(m_syntaxDeclinedInputs, [&](auto id) { return sm.isLatestData(id); });
            if (!refused && earliest > rootCount && earliest < paths.size() &&
                (!bundledNative || earliest > 1))
                captureCount = earliest - rootCount;
        }
    }
    std::shared_ptr<syntax::SyntaxTree> tree;
    if (prefix) {
        auto suffixOptions = parseOptions;
        auto pp = suffixOptions.getOrDefault<parsing::PreprocessorOptions>();
        pp.predefines.clear();
        pp.undefines.clear();
        if (auto compiled = parseOptions.get<syntax::PrecompiledUvmSyntax>();
            compiled && compiled->forbidSourceParsing)
            pp.precompiledSourceRoot = compiled->root;
        suffixOptions.set(pp);
        std::shared_ptr<syntax::SyntaxTree> suffix;
        size_t reusedLookups = 0;
        try {
            SourceManager::RecordedLookupScope replayLookups(lookupProof);
            suffix = captureCount
                         ? syntax::SyntaxTree::afterCachedPrefixWithCheckpoint(
                               prefix, buffers.subspan(rootCount), captureCount, suffixOptions)
                         : syntax::SyntaxTree::afterCachedPrefix(
                               prefix, buffers.subspan(rootCount), suffixOptions);
            reusedLookups = replayLookups.reusedLookups();
        }
        catch (const lsp::RequestCancelled&) {
            throw;
        }
        catch (...) {
            if (frozenFallback || nativeCheckpoint || scopedLookupProof)
                certifyNativeSuffix();
            throw;
        }
        probe.mark("captured-prefix-required-parse");
        if (frozenFallback || nativeCheckpoint || (scopedLookupProof && reusedLookups))
            certifyNativeSuffix();
        if (reusedLookups && frozenFallback)
            m_frozenSources->noteNativeLookupReuses(reusedLookups);
        tree = nativeCheckpoint
            ? syntax::SyntaxTree::withCachedPrefixOwnedSuffix(prefix, std::move(suffix), parseOptions)
            : syntax::SyntaxTree::withCachedPrefixOwnedSuffix(prefix, std::move(suffix));
        probe.mark("captured-prefix-compose");
    }
    else if (captureCount) {
        tree = syntax::SyntaxTree::fromBuffersWithCheckpoint(buffers, sm, parseOptions,
                                                            captureCount);
        probe.mark("captured-prefix-required-parse");
    }
    else {
        return {};
    }
    if (captureCount) {
        check();
        if (nativeCheckpoint && inputRevision != m_snapshotRevision)
            throw lsp::RequestFailed("Configured syntax changed during native prefix capture");
        // This tree is already required by the current analysis. Retain the
        // capture without walking its prefix while the first query is waiting.
        const auto retained = tree->getRetainedSyntaxBytes();
        if (fitsBudget(retained)) {
            m_pendingSyntaxPrefix = tree;
            m_pendingSyntaxRoots = rootCount + captureCount;
            m_syntaxPrefixBytes = retained - baseSyntaxBytes;
            ++m_syntaxPrefixCaptures;
            probe.mark("captured-prefix-pending");
        }
        else {
            ++m_syntaxPrefixRefusals;
            rememberDecline(tree->getSourceBufferIds(), rootCount + captureCount);
            probe.mark("captured-prefix-budget-refusal");
        }
    }
    if (prefix && !frozenFallback && !nativeCheckpoint)
        ++m_scopeResumes;
    if (usedNativeUvmArchive)
        *usedNativeUvmArchive = bundledNative;
    return tree;
}

bool ServerDriver::isTrustedScopeSource(const std::filesystem::path& path) const {
    return m_trustedScopes &&
           m_trustedScopes->files.contains(path.lexically_normal().generic_string());
}

rfl::Generic ServerDriver::scopeLibraryStatus() const {
    struct SyntaxReplay {
        bool enabled, budgetUnlimited;
        uint64_t budgetBytes;
        size_t chargedBytes, pendingRoots, cachedRoots;
        uint64_t captures, hits, refusals, witnessFailures, boundaryScans;
        bool reloadPending, startupJournalPending;
    };
    struct Coverage {
        std::vector<std::string> requestedPackages, requestedModules, requestedInstances;
        size_t preparedDeclarations, retainedRoots, lastModelImportedRoots;
    };
    struct Status {
        bool enabled, prepared, budgetUnlimited;
        uint64_t generation, consumers, syntaxResumes, namespaceDeclines;
        size_t chargedBytes, astBytes, fixedSourceFiles;
        std::vector<std::string> packages, definitions;
        bool hasUnitDeclarations = false;
        std::vector<FrozenInstanceCache::Selection> instances;
        std::vector<std::string> lastModelSharedRoots;
        TrustedImportStatus lastModelLibraryImport;
        bool lastModelCurrent;
        bool instanceBodiesShared;
        ScopeBodyCache::Stats bodies;
        std::string reason;
        ScopePreparationReport preparation;
        size_t preparationReportBytes;
        std::vector<std::string> nativeRemainderFiles;
        Coverage coverage;
        SyntaxReplay syntaxReplay;
    };
    const auto& library = m_trustedScopes;
    const auto bodies = m_scopeBodies ? m_scopeBodies->status() : ScopeBodyCache::Stats{};
    const auto config = m_config.frozenSources.value().value_or(Config::FrozenSourcesConfig{});
    const auto syntaxLimit = m_config.syntaxPrefixBudgetMiB();
    const auto& preparation = library && library->preparationReport
                                  ? library->preparationReport : m_scopePreparationReport;
    std::vector<std::string> nativeRemainders;
    if (library) {
        nativeRemainders.assign(library->nativeRemainderFiles.begin(),
                                library->nativeRemainderFiles.end());
        std::ranges::sort(nativeRemainders);
    }
    return rfl::to_generic(
        Status{m_config.experimentalScopeSemanticCache.value(), bool(library),
               !m_config.scopeSemanticBudgetMiB(),
               library ? library->generation : 0, library ? library->consumers.load() : 0,
               m_scopeResumes, library ? library->namespaceDeclines.load() : 0,
               library ? std::max(library->semanticBytes, bodies.baseBytes) + bodies.ownerBytes + bodies.pinnedBytes +
                             bodies.admissionBytes
                       : 0,
               library ? library->compilation->getTotalBytesAllocated() : 0,
               library ? library->files.size() : 0,
               library ? library->packages : std::vector<std::string>{},
               library ? library->definitions : std::vector<std::string>{},
               library && library->hasUnitDeclarations, m_scopeInstanceSelections,
               comp ? comp->lastModelSharedRoots() : std::vector<std::string>{},
               comp ? comp->lastModelLibraryImport() : TrustedImportStatus{},
               comp && comp->hasCurrentModel(),
               comp && !comp->lastModelSharedRoots().empty(),
               bodies, m_scopeReason,
               preparation ? *preparation : ScopePreparationReport{},
               preparation ? preparation->chargedBytes() : 0,
               std::move(nativeRemainders),
               Coverage{config.packages.value(), config.modules.value(), config.instances.value(),
                   preparation ? preparation->preparedDeclarations : 0,
                   bodies.retainedRoots.size(), comp ? comp->lastModelSharedRoots().size() : 0},
               SyntaxReplay{m_config.experimentalSyntaxPrefixCache.value(), !syntaxLimit,
                   uint64_t(syntaxLimit.value_or(0)) * 1024 * 1024,
                   m_syntaxPrefixBytes, m_pendingSyntaxRoots, m_syntaxPrefixRoots,
                   m_syntaxPrefixCaptures, m_syntaxPrefixHits, m_syntaxPrefixRefusals,
                   m_syntaxPrefixWitnessFailures, m_syntaxPrefixBoundaryScans,
                   hasStaleSyntaxPrefixInputs(), m_pendingSyntaxPrefix && !m_pendingSyntaxRoots}});
}
} // namespace server
