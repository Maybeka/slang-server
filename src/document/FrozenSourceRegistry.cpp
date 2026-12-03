// SPDX-License-Identifier: MIT
#include "document/FrozenSourceRegistry.h"

#include "diagnostics/DiagnosticSnapshotCodec.h"
#include "lsp/RequestContext.h"
#include "util/SlangExtensions.h"
#include "util/UvmPhaseTrace.h"
#include <algorithm>
#include <rfl/json.hpp>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/util/SmallVector.h"

namespace server {
using namespace slang;
namespace {
std::filesystem::path containingRoot(const SourceManager& sm, SourceLocation location);

bool hasLiteralMacroOverride(std::span<const syntax::SyntaxTree* const> prefixes,
                             std::span<const SourceBuffer> suffix,
                             const FrozenSourceRegistry::ResumeInputs* edited,
                             std::span<const std::filesystem::path> suffixPaths,
                             FrozenSourceRegistry::Statistics& statistics) {
    std::unordered_set<std::string_view> names;
    if (prefixes.empty())
        return false;
    auto identifier = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '$';
    };
    auto whitespace = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
    };
    auto hasOverride = [&](const SourceBuffer& buffer) {
        ++statistics.preflightSourceScans;
        const std::string_view text(buffer.data.data(), buffer.data.size());
        size_t offset = 0;
        while ((offset = text.find('`', offset)) != std::string_view::npos) {
            const auto start = ++offset;
            while (offset < text.size() && identifier(text[offset]))
                ++offset;
            const auto directive = text.substr(start, offset - start);
            if (directive == "undefineall")
                return true;
            if (directive != "define" && directive != "undef")
                continue;
            while (offset < text.size() && whitespace(text[offset]))
                ++offset;
            const auto nameStart = offset;
            while (offset < text.size() && identifier(text[offset]))
                ++offset;
            if (offset == nameStart)
                continue;
            if (names.empty()) {
                ++statistics.preflightMacroIndexBuilds;
                for (const auto* prefix : prefixes)
                    for (const auto* definition : prefix->getDefinedMacros())
                        names.insert(definition->name.valueText());
            }
            if (names.contains(text.substr(nameStart, offset - nameStart)))
                return true;
        }
        return false;
    };
    if (std::ranges::any_of(suffix, hasOverride))
        return true;
    if (!edited || !edited->previousUnit)
        return false;
    // Only inspect the previous graph after finding a potential override in
    // an edited buffer. It can decline reuse, but cannot certify any input.
    auto& sm = edited->previousUnit->sourceManager();
    for (auto buffer : edited->overlays) {
        const std::string_view text(buffer.data.data(), buffer.data.size());
        if (text.find("`undef") == std::string_view::npos &&
            text.find("`define") == std::string_view::npos)
            continue;
        if (!hasOverride(buffer))
            continue;
        const auto& path = sm.getFullPath(buffer.id);
        for (auto old : edited->previousUnit->getSourceBufferIds()) {
            auto parent = sm.getIncludedFrom(old);
            if (parent && sm.getFullPath(old) == path && !sm.isLatestData(old) &&
                std::ranges::find(suffixPaths, containingRoot(sm, parent)) != suffixPaths.end())
                return true;
        }
    }
    return false;
}
std::vector<std::filesystem::path> orderedRoots(const syntax::SyntaxTree& tree) {
    std::vector<std::filesystem::path> result;
    const auto& sm = tree.sourceManager();
    for (auto id : tree.getSourceBufferIds())
        if (!sm.getIncludedFrom(id).valid())
            result.push_back(sm.getFullPath(id));
    std::reverse(result.begin(), result.end());
    return result;
}
std::filesystem::path containingRoot(const SourceManager& sm, SourceLocation location) {
    location = sm.getFullyExpandedLoc(location);
    while (location.valid() && location != SourceLocation::NoLocation) {
        auto parent = sm.getIncludedFrom(location.buffer());
        if (!parent.valid())
            return sm.getFullPath(location.buffer());
        location = sm.getFullyExpandedLoc(parent);
    }
    return {};
}

struct FrozenDeclarationMatch {
    const syntax::ModuleDeclarationSyntax* declaration = nullptr;
    size_t owner = 0;
    bool ambiguous = false;
    bool added = false;
};
using DeclarationMatches = std::unordered_map<std::string_view, FrozenDeclarationMatch>;
struct FrozenDeclarationMatches {
    DeclarationMatches packages, modules;
};

