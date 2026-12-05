#include "diagnostics/DiagnosticWorker.h"

#include "ServerDiagClient.h"
#include "diagnostics/DiagnosticProcess.h"
#include "diagnostics/DiagnosticSnapshotCodec.h"
#include "document/FrozenSourceRegistry.h"
#include "document/ShallowAnalysis.h"
#include "lsp/PositionEncoding.h"
#include "util/Converters.h"
#include "util/SlangExtensions.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#if defined(__linux__) || defined(__APPLE__)
#    include <unistd.h>
#endif
#include <filesystem>
#include <istream>
#include <limits>
#include <optional>
#include <rfl/json.hpp>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include "slang/diagnostics/CompilationDiags.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/util/OS.h"

namespace server {
namespace {
constexpr uint64_t metadataLimit = 16 * 1024 * 1024;
diagnostic_snapshot::Limits workerLimits() {
    diagnostic_snapshot::Limits limits;
    limits.maxMetadataBytes = 8 * 1024 * 1024;
    limits.maxFileBytes = 48 * 1024 * 1024;
    limits.maxTotalFileBytes = 48 * 1024 * 1024;
    return limits;
}
void putLength(std::string& out, uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(char(value >> shift));
}
SourceLocation attributedLocation(const SourceManager& sm, SourceLocation loc) {
    while (sm.isMacroLoc(loc))
        loc = sm.isMacroArgLoc(loc) ? sm.getOriginalLoc(loc) : sm.getExpansionLoc(loc);
    return loc;
}
struct DiagnosticLibraryContext {
    struct RootIdentity {
        std::string path;
        uint64_t sortKey;
    };
    std::shared_ptr<diagnostic_snapshot::ReconstructedOptions> options;
    std::vector<std::shared_ptr<diagnostic_snapshot::ReconstructedOptions>> treeOptions;
    std::unique_ptr<SourceManager> sm;
    std::shared_ptr<syntax::SyntaxTree> prefix;
    std::string signature, root;
    std::vector<RootIdentity> orderedRoots;
    std::vector<std::string> generatedPaths;
    std::vector<BufferID> retainedBuffers;
    uint64_t sortKey = 0;
    size_t budget = 0;
    size_t roots = 1;
    bool generic = false;
    bool plainPredefines = false;
    bool generatedPreludeCertified = false;
    std::optional<size_t> fixedPrefixBytes;

