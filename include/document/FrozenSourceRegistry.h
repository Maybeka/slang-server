// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "slang/syntax/SyntaxTree.h"

namespace server {
class FrozenInputsChanged : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
/// A plan names scopes but freezes complete ordered input roots. Earlier roots are
/// dependencies, never reordered or extracted from their preprocessing context.
struct FrozenSourcePlan {
    std::vector<std::string> packages;
    std::vector<std::filesystem::path> roots;
    size_t frozenRootCount = 0;
    bool independent = false;
    std::vector<std::string> modules;
};
struct FrozenSelectionStatus {
    std::string package;
    std::string reason;
    bool resolved = false;
    std::string module;
};
struct FrozenSourcePlans {
    std::vector<FrozenSourcePlan> units;
    std::vector<FrozenSelectionStatus> selections;
};
/// Keeps the selected declaration candidates from unchanged syntax trees.
/// Tree ownership remains with the native compilation.
class FrozenSourcePlanner {
public:
    FrozenSourcePlans plan(std::span<const std::shared_ptr<slang::syntax::SyntaxTree>> units,
                           std::span<const std::string> packages,
                           std::span<const std::string> modules);
    std::set<std::string> collectAllowedPaths(
        std::span<const std::shared_ptr<slang::syntax::SyntaxTree>> units,
        std::span<const FrozenSourcePlan> plans);
    void clear() {
        m_units.clear();
        m_selectedRoots.clear();
    }
    size_t declarationScans() const { return m_declarationScans; }
    size_t allowedPathScans() const { return m_allowedPathScans; }

private:
    struct Unit {
        std::weak_ptr<slang::syntax::SyntaxTree> tree;
        std::vector<const slang::syntax::ModuleDeclarationSyntax*> declarations;
        std::optional<std::set<std::string>> allowedPaths;
        size_t generation = 0;
    };
    std::unordered_map<const slang::syntax::SyntaxTree*, Unit> m_units;
    slang::flat_hash_set<std::filesystem::path> m_selectedRoots;
    std::vector<std::string> m_packages, m_modules;
    size_t m_generation = 0;
    size_t m_declarationScans = 0;
    size_t m_allowedPathScans = 0;
};
FrozenSourcePlans planFrozenSources(
    std::span<const std::shared_ptr<slang::syntax::SyntaxTree>> units,
    std::span<const std::string> packages, std::span<const std::string> modules = {});

/// Check that each selection is unique and maps to roots in this parsed prefix.
bool frozenSourceSelectionsPresent(const std::shared_ptr<slang::syntax::SyntaxTree>& tree,
                                   std::span<const std::string> packages,
                                   std::span<const std::string> modules);

/// Driver-local owner for immutable syntax groups; no semantic pointers or global
/// SourceManager registry. A caller MUST provide an exact current-source and include
/// lookup witness. Buffer freshness alone is insufficient; no default witness exists.
/// ServerDriver supplies its exact recorded filesystem/overlay/command-input witness.
class FrozenSourceRegistry {
public:
    using Tree = std::shared_ptr<slang::syntax::SyntaxTree>;
    using Witness = std::function<bool(const slang::syntax::SyntaxTree&)>;
    struct ResumeInputs {
        const slang::syntax::SyntaxTree* previousUnit = nullptr;
        std::span<const slang::SourceBuffer> overlays;
        // Admission already proved inputs for this request and source revision.
        // The proof after reading the suffix is still required.
        bool hasRequestWitness = false;
        // A current native view and the frozen-boundary macro nodes from the
        // same parse. The driver retains their common syntax owner.
        Tree nativePrefix;
        size_t nativeRoots = 0;
        slang::syntax::SyntaxTree::MacroList frozenMacros;
        Tree startupFrozenPrefix;
        slang::SourceManager::RecordedLookupProof extendedLookupProof;
    };
    struct Statistics {
        uint64_t preparations = 0, hits = 0, invalidations = 0, evictions = 0, declines = 0;
        uint64_t independentPreparations = 0, independentHits = 0, resumes = 0;
        uint64_t nativeSeeds = 0, nativeSeedUses = 0;
        uint64_t preflightDeclines = 0;
        uint64_t preflightSourceScans = 0, preflightMacroIndexBuilds = 0;
        uint64_t dependencyResumes = 0;
        uint64_t lookupKeyBuilds = 0, lookupContextChecks = 0;
        uint64_t requestWitnessReuses = 0;
        uint64_t nativeLookupReuses = 0;
        uint64_t extendedResumes = 0;
        uint64_t planRebuilds = 0;
        size_t retainedBytes = 0;
        std::string lastReason;
    };
    explicit FrozenSourceRegistry(size_t budgetBytes = std::numeric_limits<size_t>::max()) :
        m_budgetBytes(budgetBytes) {}
    /// Stage a bounded native checkpoint without certifying filesystem freshness.
    /// It is never returned / extended until prepare's mandatory witness accepts it.
    bool offerNativePrefix(const FrozenSourcePlan& plan, std::span<const slang::SourceBuffer> roots,
                           slang::SourceManager& sourceManager, const slang::Bag& options,
                           Tree tree);
    Tree prepare(const FrozenSourcePlan& plan, std::span<const slang::SourceBuffer> roots,
                 slang::SourceManager& sourceManager, const slang::Bag& options,
                 const Witness& witness);
    /// A cold attempt can make a complete native tree while capturing a prefix.
    /// When only the prefix is rejected, return that tree through nativeFallback.
    Tree resume(const FrozenSourcePlan& plan, std::span<const slang::SourceBuffer> roots,
                slang::SourceManager& sourceManager, const slang::Bag& options,
                const Witness& witness, Tree* nativeFallback = nullptr,
                const ResumeInputs* resumeInputs = nullptr);
    void clear(std::string reason);
    void notePlanRebuild() { ++m_statistics.planRebuilds; }
    void noteNativeLookupReuses(size_t count) { m_statistics.nativeLookupReuses += count; }
    void noteDependencyResume() {
        ++m_statistics.dependencyResumes;
        m_statistics.lastReason = "configured UVM dependency prefix reused; selected root reparsed";
    }
    void decline(std::string reason) {
        ++m_statistics.declines;
        m_statistics.lastReason = std::move(reason);
    }
    const Statistics& statistics() const { return m_statistics; }

private:
    Tree prepareImpl(const FrozenSourcePlan&, std::span<const slang::SourceBuffer>,
                     slang::SourceManager&, const slang::Bag&, const Witness&, bool checkSuffix,
                     Tree* native = nullptr, const ResumeInputs* resumeInputs = nullptr);
    struct LookupContext {
        std::vector<uint64_t> sortKeys;
        const slang::SourceLibrary* library;
        std::string options, cwd;
        std::shared_ptr<const slang::syntax::SyntaxTree> archive;
        std::filesystem::path archiveRoot, archiveEntry;
        bool forbidArchiveSourceParsing = false;

        bool operator==(const LookupContext&) const = default;
    };
    static std::optional<LookupContext> makeLookupContext(
        const FrozenSourcePlan&, std::span<const slang::SourceBuffer>, const slang::SourceManager&,
        const slang::Bag&);
    struct Entry {
        std::vector<std::filesystem::path::string_type> roots;
        std::vector<std::string> packages, modules;
        LookupContext context;
        Tree tree;
        size_t bytes = 0;
        size_t frozenRoots, nativeRoots;
        bool independent, nativeSeed;

        Entry(const FrozenSourcePlan&, LookupContext, Tree, bool nativeSeed = false);
        bool matchesContext(const FrozenSourcePlan&, const LookupContext&) const;
        bool matchesSelection(const FrozenSourcePlan&) const;
    };
    size_t m_budgetBytes;
    slang::SourceManager* m_owner = nullptr;
    std::vector<Entry> m_entries;
    Statistics m_statistics;
};
} // namespace server