template<typename VisitUnits>
FrozenDeclarationMatches findFrozenDeclarations(std::span<const std::string> packages,
                                                std::span<const std::string> modules,
                                                VisitUnits visitUnits) {
    FrozenDeclarationMatches result;
    auto& [packageMatches, moduleMatches] = result;
    for (const auto& name : packages)
        packageMatches.try_emplace(name);
    for (const auto& name : modules)
        moduleMatches.try_emplace(name);
    visitUnits([&](const syntax::ModuleDeclarationSyntax* node, size_t owner) {
        DeclarationMatches* matches;
        switch (node->kind) {
            case syntax::SyntaxKind::PackageDeclaration:
                matches = &packageMatches;
                break;
            case syntax::SyntaxKind::ModuleDeclaration:
            case syntax::SyntaxKind::InterfaceDeclaration:
            case syntax::SyntaxKind::ProgramDeclaration:
                matches = &moduleMatches;
                break;
            default:
                return false;
        }
        const auto found = matches->find(node->header->name.valueText());
        if (found == matches->end())
            return false;
        auto& match = found->second;
        if (match.declaration)
            match.ambiguous = true;
        else {
            match.declaration = node;
            match.owner = owner;
        }
        return true;
    });
    return result;
}

FrozenDeclarationMatches findFrozenDeclarations(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> units,
    std::span<const std::string> packages, std::span<const std::string> modules) {
    return findFrozenDeclarations(packages, modules, [&](const auto& collect) {
        for (size_t i = 0; i < units.size(); ++i)
            for (const auto& [node, _] : units[i]->getMetadata().nodeMeta)
                collect(node, i);
    });
}
} // namespace

std::optional<FrozenSourceRegistry::LookupContext> FrozenSourceRegistry::makeLookupContext(
    const FrozenSourcePlan& plan, std::span<const SourceBuffer> roots, const SourceManager& sm,
    const Bag& options) {
    LookupContext identity{.library = roots.front().library};
    if (!plan.independent)
        identity.sortKeys.resize(roots.size());
    if (!sm.matchOrderedSourceRoots(roots, plan.roots, identity.sortKeys))
        return std::nullopt;
    identity.options = rfl::json::write(diagnostic_snapshot::captureOptionsForLocalArchive(options));
    identity.cwd = std::filesystem::current_path().string();
    if (const auto* archive = options.get<syntax::PrecompiledUvmSyntax>(); archive && archive->tree) {
        identity.archive = archive->tree;
        identity.archiveRoot = archive->root;
        identity.archiveEntry = archive->entry;
        identity.forbidArchiveSourceParsing = archive->forbidSourceParsing;
    }
    return identity;
}

FrozenSourceRegistry::Entry::Entry(const FrozenSourcePlan& plan, LookupContext context, Tree tree,
                                    bool nativeSeed) :
    packages(plan.packages), modules(plan.modules), context(std::move(context)), tree(std::move(tree)),
    frozenRoots(plan.frozenRootCount), nativeRoots(nativeSeed ? frozenRoots : 0),
    independent(plan.independent), nativeSeed(nativeSeed) {
    roots.reserve(plan.roots.size());
    for (const auto& path : plan.roots)
        roots.push_back(path.native());
    auto vectorBytes = [](const auto& names) {
        using Name = typename std::decay_t<decltype(names)>::value_type;
        size_t result = names.capacity() * sizeof(Name);
        for (const auto& name : names)
            result += (name.capacity() + 1) * sizeof(typename Name::value_type);
        return result;
    };
    bytes = sizeof(Entry) + this->context.options.capacity() + this->context.cwd.capacity() + 2 +
            this->context.sortKeys.capacity() * sizeof(uint64_t) + vectorBytes(roots) +
            vectorBytes(packages) + vectorBytes(modules) + this->tree->getRetainedSyntaxBytes() +
            this->tree->getRetainedSourceBytes();
    if (this->context.archive) {
        bytes += (this->context.archiveRoot.native().capacity() +
                  this->context.archiveEntry.native().capacity() + 2) *
                 sizeof(std::filesystem::path::value_type);
    }
}