    void recordPrefixInputs(const SourceManager& sourceManager) {
        const auto* pp = treeOptions.front()->bag().get<parsing::PreprocessorOptions>();
        plainPredefines = pp && std::ranges::none_of(pp->predefines, [](const auto& definition) {
            return definition.find_first_of("`\r\n") != std::string::npos;
        });
        const auto roots = prefix->getSourceBufferIds();
        const auto predefines = prefix->getPredefineBufferIds();
        retainedBuffers.reserve(roots.size() + predefines.size());
        retainedBuffers.insert(retainedBuffers.end(), roots.begin(), roots.end());
        retainedBuffers.insert(retainedBuffers.end(), predefines.begin(), predefines.end());
        generatedPaths.reserve(predefines.size());
        for (auto buffer : predefines)
            generatedPaths.push_back(sourceManager.getFullPath(buffer).string());
    }
};
struct DiagnosticLibrarySessionState {
    std::unique_ptr<DiagnosticLibraryContext> context;
    // Mechanism control: retain session transport while replaying native parsing.
    bool declined = std::getenv("SLANG_UVM_WORKER_PREFIX_DISABLE") != nullptr ||
                    std::getenv("SLANG_FROZEN_WORKER_PREFIX_DISABLE") != nullptr;
};
struct PrefixReuseFailure : std::runtime_error {
    bool generic;
    explicit PrefixReuseFailure(const std::string& reason, bool generic) :
        std::runtime_error(reason), generic(generic) {}
};
size_t genericMetadataBytes(const DiagnosticLibraryContext& context) {
    // Charge both the key and an options-payload estimate, plus fixed owners.
    // This is cache accounting, not an allocator or whole-process RSS limit.
    const auto& treeOptions = context.treeOptions;
    size_t bytes = sizeof(context) + 2 * context.signature.capacity() + context.root.capacity() +
                   treeOptions.capacity() * sizeof(treeOptions.front()) +
                   (1 + treeOptions.size()) * sizeof(diagnostic_snapshot::ReconstructedOptions) +
                   context.orderedRoots.capacity() * sizeof(DiagnosticLibraryContext::RootIdentity) +
                   context.generatedPaths.capacity() * sizeof(std::string) +
                   context.retainedBuffers.capacity() * sizeof(BufferID);
    for (const auto& root : context.orderedRoots)
        bytes += root.path.capacity() + 1;
    for (const auto& path : context.generatedPaths)
        bytes += path.capacity() + 1;
    return bytes;
}
size_t retainedContextBytes(DiagnosticLibraryContext& context, const SourceManager& sm) {
    auto bytes = sm.getSourceLocationTableBytes() + sm.getMemoryUsage();
    if (context.generic) {
        if (!context.fixedPrefixBytes) {
            context.fixedPrefixBytes = context.prefix->getRetainedSyntaxBytes() +
                context.prefix->getRetainedSourceBytes() + genericMetadataBytes(context);
        }
        bytes += *context.fixedPrefixBytes;
    }
    return bytes;
}
void workerCacheTrace(const char* event) {
    if (auto* path = std::getenv("SLANG_UVM_WORKER_CACHE_TRACE"))
        if (auto* file = std::fopen(path, "a")) {
            std::fprintf(file, "%ld\t%s\n", long(slang::OS::getpid()), event);
            std::fclose(file);
        }
}
} // namespace

namespace {
isolated_diagnostics::RequestFrame buildDiagnosticJob(
    const DiagnosticJobMetadata& metadata, const diagnostic_snapshot::Input& input,
    const DiagnosticSourceReplacement* replacement) {
    auto json = rfl::json::write<rfl::UnderlyingEnums>(metadata);
    if (json.size() > metadataLimit)
        throw std::runtime_error("diagnostic job metadata exceeds limit");
    isolated_diagnostics::RequestFrame frame;
    frame.prefix.reserve(8 + json.size());
    putLength(frame.prefix, json.size());
    frame.prefix.append(json);
    diagnostic_snapshot::appendInput(frame, input, workerLimits(), replacement);
    return frame;
}
} // namespace

std::string encodeDiagnosticJob(const DiagnosticJobMetadata& metadata,
                                const diagnostic_snapshot::Input& input,
                                const DiagnosticSourceReplacement* replacement) {
    auto frame = buildDiagnosticJob(metadata, input, replacement);
    const auto size = frame.size();
    auto bytes = std::move(frame.prefix);
    bytes.reserve(size);
    for (const auto& source : frame.sources) {
        bytes.append(source.length.data(), source.length.size());
        bytes.append(source.bytes);
    }
    return bytes;
}

isolated_diagnostics::RequestFrame prepareDiagnosticJob(
    const DiagnosticJobMetadata& metadata, std::shared_ptr<const diagnostic_snapshot::Input> input,
    std::optional<DiagnosticSourceReplacement> replacement) {
    if (!replacement) {
        auto frame = buildDiagnosticJob(metadata, *input, nullptr);
        frame.sourceOwner = std::move(input);
        return frame;
    }
    struct EditedInput {
        std::shared_ptr<const diagnostic_snapshot::Input> base;
        DiagnosticSourceReplacement replacement;
    };
    auto owner = std::make_shared<EditedInput>(std::move(input), std::move(*replacement));
    auto frame = buildDiagnosticJob(metadata, *owner->base, &owner->replacement);
    frame.sourceOwner = std::move(owner);
    return frame;
}

namespace {
struct DecodedDiagnosticJob {
    DiagnosticJobMetadata metadata;
    diagnostic_snapshot::Input input;
    std::shared_ptr<diagnostic_snapshot::ReconstructedOptions> options;
    std::vector<std::shared_ptr<diagnostic_snapshot::ReconstructedOptions>> treeOptions;
};

DecodedDiagnosticJob decodeJob(std::istream& in, size_t frameSize,
                              std::optional<int> expectedParent,
                              DiagnosticJobStatistics* statistics) {
    std::array<char, 8> prefix;
    if (frameSize < prefix.size() || !in.read(prefix.data(), prefix.size()))
        throw std::runtime_error("truncated diagnostic job metadata");
    uint64_t length = 0;
    for (char byte : prefix)
        length = (length << 8) | uint8_t(byte);
    if (length > metadataLimit || length > frameSize - prefix.size())
        throw std::runtime_error("invalid diagnostic metadata length");
    auto metadata = [&] {
        std::string json(size_t(length), '\0');
        if (!in.read(json.data(), std::streamsize(json.size())))
            throw std::runtime_error("truncated diagnostic job metadata");
        return rfl::json::read<DiagnosticJobMetadata, rfl::UnderlyingEnums>(json).value();
    }();
    if (expectedParent && metadata.parentPid != *expectedParent)
        throw std::runtime_error("diagnostic job owner differs from worker parent");

    auto input = diagnostic_snapshot::readInput(in, workerLimits());
    if (in.peek() != EOF || metadata.schema != 2 ||
        metadata.trees.size() != input.treeOptions.size() || metadata.targets.empty())
        throw std::runtime_error("invalid diagnostic job schema");

    for (const auto& tree : metadata.trees) {
        if (const auto& hint = tree.frozenPrefix;
            hint && (!hint->roots || hint->roots > tree.roots.size() ||
                     (hint->suffixMacroDecline && !hint->nativeOnly) ||
                     (hint->packages.empty() && hint->modules.empty()) ||
                     (hint->maxBytes && (!*hint->maxBytes ||
                                         *hint->maxBytes > uint64_t(512) * 1024 * 1024))))
            throw std::runtime_error("invalid frozen diagnostic prefix hint");
        for (const auto& root : tree.roots)
            if (!root.file || root.file > input.sources.files.size())
                throw std::runtime_error("invalid diagnostic root identity");
        for (auto file : tree.sources)
            if (!file || file > input.sources.files.size())
                throw std::runtime_error("invalid diagnostic source identity");
    }
    if (statistics)
        ++statistics->decodedJobs;
    return {std::move(metadata), std::move(input), {}, {}};
}

DecodedDiagnosticJob decodeJob(std::string_view frame, std::optional<int> expectedParent,
                              DiagnosticJobStatistics* statistics) {
    struct FrameBuffer : std::streambuf {
        explicit FrameBuffer(std::string_view bytes) {
            if (!bytes.empty()) {
                auto* first = const_cast<char*>(bytes.data());
                setg(first, first, first + bytes.size());
            }
        }
    } buffer(frame);
    std::istream in(&buffer);
    return decodeJob(in, frame.size(), expectedParent, statistics);
}

DiagnosticJobOutput executeJob(DecodedDiagnosticJob& job,
                               std::optional<SourceManager::ValidatedSnapshot>& snapshot,
                               const std::function<void()>& beforeSemantic,
                               DiagnosticJobStatistics* jobStatistics,
                               DiagnosticLibrarySessionState* session) {
    const auto& metadata = job.metadata;
    auto& input = job.input;
    const auto& sources = snapshot->get();
    bool eligible = false;
    bool generic = false;
    size_t prefixRoots = 1;
    std::string signature;
    std::string_view rootPath;
    uint64_t sortKey = 0;
    const bool parentDeclined = metadata.trees.size() == 1 && metadata.trees[0].frozenPrefix &&
                                metadata.trees[0].frozenPrefix->nativeOnly;
    const bool parentMacroDeclined =
        parentDeclined && metadata.trees[0].frozenPrefix->suffixMacroDecline;
    if (parentDeclined && session)
        workerCacheTrace("generic-native-parent-declined");
    if (session && !session->declined && metadata.trees.size() == 1 &&
        (!parentDeclined || (parentMacroDeclined && session->context && session->context->generic)) &&
        !metadata.trees[0].roots.empty() && input.treeOptions[0].preprocessor &&
        input.treeOptions[0].preprocessor->keywordMapping.empty()) {
        const auto& spec = metadata.trees[0];
        generic = spec.frozenPrefix.has_value();
        if (generic)
            prefixRoots = spec.frozenPrefix->roots;
        const auto& root = metadata.trees[0].roots[0];
        if (root.file && root.file <= sources.files.size()) {
            rootPath = sources.files[root.file - 1].fullPath;
            auto& explicitRoot = input.treeOptions[0].preprocessor->uvmPrefixRoot;
            auto matchesUvmRoot = [&] {
                if (!explicitRoot.empty())
                    return rootPath == explicitRoot;
                const auto filename = std::filesystem::path(rootPath).filename();
                return filename == "uvm.sv" || filename == "uvm_pkg.sv";
            };
            eligible = generic ||
                       (metadata.trees[0].roots.size() > 1 &&
                        input.treeOptions[0].preprocessor->captureUvmPrefix &&
                        matchesUvmRoot());
            sortKey = root.sortKey;
        }
        if (eligible) {
            signature = rfl::json::write(input.options) + rfl::json::write(input.treeOptions);
            if (generic) {
                // A macro decline changes which result we publish, not the
                // identity of the prefix whose exact input still needs proof.
                auto selection = *spec.frozenPrefix;
                selection.nativeOnly = false;
                selection.suffixMacroDecline = false;
                signature += rfl::json::write(selection);
            }
        }
    }
    bool reused = false;
    const DiagnosticLibraryContext* nativeSourceDonor = nullptr;
    size_t retainedGenericBytes = 0;
    if (session && session->context) {
        auto& context = *session->context;
        const auto sameOrderedRoots = [&] {
            return std::ranges::equal(context.orderedRoots, metadata.trees[0].roots,
                [&](const auto& retained, const auto& incoming) {
                    return retained.sortKey == incoming.sortKey &&
                           retained.path == sources.files[incoming.file - 1].fullPath;
                });
        };
        const bool keepDuringNative = parentMacroDeclined && context.generic &&
            context.roots == metadata.trees[0].frozenPrefix->roots &&
            context.budget == metadata.trees[0].frozenPrefix->maxBytes.value_or(
                                  std::numeric_limits<size_t>::max()) &&
            sameOrderedRoots();
        const bool sameContext = eligible && context.generic == generic &&
                                 context.roots == prefixRoots && context.signature == signature &&
                                 context.root == rootPath && context.sortKey == sortKey;
        const bool sameRootOrder = sameContext && (!generic || sameOrderedRoots());
        bool samePredefines = sameRootOrder;
        if (samePredefines) {
            const auto& expected = metadata.trees[0].predefines;
            samePredefines = context.generatedPaths.size() == expected.size();
            for (size_t n = 0; samePredefines && n < expected.size(); ++n) {
                if (!expected[n] || expected[n] > sources.files.size()) {
                    samePredefines = false;
                    break;
                }
                const auto& incoming = sources.files[expected[n] - 1];
                if (context.generatedPaths[n] == incoming.fullPath)
                    continue;
                // The parent can create a new unnamed buffer for the same
                // plain command-line definition. Match its bytes in order.
                // Snapshot update still requires the old retained ID and its
                // exact bytes, and verifies source lookups independently.
                samePredefines = context.plainPredefines && incoming.generated &&
                    incoming.directory.empty() && incoming.fullPath == incoming.displayName &&
                    incoming.fullPath.starts_with("<unnamed_buffer") &&
                    incoming.fullPath.ends_with(">") &&
                    context.sm->getSourceText(context.prefix->getPredefineBufferIds()[n]) ==
                        snapshot->fileBytes(expected[n] - 1);
            }
        }
        bool overBudget = false;
        // Generic contexts enforce their budget on capture and after any job
        // that can grow their source state. No other job mutates the manager.
        // Legacy UVM keeps its existing check before adopting a new snapshot.
        if (samePredefines && !context.generic &&
            context.budget != std::numeric_limits<size_t>::max()) {
            if (jobStatistics)
                ++jobStatistics->retainedContextMeasurements;
            overBudget = retainedContextBytes(context, *context.sm) > context.budget;
        }
        if (samePredefines && !overBudget)
            reused = context.sm->tryUpdateSnapshot(*snapshot, context.retainedBuffers);
        if (keepDuringNative && !reused) {
            // Native diagnostics below use a fresh manager. Revalidate the
            // parked prefix against the complete snapshot on any later reuse.
            nativeSourceDonor = &context;
        }
        else if (!reused) {
            if (context.generic && jobStatistics)
                ++jobStatistics->genericContextResets;
            workerCacheTrace(!eligible                        ? "miss-ineligible"
                             : context.signature != signature ? "miss-options"
                             : context.root != rootPath       ? "miss-root"
                             : context.sortKey != sortKey     ? "miss-sort-key"
                             : !sameRootOrder                 ? "miss-root-order"
                             : overBudget                     ? "miss-budget"
                             : !samePredefines                ? "miss-generated-sequence"
                                                              : "miss-snapshot");
            workerCacheTrace("context-reset");
            session->context.reset();
        }
    }
    if (parentDeclined && !reused)
        eligible = false; // A known decline cannot publish a new prefix.
    // Only a cold UVM prefix capture needs different tree options. It cannot
    // reach PrefixReuseFailure. Every resumable attempt and its native retry
    // use the same capture-free options; the suffix applies changes to a copy.
    auto& options = job.options;
    auto& treeOptions = job.treeOptions;
    if (!options && reused && generic) {
        // Exact options are part of the context signature. Keep their owners
        // in the job so a native retry can use them after retirement as well.
        options = session->context->options;
        treeOptions = session->context->treeOptions;
    }
    if (!options) {
        if (input.options.preprocessor)
            input.options.preprocessor->captureUvmPrefix = false;
        options = std::make_shared<diagnostic_snapshot::ReconstructedOptions>(
            std::move(input.options));
        treeOptions.reserve(input.treeOptions.size());
        for (auto& opt : input.treeOptions) {
            if (opt.preprocessor)
                opt.preprocessor->captureUvmPrefix = eligible && !generic && !reused;
            treeOptions.push_back(
                std::make_shared<diagnostic_snapshot::ReconstructedOptions>(std::move(opt)));
        }
        if (jobStatistics)
            ++jobStatistics->reconstructedOptionSets;
    }
    // A context retired after this job must outlive its local trees / analyses.
    std::unique_ptr<DiagnosticLibraryContext> retiredContext;
    auto fresh = reused ? nullptr : std::make_unique<SourceManager>();
    size_t sharedNativeSourceBytes = 0;
    if (fresh && nativeSourceDonor) {
        // This job never advances the parked manager, and the fresh native
        // manager is destroyed before the session can handle another job.
        sharedNativeSourceBytes = fresh->loadSnapshotSharingFiles(
            *snapshot, *nativeSourceDonor->sm, nativeSourceDonor->retainedBuffers,
            jobStatistics ? &jobStatistics->alreadyCertifiedNativeSourceBytes : nullptr);
        if (jobStatistics)
            jobStatistics->sharedNativeSourceBytes = sharedNativeSourceBytes;
    }
    else if (fresh)
        fresh->loadSnapshot(*snapshot);
    SourceManager& sm = reused ? *session->context->sm : *fresh;
    const bool captureDuringNative = eligible && generic && !reused &&
        !metadata.trees[0].frozenPrefix->maxBytes &&
        prefixRoots < metadata.trees[0].roots.size();
    const bool retryablePrefix = reused || (eligible && generic && !captureDuringNative);
    std::string capturedRoot;
    if (eligible && !reused)
        capturedRoot = rootPath;
    // Native parsing (including an attempt after prefix refusal) only needs
    // the installed source manager. Retain the decoded input for prefix retry.
    if (!retryablePrefix && !captureDuringNative)
        snapshot.reset();

    std::shared_ptr<syntax::SyntaxTree> preparedPrefix;
    bool completedNativeSuffix = false;
    auto prefixMatches = [&](const DiagnosticFrozenPrefix& spec) {
        if (!preparedPrefix || !preparedPrefix->isPrefixResumeSafe().value_or(false) ||
            preparedPrefix->getPrefixSourceEffects().value_or(true) ||
            std::ranges::any_of(preparedPrefix->diagnostics(),
                                [](const auto& diag) { return diag.isError(); }))
            return false;
        if (jobStatistics)
            ++jobStatistics->genericPrefixSelectionChecks;
        return frozenSourceSelectionsPresent(preparedPrefix, spec.packages, spec.modules);
    };
    std::vector<std::shared_ptr<syntax::SyntaxTree>> trees;
    for (size_t i = 0; i < metadata.trees.size(); ++i) {
        const auto& spec = metadata.trees[i];
        if (spec.roots.empty())
            throw std::runtime_error("diagnostic tree has no roots");
        std::vector<SourceBuffer> roots;
        for (auto root : spec.roots)
            roots.push_back(sm.createRootBuffer(root.file, root.sortKey));
        std::shared_ptr<syntax::SyntaxTree> tree;
        try {
            const bool replayPrelude = !reused || !session->context->generatedPreludeCertified;
            if (replayPrelude)
                sm.setSnapshotGeneratedSequence(spec.predefines);
            if (captureDuringNative) {
                // The first complete native tree is already usable for this
                // job. Only the optional checkpoint can be declined below.
                tree = syntax::SyntaxTree::fromBuffersWithCheckpoint(
                    roots, sm, treeOptions[i]->bag(), prefixRoots);
                if (jobStatistics)
                    ++jobStatistics->genericPrefixCaptureParses;
                try {
                    const auto originalMacros = tree->getCapturedPrefixMacros();
                    if (originalMacros) {
                        preparedPrefix = syntax::SyntaxTree::preparedSourcePrefix(tree);
                        if (prefixMatches(*spec.frozenPrefix))
                            validateUvmMacroEnvironment(*preparedPrefix, *tree, true,
                                                        originalMacros);
                        else
                            preparedPrefix.reset();
                    }
                }
                catch (const std::exception&) {
                    preparedPrefix.reset();
                }
                if (!preparedPrefix) {
                    if (jobStatistics) {
                        ++jobStatistics->genericDeclines;
                        ++jobStatistics->parsedTrees;
                    }
                    workerCacheTrace("native-fallback");
                }
            }
            else if (retryablePrefix) {
                if (reused) {
                    auto& context = *session->context;
                    // Reuse checks compare the options and ordered generated
                    // inputs, and tryUpdateSnapshot validates retained bytes.
                    if (replayPrelude) {
                        if (jobStatistics)
                            ++jobStatistics->generatedPreludeProofs;
                        BumpAllocator arena;
                        Diagnostics diagnostics;
                        parsing::Preprocessor proof(sm, arena, diagnostics, treeOptions[i]->bag());
                        if (!diagnostics.empty())
                            throw PrefixReuseFailure("generated CLI proof emitted diagnostics",
                                                     generic);
                        sm.finishSnapshotGeneratedSequence();
                        // Directive-bearing definitions can read sources outside the
                        // generated sequence, whose bytes are not covered by this proof.
                        context.generatedPreludeCertified = context.plainPredefines;
                    }
                    preparedPrefix = context.prefix;
                }
                else {
                    preparedPrefix = syntax::SyntaxTree::fromBuffersWithCheckpoint(
                        std::span<const SourceBuffer>(roots).first(prefixRoots), sm,
                        treeOptions[i]->bag());
                    if (jobStatistics)
                        ++jobStatistics->genericPrefixCaptureParses;
                    if (!prefixMatches(*spec.frozenPrefix))
                        throw PrefixReuseFailure("frozen diagnostic prefix is not resumable", true);
                    sm.finishSnapshotGeneratedSequence();
                }
                sm.setSnapshotGeneratedSequence({});
                auto suffixOptions = treeOptions[i]->bag();
                auto pp = suffixOptions.getOrDefault<parsing::PreprocessorOptions>();
                pp.predefines.clear();
                pp.captureUvmPrefix = false;
                suffixOptions.set(pp);
                tree = preparedPrefix;
                if (prefixRoots < roots.size()) {
                    auto suffix = syntax::SyntaxTree::afterCachedPrefix(
                        preparedPrefix, std::span<const SourceBuffer>(roots).subspan(prefixRoots),
                        suffixOptions);
                    if (generic && jobStatistics)
                        ++jobStatistics->genericSuffixParses;
                    if (parentMacroDeclined) {
                        completedNativeSuffix = true;
                    }
                    else {
                        try {
                            validateUvmMacroEnvironment(*preparedPrefix, *suffix);
                        }
                        catch (const std::runtime_error&) {
                            // Changing a macro declines fixed reuse, but the
                            // native preprocessor already completed the suffix.
                            completedNativeSuffix = true;
                        }
                    }
                    tree = syntax::SyntaxTree::withCachedPrefixOwnedSuffix(preparedPrefix,
                                                                           std::move(suffix));
                }
            }
            else {
                tree = syntax::SyntaxTree::fromBuffers(roots, sm, treeOptions[i]->bag());
                if (jobStatistics) {
                    ++jobStatistics->parsedTrees;
                    jobStatistics->prefixCaptureParses +=
                        tree->options()
                            .getOrDefault<parsing::PreprocessorOptions>()
                            .captureUvmPrefix;
                }
            }
            sm.finishSnapshotGeneratedSequence();
        }
        catch (const std::exception& error) {
            if (retryablePrefix)
                throw PrefixReuseFailure(error.what(), generic);
            throw;
        }
        auto ids = tree->getSourceBufferIds();
        auto graphFailure = [&](const char* reason) {
            if (retryablePrefix)
                throw PrefixReuseFailure(reason, generic);
            throw std::runtime_error(reason);
        };
        if (ids.size() != spec.sources.size())
            graphFailure("diagnostic snapshot graph shape changed");
        if (!sm.matchesSnapshotSourceGraph(ids, spec.sources))
            graphFailure("diagnostic snapshot source identity changed");
        trees.push_back(std::move(tree));
    }

    if (completedNativeSuffix) {
        // A changed source graph still takes the full native replay above.
        workerCacheTrace("native-fallback");
        workerCacheTrace("native-prefix-result");
        if (generic && !parentDeclined && jobStatistics)
            ++jobStatistics->genericDeclines;
        if (!reused)
            preparedPrefix.reset();
    }

    // The source manager now owns every byte and location used by the parsed
    // trees. Preserve only the identities needed to retain a new prefix.
    std::vector<DiagnosticLibraryContext::RootIdentity> capturedRoots;
    if (eligible && generic && !reused && preparedPrefix) {
        const auto& files = snapshot->get().files;
        const auto& orderedRoots = metadata.trees[0].roots;
        capturedRoots.reserve(orderedRoots.size());
        for (const auto& root : orderedRoots)
            capturedRoots.push_back({files[root.file - 1].fullPath, root.sortKey});
    }
    // PrefixReuseFailure is only used while preparing and checking these trees.
    // A native retry still sees the original snapshot if that phase fails.
    snapshot.reset();

    SlangLspClient client;
    client.capabilities.utf8Positions = metadata.utf8Positions;
    lsp::PositionEncodingScope encoding(metadata.utf8Positions);
    auto rendered = std::make_shared<ServerDiagClient>(sm, client);
    rendered->disableDestructorPublication();
    std::unordered_map<URI, URI> targetUris;
    std::unordered_map<URI, std::optional<int>> targetVersions;
    std::unordered_set<std::string> explicitTargetPaths;
    std::vector<BufferID> targetBuffers;
    std::vector<size_t> treeTargetCounts(trees.size());
    targetBuffers.reserve(metadata.targets.size());
    for (const auto& target : metadata.targets) {
        auto ids = trees.at(target.tree)->getSourceBufferIds();
        if (target.bufferOrdinal >= ids.size())
            throw std::runtime_error("invalid target occurrence");
        const auto buffer = ids[target.bufferOrdinal];
        const auto& path = sm.getFullPath(buffer);
        targetBuffers.push_back(buffer);
        ++treeTargetCounts[target.tree];
        targetUris.emplace(URI::fromFile(path), target.uri);
        targetVersions.insert_or_assign(target.uri, target.version);
        explicitTargetPaths.insert(path.string());
    }
    rendered->setUriResolver([&targetUris](const URI& physical) {
        auto found = targetUris.find(physical);
        return found == targetUris.end() ? physical : found->second;
    });
    DiagnosticEngine engine(sm);
    engine.applySettings(input.settings);
    engine.addClient(rendered);
    std::unordered_set<URI> preincludeUris(metadata.preincludeUris.begin(),
                                           metadata.preincludeUris.end());
    for (const auto& uri : metadata.clearUris)
        rendered->replaceRendered(uri, {});
    for (const auto& target : metadata.targets)
        rendered->replaceRendered(target.uri, {});
    if (metadata.preincludeTree) {
        auto tree = trees.at(*metadata.preincludeTree);
        for (auto id : tree->getSourceBufferIds())
            engine.setMappingsFromPragmas(id);
        for (const auto& diag : tree->diagnostics())
            engine.issue(diag);
    }
    DiagnosticJobOutput result;
    SemanticDiagnosticBatch::Statistics statistics;
    // The replay graph comparison above already checked every tree's buffer
    // against the installed snapshot. Reconstructed options cannot attach
    // syntax from a foreign manager, and the worker advances serially.
    SemanticDiagnosticBatch batch(statistics, sm);
    const std::filesystem::path emptyPath;
    auto visibleToOwner = [&](SourceLocation location, const std::filesystem::path& ownerPath) {
        const auto& path = location.valid() ? sm.getFullPath(location.buffer()) : emptyPath;
        if (path.empty())
            return true;
        // An open include supplies its own parse diagnostics.
        return !preincludeUris.contains(URI::fromFile(path)) &&
               (path == ownerPath || !explicitTargetPaths.contains(path.string()));
    };
    struct ParseRoutes {
        flat_hash_map<BufferID, std::vector<const Diagnostic*>> includes;
        std::optional<std::vector<const Diagnostic*>> owner;
    };
    flat_hash_map<uint32_t, ParseRoutes> parseRoutes;
    for (size_t i = 0; i < metadata.targets.size(); ++i) {
        const auto tree = metadata.targets[i].tree;
        const auto buffer = targetBuffers[i];
        if (treeTargetCounts[tree] <= 1)
            continue;
        auto& routes = parseRoutes[tree];
        if (buffer == trees[tree]->getSourceBufferIds().front())
            routes.owner.emplace();
        else
            routes.includes.try_emplace(buffer);
    }
    // Classify each diagnostic once for the owner and any explicit include
    // occurrences. Keep the original order within every route.
    for (auto& [tree, routes] : parseRoutes) {
        const auto& ownerPath = sm.getFullPath(trees[tree]->getSourceBufferIds().front());
        for (const auto& diag : trees[tree]->diagnostics()) {
            if (jobStatistics)
                ++jobStatistics->parseDiagnosticsVisited;
            auto loc = attributedLocation(sm, diag.location);
            if (auto bucket = routes.includes.find(loc.buffer()); bucket != routes.includes.end())
                bucket->second.push_back(&diag);
            if (routes.owner && visibleToOwner(loc, ownerPath))
                routes.owner->push_back(&diag);
        }
    }
    // The worker publishes values and discards these binding models with the job.
    // Method dependency records are consumed by the parent's editable models.
    const auto& inputBindingOptions = options->bag();
    std::optional<Bag> diagnosticBindingOptions;
    if (const auto* compilation = inputBindingOptions.get<ast::CompilationOptions>();
        compilation && compilation->flags.has(ast::CompilationFlags::TrackSubroutineBodyDependencies)) {
        diagnosticBindingOptions.emplace(inputBindingOptions);
        diagnosticBindingOptions->insertOrGet<ast::CompilationOptions>().flags &=
            ~ast::CompilationFlags::TrackSubroutineBodyDependencies;
    }
    const auto& bindingOptions =
        diagnosticBindingOptions ? *diagnosticBindingOptions : inputBindingOptions;
    struct PackageOwner {
        const DiagnosticTargetInput* target;
        std::shared_ptr<ShallowCompilation> compilation;
    };
    flat_hash_map<uint32_t, SmallVector<PackageOwner, 2>> packageOwners;
    for (size_t i = 0; i < metadata.targets.size(); ++i) {
        const auto& target = metadata.targets[i];
        const auto& tree = trees[target.tree];
        const auto buffer = targetBuffers[i];
        const auto& targetPath = sm.getFullPath(buffer);
        auto* owners = treeTargetCounts[target.tree] > 1 ? &packageOwners[target.tree] : nullptr;
        std::shared_ptr<ShallowCompilation> model;
        if (owners) {
            for (auto& owner : *owners) {
                if (owner.target->packageOnly != target.packageOnly ||
                    owner.target->trees != target.trees ||
                    owner.compilation->getCompilation()->hasFatalErrors())
                    continue;
                model = owner.compilation;
                if (jobStatistics)
                    ++jobStatistics->shallowCompilationReuses;
                break;
            }
        }
        const bool newCompilation = !model;
        if (newCompilation) {
            std::vector<std::shared_ptr<syntax::SyntaxTree>> dependencies;
            for (auto index : target.trees)
                dependencies.push_back(trees.at(index));
            model = std::make_shared<ShallowCompilation>(sm, tree, bindingOptions, dependencies,
                                                          nullptr, lsp::RequestContext{},
                                                          target.packageOnly, buffer);
            if (jobStatistics)
                ++jobStatistics->shallowCompilationBuilds;
        }
        auto& compilation = *model->getCompilation();
        if (!compilation.getRoot().topInstances.empty())
            throw std::runtime_error("isolated diagnostic job requires package exploration");
        // A package model without uninstantiated definitions has no
        // file-specific elaboration to perform in the query indexer.
        const bool diagnosticsOnly = !newCompilation || (!compilation.hasFatalErrors() &&
            std::ranges::any_of(tree->getMetadata().nodeMeta, [](const auto& entry) {
                return entry.first->kind == syntax::SyntaxKind::PackageDeclaration;
            }) && compilation.getDefinitions().empty());
        std::optional<ShallowAnalysis> analysis;
        if (!diagnosticsOnly)
            analysis.emplace(buffer, model, lsp::RequestContext{});
        else if (jobStatistics)
            ++jobStatistics->fileIndexesSkipped;
        engine.setMappingsFromPragmas(buffer);
        const bool included = buffer != tree->getSourceBufferIds().front();
        if (auto routes = parseRoutes.find(target.tree); routes != parseRoutes.end()) {
            if (!included || targetPath.empty() || !preincludeUris.contains(URI::fromFile(targetPath))) {
                const auto& diagnostics = included ? routes->second.includes.at(buffer)
                                                   : *routes->second.owner;
                for (auto* diag : diagnostics)
                    engine.issue(*diag);
            }
        }
        else {
            for (const auto& diag : tree->diagnostics()) {
                if (jobStatistics)
                    ++jobStatistics->parseDiagnosticsVisited;
                auto loc = attributedLocation(sm, diag.location);
                if (included && loc.buffer() != buffer)
                    continue;
                if (visibleToOwner(loc, targetPath))
                    engine.issue(diag);
            }
        }
        if (beforeSemantic)
            beforeSemantic();
        auto semantic = batch.collect(model, buffer);
        semantic.issueForBuffer(engine, sm, buffer);
        if (!semantic.reused) {
            for (const auto& diag : model->getAnalysisDiags())
                if (attributedLocation(sm, diag.location).buffer() == buffer)
                    engine.issue(diag);
        }
        if (newCompilation && diagnosticsOnly && owners && !compilation.hasFatalErrors())
            owners->push_back({&target, model});
        RenderedInactiveRegions inactive{target.uri, {}};
        if (analysis) {
            for (auto region : analysis->syntaxes.disabledRegions)
                inactive.regions.push_back(toRange(region, sm));
        }
        else {
            for (auto region : SyntaxIndexer::collectInactiveRegions(*tree, buffer))
                inactive.regions.push_back(toRange(region, sm));
        }
        result.inactiveRegions.push_back(std::move(inactive));
    }
    if (jobStatistics) {
        jobStatistics->semanticBufferValidations = statistics.bufferValidations;
        jobStatistics->semanticDiagnosticReuses = statistics.hits;
    }
    if (sm.snapshotIncomplete())
        throw std::runtime_error("incomplete diagnostic snapshot");
    for (const auto& [uri, diagnostics] : rendered->renderedDiagnostics()) {
        const auto version = targetVersions.find(uri);
        result.documents.push_back(
            {uri, version == targetVersions.end() ? std::nullopt : version->second, diagnostics.values()});
    }
    if (reused && !completedNativeSuffix) {
        workerCacheTrace(generic ? "generic-prefix-reused" : "prefix-reused");
        if (jobStatistics)
            ++jobStatistics->reusedPrefixes;
        if (generic && jobStatistics)
            ++jobStatistics->reusedGenericPrefixes;
    }
    if (eligible && generic && !reused && preparedPrefix) {
        auto budget = size_t(metadata.trees[0].frozenPrefix->maxBytes.value_or(
            std::numeric_limits<size_t>::max()));
        auto context = std::make_unique<DiagnosticLibraryContext>();
        context->options = options;
        context->treeOptions = treeOptions;
        context->prefix = preparedPrefix;
        context->signature = std::move(signature);
        context->root = std::move(capturedRoot);
        context->sortKey = sortKey;
        context->roots = prefixRoots;
        context->generic = true;
        context->budget = budget;
        context->orderedRoots = std::move(capturedRoots);
        context->recordPrefixInputs(sm);
        // The initial parse already consumed the exact generated sequence.
        // Keep proofs for directive-bearing or diagnostic-bearing definitions.
        context->generatedPreludeCertified =
            context->plainPredefines && preparedPrefix->diagnostics().empty();
        if (jobStatistics || budget != std::numeric_limits<size_t>::max()) {
            if (jobStatistics)
                ++jobStatistics->retainedContextMeasurements;
            retainedGenericBytes = retainedContextBytes(*context, sm);
        }
        else {
            sm.pruneExpiredSourceData();
        }
        if (retainedGenericBytes <= budget) {
            context->sm = std::move(fresh);
            session->context = std::move(context);
            workerCacheTrace("generic-prefix-captured");
        }
        else {
            retainedGenericBytes = 0;
            workerCacheTrace("generic-budget-declined");
            if (jobStatistics)
                ++jobStatistics->genericDeclines;
        }
    }
    else if (eligible && !generic && !reused) {
        auto prefix = syntax::SyntaxTree::preparedUvmPrefix(trees[0]);
        if (prefix && prefix->isPrefixResumeSafe().value_or(false) &&
            !prefix->getPrefixSourceEffects().value_or(true) &&
            prefix->root().kind == syntax::SyntaxKind::CompilationUnit) {
            const auto& unit = prefix->root().as<syntax::CompilationUnitSyntax>();
            if (unit.members.size() == 1 &&
                unit.members[0]->kind == syntax::SyntaxKind::PackageDeclaration &&
                unit.members[0]->as<syntax::ModuleDeclarationSyntax>().header->name.valueText() ==
                    "uvm_pkg") {
                try {
                    validateUvmMacroEnvironment(*prefix, *trees[0]);
                    auto context = std::make_unique<DiagnosticLibraryContext>();
                    context->options = options;
                    context->treeOptions = treeOptions;
                    context->prefix = std::move(prefix);
                    context->signature = std::move(signature);
                    context->root = std::move(capturedRoot);
                    context->sortKey = sortKey;
                    context->recordPrefixInputs(sm);
                    context->budget = std::max<size_t>(16 * 1024 * 1024,
                                                       2 * (sm.getSourceLocationTableBytes() +
                                                            sm.getMemoryUsage()));
                    context->sm = std::move(fresh);
                    session->context = std::move(context);
                    workerCacheTrace("prefix-captured");
                }
                catch (const std::exception&) {
                    workerCacheTrace("capture-declined");
                }
            }
        }
        if (!session->context) {
            session->declined = true;
            workerCacheTrace("capture-declined");
        }
    }
    if (completedNativeSuffix && !generic) {
        // Keep the existing legacy UVM policy for subsequent jobs. The
        // composed tree still borrows this manager until this job ends.
        session->declined = true;
        retiredContext = std::move(session->context);
    }
    // Native rendering can populate the shared files' line indexes. Refresh
    // the retained charge when it is subject to an explicit limit.
    const bool refreshBorrowedCharge = nativeSourceDonor &&
        (jobStatistics || (sharedNativeSourceBytes &&
         nativeSourceDonor->budget != std::numeric_limits<size_t>::max()));
    const bool measureReuse = reused && generic &&
        (jobStatistics || session->context->budget != std::numeric_limits<size_t>::max());
    if (measureReuse || refreshBorrowedCharge) {
        auto& context = *session->context;
        if (jobStatistics)
            ++jobStatistics->retainedContextMeasurements;
        retainedGenericBytes = retainedContextBytes(context, *context.sm);
        if (retainedGenericBytes > context.budget) {
            retiredContext = std::move(session->context);
            retainedGenericBytes = 0;
            workerCacheTrace("generic-budget-released");
            if (jobStatistics)
                ++jobStatistics->genericContextResets;
        }
    }
    else if ((reused && generic) || nativeSourceDonor) {
        // Unlimited contexts only need to discard expired bookkeeping entries.
        session->context->sm->pruneExpiredSourceData();
    }
    if (jobStatistics)
        jobStatistics->retainedGenericBytes = retainedGenericBytes;
    return result;
}
template<typename Decode>
DiagnosticJobOutput runJob(Decode&& decode, const std::function<void()>& beforeSemantic,
                           DiagnosticJobStatistics* statistics,
                           DiagnosticLibrarySessionState* session) {
    try {
        auto job = decode();
        std::optional<SourceManager::ValidatedSnapshot> snapshot(
            std::in_place, std::move(job.input.sources), std::move(job.input.pinnedSourceBytes));
        try {
            return executeJob(job, snapshot, beforeSemantic, statistics, session);
        }
        catch (const PrefixReuseFailure& error) {
            if (!session || !snapshot)
                throw;
            // A failed resume can poison replay lookups. Restart the local job with
            // a fresh native manager using the same validated input.
            session->context.reset();
            session->declined |= !error.generic;
            if (error.generic && statistics)
                ++statistics->genericDeclines;
            workerCacheTrace("native-fallback");
            return executeJob(job, snapshot, beforeSemantic, statistics, nullptr);
        }
    }
    catch (...) {
        if (session)
            session->context.reset();
        throw;
    }
}
} // namespace

DiagnosticJobOutput executeDiagnosticJob(std::string_view input,
                                         const std::function<void()>& beforeSemantic,
                                         DiagnosticJobStatistics* statistics,
                                         std::optional<int> expectedParent) {
    return runJob([&] { return decodeJob(input, expectedParent, statistics); },
                  beforeSemantic, statistics, nullptr);
}

struct DiagnosticJobSession::Impl : DiagnosticLibrarySessionState {};
DiagnosticJobSession::DiagnosticJobSession() : impl(std::make_unique<Impl>()) {}
DiagnosticJobSession::~DiagnosticJobSession() = default;
DiagnosticJobOutput DiagnosticJobSession::execute(std::string_view input,
                                                  const std::function<void()>& beforeSemantic,
                                                  DiagnosticJobStatistics* statistics,
                                                  std::optional<int> expectedParent) {
    return runJob([&] { return decodeJob(input, expectedParent, statistics); },
                  beforeSemantic, statistics, impl.get());
}

[[noreturn]] void runDiagnosticWorker(const std::function<void()>& beforeSemantic,
                                      bool persistent) {
    // Keep lifetime protection through framing failures, stderr error reporting,
    // and final exit. Worker mode never runs process-wide static destructors.
    std::unique_ptr<isolated_diagnostics::DiagnosticParentGuard> parentGuard;
    try {
#if defined(__linux__) || defined(__APPLE__)
        const int actualParent = ::getppid();
        parentGuard = std::make_unique<isolated_diagnostics::DiagnosticParentGuard>(actualParent);
#else
        const int actualParent = -1;
#endif
        std::optional<DiagnosticLibrarySessionState> session;
        if (persistent)
            session.emplace();
        do {
            auto decode = [&] {
                isolated_diagnostics::DiagnosticRequestBuffer buffer;
                std::istream in(&buffer);
                in.exceptions(std::ios::badbit);
                return decodeJob(in, buffer.bytesRemaining(), actualParent, nullptr);
            };
            auto output = runJob(decode, beforeSemantic, nullptr, session ? &*session : nullptr);
            isolated_diagnostics::writeDiagnosticResponse(
                rfl::json::write<rfl::UnderlyingEnums>(output));
        } while (persistent);
        std::_Exit(0);
    }
    catch (const std::exception& error) {
        if (!parentGuard)
            std::_Exit(1); // No lifetime guard: do not risk blocking on stderr.
        // stdout must remain exclusively the framed result. A failed snapshot
        // produces no partially rendered diagnostics.
        std::fprintf(stderr, "Diagnostic worker rejected job: %s\n", error.what());
        std::_Exit(1);
    }
}
} // namespace server