bool FrozenSourceRegistry::Entry::matchesContext(const FrozenSourcePlan& candidate,
                                                  const LookupContext& identity) const {
    return independent == candidate.independent && context == identity &&
           std::ranges::equal(roots, candidate.roots, {}, std::identity{},
                              &std::filesystem::path::native);
}

bool FrozenSourceRegistry::Entry::matchesSelection(const FrozenSourcePlan& candidate) const {
    return frozenRoots == candidate.frozenRootCount && packages == candidate.packages &&
           modules == candidate.modules;
}

namespace {
FrozenSourcePlans buildFrozenSourcePlans(std::span<const std::shared_ptr<syntax::SyntaxTree>> units,
                                         std::span<const std::string> packages,
                                         std::span<const std::string> modules,
                                         FrozenDeclarationMatches matches) {
    FrozenSourcePlans result;
    auto& [packageMatches, moduleMatches] = matches;

    struct UnitRoots {
        std::vector<std::filesystem::path> paths;
        std::unordered_map<std::filesystem::path, size_t> positions;
        size_t planIndex = SIZE_MAX;
    };
    std::unordered_map<size_t, UnitRoots> indexedRoots;
    result.selections.reserve(packages.size() + modules.size());
    auto select = [&](const std::string& name, bool module, FrozenDeclarationMatch& match) {
        FrozenSelectionStatus status;
        (module ? status.module : status.package) = name;
        const std::string label = module ? "module" : "package";
        if (name.empty() || !match.declaration)
            status.reason = label + " was not found in configured compilation inputs";
        else if (match.ambiguous)
            status.reason = label + " selection is ambiguous across configured declarations";
        else {
            const auto& tree = *units[match.owner];
            auto [index, inserted] = indexedRoots.try_emplace(match.owner);
            auto& roots = index->second;
            if (inserted) {
                roots.paths = orderedRoots(tree);
                roots.positions.reserve(roots.paths.size());
                for (size_t i = 0; i < roots.paths.size(); ++i)
                    roots.positions.try_emplace(roots.paths[i], i);
            }
            if (!match.added) {
                const auto& sm = tree.sourceManager();
                const auto first = roots.positions.find(
                    containingRoot(sm, match.declaration->getFirstToken().location()));
                const auto last = roots.positions.find(
                    containingRoot(sm, match.declaration->getLastToken().location()));
                if (first != roots.positions.end() && last != roots.positions.end()) {
                    if (roots.planIndex == SIZE_MAX) {
                        roots.planIndex = result.units.size();
                        result.units.push_back({.roots = std::move(roots.paths)});
                    }
                    auto& plan = result.units[roots.planIndex];
                    (module ? plan.modules : plan.packages).push_back(name);
                    plan.frozenRootCount =
                        std::max(plan.frozenRootCount, std::max(first->second, last->second) + 1);
                    match.added = true;
                }
            }
            status.resolved = match.added;
            status.reason = status.resolved
                                ? "complete ordered input roots selected"
                                : label + " does not map to complete native source roots";
        }
        result.selections.push_back(std::move(status));
    };
    for (const auto& name : packages)
        select(name, false, packageMatches.at(name));
    for (const auto& name : modules)
        select(name, true, moduleMatches.at(name));
    return result;
}
} // namespace

FrozenSourcePlans planFrozenSources(std::span<const std::shared_ptr<syntax::SyntaxTree>> units,
                                    std::span<const std::string> packages,
                                    std::span<const std::string> modules) {
    if (packages.empty() && modules.empty())
        return {};
    return buildFrozenSourcePlans(units, packages, modules,
                                  findFrozenDeclarations(units, packages, modules));
}

FrozenSourcePlans FrozenSourcePlanner::plan(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> units,
    std::span<const std::string> packages, std::span<const std::string> modules) {
    if (!std::ranges::equal(packages, m_packages) || !std::ranges::equal(modules, m_modules)) {
        clear();
        m_packages.assign(packages.begin(), packages.end());
        m_modules.assign(modules.begin(), modules.end());
    }
    if (packages.empty() && modules.empty())
        return {};

    ++m_generation;
    auto matches = findFrozenDeclarations(packages, modules, [&](const auto& collect) {
        for (size_t i = 0; i < units.size(); ++i) {
            const auto& tree = units[i];
            auto& entry = m_units[tree.get()];
            if (entry.tree.lock() == tree) {
                for (auto* node : entry.declarations)
                    collect(node, i);
            }
            else {
                Unit replacement{.tree = tree};
                ++m_declarationScans;
                for (const auto& [node, _] : tree->getMetadata().nodeMeta)
                    if (collect(node, i))
                        replacement.declarations.push_back(node);
                entry = std::move(replacement);
            }
            entry.generation = m_generation;
        }
    });
    std::erase_if(m_units, [&](const auto& entry) {
        return entry.second.generation != m_generation;
    });
    return buildFrozenSourcePlans(units, packages, modules, std::move(matches));
}

std::set<std::string> FrozenSourcePlanner::collectAllowedPaths(
    std::span<const std::shared_ptr<syntax::SyntaxTree>> units,
    std::span<const FrozenSourcePlan> plans) {
    flat_hash_set<std::filesystem::path> selectedRoots;
    for (const auto& plan : plans)
        selectedRoots.insert(plan.roots.begin(), plan.roots.begin() + plan.frozenRootCount);

    std::set<std::string> allowed;
    auto collect = [&](const syntax::SyntaxTree& tree, std::set<std::string>& paths) {
        ++m_allowedPathScans;
        tree.sourceManager().collectSourcePathsFromRoots(tree.getSourceBufferIds(), selectedRoots,
                                                        paths);
    };
    if (units.size() == 1) {
        if (!selectedRoots.empty())
            collect(*units.front(), allowed);
        return allowed;
    }

    const bool rootsChanged = selectedRoots != m_selectedRoots;
    if (rootsChanged) {
        for (auto& [_, unit] : m_units)
            unit.allowedPaths.reset();
    }
    if (selectedRoots.empty()) {
        m_selectedRoots.clear();
        return allowed;
    }
    for (const auto& tree : units) {
        const auto entry = m_units.find(tree.get());
        if (entry == m_units.end() || entry->second.tree.lock() != tree) {
            collect(*tree, allowed);
            continue;
        }
        auto& cached = entry->second.allowedPaths;
        // An unchanged tree can still refer to a buffer replaced by the editor.
        if (!cached || !hasValidBuffers(tree->sourceManager(), tree)) {
            std::set<std::string> paths;
            collect(*tree, paths);
            cached = std::move(paths);
        }
        allowed.insert(cached->begin(), cached->end());
    }
    if (rootsChanged)
        m_selectedRoots = std::move(selectedRoots);
    return allowed;
}

bool frozenSourceSelectionsPresent(const std::shared_ptr<syntax::SyntaxTree>& tree,
                                   std::span<const std::string> packages,
                                   std::span<const std::string> modules) {
    if (packages.empty() && modules.empty())
        return true;
    const auto matches = findFrozenDeclarations(std::span(&tree, 1), packages, modules);
    const auto& sm = tree->sourceManager();
    flat_hash_set<std::filesystem::path> requiredRoots;
    auto collectRoots = [&](const auto& selections) {
        for (const auto& [name, match] : selections) {
            if (name.empty() || !match.declaration || match.ambiguous)
                return false;
            requiredRoots.insert(
                containingRoot(sm, match.declaration->getFirstToken().location()));
            requiredRoots.insert(
                containingRoot(sm, match.declaration->getLastToken().location()));
        }
        return true;
    };
    if (!collectRoots(matches.packages) || !collectRoots(matches.modules))
        return false;

    // Replay needs membership only. The full planner also copies ordered roots,
    // computes the frozen boundary, and builds human-readable selection status.
    for (auto id : tree->getSourceBufferIds()) {
        if (!sm.getIncludedFrom(id).valid()) {
            requiredRoots.erase(sm.getFullPath(id));
            if (requiredRoots.empty())
                return true;
        }
    }
    return false;
}

void FrozenSourceRegistry::clear(std::string reason) {
    m_entries.clear();
    m_statistics.retainedBytes = 0;
    m_statistics.lastReason = std::move(reason);
}
bool FrozenSourceRegistry::offerNativePrefix(const FrozenSourcePlan& plan,
                                             std::span<const SourceBuffer> roots, SourceManager& sm,
                                             const Bag& options, Tree tree) {
    if (!m_budgetBytes || !tree || !plan.frozenRootCount || plan.frozenRootCount > roots.size() ||
        roots.size() != plan.roots.size() || &tree->sourceManager() != &sm ||
        tree->getSourceLibrary() != roots.front().library ||
        !tree->isPrefixResumeSafe().value_or(false) ||
        tree->getPrefixSourceEffects().value_or(true) || !hasValidBuffers(sm, tree) ||
        std::ranges::any_of(tree->diagnostics(), [](const auto& diag) { return diag.isError(); }))
        return false;
    if (!std::ranges::equal(orderedRoots(*tree),
                            std::span(plan.roots).first(plan.frozenRootCount)))
        return false;
    auto context = makeLookupContext(plan, roots, sm, options);
    if (!context || context->archive || tree->options().get<syntax::PrecompiledUvmSyntax>() ||
        rfl::json::write(diagnostic_snapshot::captureOptions(tree->options())) !=
            context->options)
        return false;
    for (size_t i = 0; i < roots.size(); ++i)
        if (roots[i].library != roots.front().library)
            return false;
    std::vector<BufferID> treeRoots;
    flat_hash_set<BufferID> own;
    for (auto id : tree->getSourceBufferIds()) {
        own.insert(id);
        if (!sm.getIncludedFrom(id).valid())
            treeRoots.push_back(id);
    }
    std::reverse(treeRoots.begin(), treeRoots.end());
    for (size_t i = 0; i < treeRoots.size(); ++i)
        if (sm.getSortKey(treeRoots[i]) != (plan.independent ? sm.getSortKey(roots[i].id)
                                                            : context->sortKeys[i]))
            return false;
    for (auto id : tree->getPredefineBufferIds())
        own.insert(id);
    auto external = [&](const syntax::DefineDirectiveSyntax* definition) {
        if (!definition)
            return false;
        auto location = sm.getFullyOriginalLoc(definition->name.location());
        return location.valid() && location != SourceLocation::NoLocation &&
               !own.contains(location.buffer());
    };
    for (auto definition : tree->getDefinedMacros())
        if (external(definition))
            return false;
    for (const auto& ref : tree->getMacroRefs())
        if (external(ref.definition))
            return false;
    if (!frozenSourceSelectionsPresent(tree, plan.packages, plan.modules))
        return false;
    if (m_owner != &sm) {
        clear("source manager changed");
        m_owner = &sm;
    }
    for (const auto& entry : m_entries)
        if (entry.matchesSelection(plan) && entry.matchesContext(plan, *context))
            return false;
    Entry entry(plan, std::move(*context), std::move(tree), true);
    if (entry.bytes > m_budgetBytes)
        return false;
    while (!m_entries.empty() && entry.bytes > m_budgetBytes - m_statistics.retainedBytes) {
        m_statistics.retainedBytes -= m_entries.front().bytes;
        m_entries.erase(m_entries.begin());
        ++m_statistics.evictions;
    }
    m_statistics.retainedBytes += entry.bytes;
    ++m_statistics.nativeSeeds;
    m_entries.push_back(std::move(entry));
    m_statistics.lastReason = "native checkpoint staged; current input witness still required";
    return true;
}
FrozenSourceRegistry::Tree FrozenSourceRegistry::prepare(const FrozenSourcePlan& plan,
                                                         std::span<const SourceBuffer> roots,
                                                         SourceManager& sm, const Bag& options,
                                                         const Witness& witness) {
    return prepareImpl(plan, roots, sm, options, witness, false);
}
FrozenSourceRegistry::Tree FrozenSourceRegistry::prepareImpl(
    const FrozenSourcePlan& plan, std::span<const SourceBuffer> roots, SourceManager& sm,
    const Bag& options, const Witness& witness, bool checkSuffix, Tree* native,
    const ResumeInputs* resumeInputs) {
    if (!witness || !plan.frozenRootCount || plan.frozenRootCount > roots.size() ||
        plan.roots.size() != roots.size())
        throw std::invalid_argument(
            "a complete source plan and current input witness are required");
    if (!m_budgetBytes) {
        decline("cache retention disabled by budget");
        return {};
    }
    const auto* pp = options.get<parsing::PreprocessorOptions>();
    if (pp && (pp->bufferChangeCB || !pp->keywordMapping.empty())) {
        decline("callbacks and keyword mappings cannot be checkpointed");
        return {};
    }
    if (m_owner != &sm) {
        clear("source manager changed");
        m_owner = &sm;
    }
    if (std::ranges::any_of(roots, [&](const auto& root) {
            return root.library != roots.front().library;
        }))
        throw std::invalid_argument("source libraries differ within the selected group");
    auto context = makeLookupContext(plan, roots, sm, options);
    if (!context)
        throw std::invalid_argument("source root order differs from the selected plan");
    ++m_statistics.lookupKeyBuilds;
    const bool checkMacros = checkSuffix && plan.frozenRootCount < roots.size();
    auto matchesContext = [&](const Entry& entry) {
        ++m_statistics.lookupContextChecks;
        return entry.matchesContext(plan, *context);
    };
    auto match = m_entries.end();
    SmallVector<const syntax::SyntaxTree*> prefixes;
    // A matching entry can serve both the conservative macro check and the
    // subsequent admission. Its ordered roots and options need one comparison.
    for (auto entry = m_entries.begin(); entry != m_entries.end(); ++entry) {
        const bool selected = entry->matchesSelection(plan);
        const bool forAdmission = selected && match == m_entries.end();
        const bool forPreflight = checkMacros && !entry->tree->getDefinedMacros().empty() &&
            (selected || (entry->nativeRoots && entry->nativeRoots <= plan.frozenRootCount));
        if ((!forAdmission && !forPreflight) || !matchesContext(*entry))
            continue;
        if (forAdmission)
            match = entry;
        if (forPreflight)
            prefixes.push_back(entry->tree.get());
        if (!checkMacros)
            break;
    }
    if (checkMacros) {
        if (resumeInputs && resumeInputs->startupFrozenPrefix)
            prefixes.push_back(resumeInputs->startupFrozenPrefix.get());
        if (hasLiteralMacroOverride(prefixes, roots.subspan(plan.frozenRootCount), resumeInputs,
                                    std::span(plan.roots).subspan(plan.frozenRootCount),
                                    m_statistics)) {
            // A stale entry can only cause a conservative native miss.
            // Actual reuse below still requires the full current witness.
            decline("literal source may override a retained macro; native parsing required");
            ++m_statistics.preflightDeclines;
            return {};
        }
    }
    const bool useRequestWitness = resumeInputs && resumeInputs->hasRequestWitness && checkMacros;
    if (match != m_entries.end()) {
        if (hasValidBuffers(sm, match->tree) && (useRequestWitness || witness(*match->tree))) {
            if (useRequestWitness)
                ++m_statistics.requestWitnessReuses;
            if (match->nativeSeed) {
                ++m_statistics.nativeSeedUses;
                match->nativeSeed = false;
            }
            auto entry = std::move(*match);
            auto tree = entry.tree;
            m_entries.erase(match);
            m_entries.push_back(std::move(entry));
            ++m_statistics.hits;
            if (plan.independent)
                ++m_statistics.independentHits;
            m_statistics.lastReason = "current input witness accepted";
            return tree;
        }
        m_statistics.retainedBytes -= match->bytes;
        m_entries.erase(match);
        ++m_statistics.invalidations;
        m_statistics.lastReason = "source or lookup witness changed";
    }
    auto usablePrefix = [&](const Tree& candidate) {
        return std::ranges::none_of(candidate->diagnostics(), &Diagnostic::isError) &&
               candidate->isPrefixResumeSafe().value_or(false) &&
               !candidate->getPrefixSourceEffects().value_or(true) && hasValidBuffers(sm, candidate);
    };
    Tree tree;
    bool fromStartup = false;
    if (resumeInputs && resumeInputs->startupFrozenPrefix) {
        const auto& startup = resumeInputs->startupFrozenPrefix;
        if (&startup->sourceManager() == &sm && startup->getSourceLibrary() == roots.front().library &&
            usablePrefix(startup) &&
            std::ranges::equal(orderedRoots(*startup), std::span(plan.roots).first(plan.frozenRootCount)) &&
            frozenSourceSelectionsPresent(startup, plan.packages, plan.modules)) {
            tree = startup;
            fromStartup = true;
        }
    }
    std::optional<size_t> usedSeed;
    if (!tree && plan.frozenRootCount > 1) {
        std::optional<size_t> candidate;
        for (size_t i = 0; i < m_entries.size();) {
            const auto& entry = m_entries[i];
            if (!entry.nativeRoots || entry.nativeRoots >= plan.frozenRootCount ||
                (candidate && entry.nativeRoots <= m_entries[*candidate].nativeRoots) ||
                !matchesContext(entry)) {
                ++i;
                continue;
            }
            // Only a seed that could serve this lookup needs its buffers checked.
            if (!hasValidBuffers(sm, entry.tree)) {
                m_statistics.retainedBytes -= entry.bytes;
                m_entries.erase(m_entries.begin() + i);
                ++m_statistics.invalidations;
                continue;
            }
            candidate = i++;
        }
        if (candidate) {
            const auto& seed = m_entries[*candidate];
            if (witness(*seed.tree)) {
                usedSeed = candidate;
                tree = syntax::SyntaxTree::extendCachedPrefix(
                    seed.tree,
                    roots.subspan(seed.nativeRoots, plan.frozenRootCount - seed.nativeRoots),
                    options);
                ++m_statistics.nativeSeedUses;
            }
        }
    }
    auto supportsInteriorCapture = [&] {
        if (!context->archive)
            return !(pp && pp->captureUvmPrefix && pp->matchesUvmPrefixRoot(plan.roots.front()));
        // The SDK captures after the requested project root in the archive's
        // native suffix and then transfers that checkpoint to the joined unit.
        const auto entry = context->archiveEntry.empty() ? context->archiveRoot / "uvm_pkg.sv"
                                                        : context->archiveEntry;
        return plan.frozenRootCount > 1 && plan.roots.front() == entry &&
               std::ranges::count(plan.roots, entry) == 1 &&
               context->archive->isPrefixResumeSafe().value_or(false);
    };
    if (!tree && native && !plan.independent && plan.frozenRootCount < roots.size() &&
        m_budgetBytes == std::numeric_limits<size_t>::max() && supportsInteriorCapture() &&
        [&] {
            flat_hash_set<BufferID> ids;
            ids.reserve(roots.size());
            return std::ranges::all_of(roots, [&](auto root) { return ids.insert(root.id).second; });
        }()) {
        *native = syntax::SyntaxTree::fromBuffersWithCheckpoint(roots, sm, options,
                                                               plan.frozenRootCount);
        try {
            if (auto macros = (*native)->getCapturedPrefixMacros()) {
                tree = syntax::SyntaxTree::preparedSourcePrefix(*native);
                if (tree)
                    validateUvmMacroEnvironment(*tree, **native, true, macros);
            }
        }
        catch (const lsp::RequestCancelled&) {
            throw;
        }
        catch (const std::exception& error) {
            decline(error.what());
            return {};
        }
        if (!tree) {
            decline("native parse did not produce a reusable source boundary");
            return {};
        }
    }
    if (!tree)
        tree = syntax::SyntaxTree::fromBuffersWithCheckpoint(roots.first(plan.frozenRootCount), sm,
                                                             options);
    if (!fromStartup && !frozenSourceSelectionsPresent(tree, plan.packages, plan.modules)) {
        decline("selected scope declarations changed; native planning required");
        return {};
    }
    if ((!fromStartup && !usablePrefix(tree)) ||
        (!(fromStartup && useRequestWitness) && !witness(*tree))) {
        ++m_statistics.declines;
        m_statistics.lastReason = "unsupported directives or unproven input witness";
        return {};
    }
    Entry entry(plan, std::move(*context), tree);
    if (entry.bytes > m_budgetBytes) {
        ++m_statistics.declines;
        m_statistics.lastReason = "prepared group exceeds the cache budget";
        return {};
    }
    if (usedSeed) {
        const auto seed = m_entries.begin() + *usedSeed;
        m_statistics.retainedBytes -= seed->bytes;
        m_entries.erase(seed);
    }
    while (!m_entries.empty() && entry.bytes > m_budgetBytes - m_statistics.retainedBytes) {
        m_statistics.retainedBytes -= m_entries.front().bytes;
        m_entries.erase(m_entries.begin());
        ++m_statistics.evictions;
    }
    m_statistics.retainedBytes += entry.bytes;
    ++m_statistics.preparations;
    if (plan.independent)
        ++m_statistics.independentPreparations;
    m_statistics.lastReason = "prepared complete input group";
    m_entries.push_back(std::move(entry));
    return tree;
}
FrozenSourceRegistry::Tree FrozenSourceRegistry::resume(const FrozenSourcePlan& plan,
                                                        std::span<const SourceBuffer> roots,
                                                        SourceManager& sm, const Bag& options,
                                                        const Witness& witness,
                                                        Tree* nativeFallback,
                                                        const ResumeInputs* resumeInputs) {
    if (nativeFallback)
        nativeFallback->reset();
    auto prefix = prepareImpl(plan, roots, sm, options, witness, true, nativeFallback,
                              resumeInputs);
    if (!prefix || plan.frozenRootCount == roots.size())
        return prefix;
    if (nativeFallback && *nativeFallback)
        return std::exchange(*nativeFallback, {});
    const bool extended = nativeFallback && resumeInputs && resumeInputs->nativePrefix &&
                          resumeInputs->nativeRoots > plan.frozenRootCount &&
                          resumeInputs->nativeRoots < roots.size() &&
                          &resumeInputs->nativePrefix->sourceManager() == &sm &&
                          hasValidBuffers(sm, resumeInputs->nativePrefix) &&
                          std::ranges::equal(orderedRoots(*resumeInputs->nativePrefix),
                                             std::span(plan.roots).first(resumeInputs->nativeRoots));
    const auto& parsePrefix = extended ? resumeInputs->nativePrefix : prefix;
    const size_t parsedRoots = extended ? resumeInputs->nativeRoots : plan.frozenRootCount;
    auto suffixOptions = options;
    auto pp = suffixOptions.getOrDefault<parsing::PreprocessorOptions>();
    pp.predefines.clear();
    pp.captureUvmPrefix = false;
    if (const auto* archive = options.get<syntax::PrecompiledUvmSyntax>(); archive && archive->tree) {
        // CLI undefines already ran before parsing the archived UVM tree.
        pp.undefines.clear();
        if (archive->forbidSourceParsing)
            pp.precompiledSourceRoot = archive->root;
    }
    suffixOptions.set(pp);
    Tree tree;
    std::optional<std::string> macroDecline;
    UvmPhaseTrace phases(extended);
    size_t reusedLookups = 0;
    try {
        // With a native output, finish preprocessing even if an indirect
        // override prevents freezing. The exact prefix remains valid for
        // native parsing; a protected parse would discard the partial suffix.
        Tree suffix;
        {
            // Limit the recorded lookups to parsing this suffix. Its input
            // witness still runs afterwards before either route uses the tree.
            std::optional<SourceManager::RecordedLookupScope> lookups;
            if (extended && resumeInputs->hasRequestWitness)
                lookups.emplace(resumeInputs->extendedLookupProof);
            suffix = syntax::SyntaxTree::afterCachedPrefix(
                parsePrefix, roots.subspan(parsedRoots), suffixOptions, !nativeFallback);
            if (lookups)
                reusedLookups = lookups->reusedLookups();
        }
        phases.mark("frozen-extended-suffix-parse");
        if (!extended) {
            try {
                validateUvmMacroEnvironment(*prefix, *suffix);
            }
            catch (const std::runtime_error& error) {
                if (!nativeFallback)
                    throw;
                macroDecline = error.what();
            }
        }
        tree = syntax::SyntaxTree::withCachedPrefixOwnedSuffix(parsePrefix, std::move(suffix));
    }
    catch (const lsp::RequestCancelled&) {
        throw;
    }
    catch (const std::exception&) {
        // The suffix can record reads before rejecting reuse. Its failure must
        // not bypass the input proof that protects the native fallback.
        witness(*prefix);
        throw;
    }
    if (!witness(*tree)) {
        decline("suffix inputs failed their witness");
        return {};
    }
    m_statistics.nativeLookupReuses += reusedLookups;
    if (macroDecline) {
        decline(*macroDecline);
        *nativeFallback = std::move(tree);
        return {};
    }
    if (extended) {
        phases.mark("frozen-extended-suffix-witness");
        try {
            // The original boundary nodes prove the frozen macro environment
            // even when the intervening native prefix defines mutable macros.
            validateUvmMacroEnvironment(*parsePrefix, *tree, false, resumeInputs->frozenMacros);
        }
        catch (const std::runtime_error& error) {
            // This is already a complete, witnessed native result. An active
            // indirect override changes admission, without requiring a reparse.
            decline(error.what());
            *nativeFallback = std::move(tree);
            return {};
        }
        ++m_statistics.extendedResumes;
    }
    ++m_statistics.resumes;
    return tree;
}
} // namespace server
