// SPDX-License-Identifier: MIT
#include "ast/FrozenInstanceCache.h"

#include "util/SlangExtensions.h"
#include <algorithm>
#include <limits>
#include <ranges>
#include <set>

#include "slang/parsing/LexerFacts.h"
#include "slang/syntax/AllSyntax.h"

namespace server {
using namespace slang;
namespace {
// For ordinary instance paths, inspect the physical members without recording
// synthetic references or method-body lookups in a prospective native model.
// An engaged null means an absent instance; other name forms use slang Lookup.
std::optional<const ast::InstanceSymbol*> directInstancePath(ast::Compilation& compilation,
                                                              std::string_view path) {
    auto parts = std::views::split(path, '.');
    const auto simpleIdentifier = [](auto part) {
        const std::string_view text(part.begin(), part.end());
        const auto first = [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        };
        return !text.empty() && first(text.front()) &&
               std::ranges::all_of(text.substr(1), [&](char c) {
                   return first(c) || (c >= '0' && c <= '9') || c == '$';
               }) && !parsing::LexerFacts::getKeywordVersion(text);
    };
    if (path.empty() || !std::ranges::all_of(parts, simpleIdentifier))
        return std::nullopt;
    const auto& root = compilation.getRoot();
    const ast::Scope* scope = &root;
    const ast::InstanceSymbol* instance = nullptr;
    for (auto part : parts) {
        const auto& members = scope->getNameMap();
        auto member = members.find(std::string_view(part.begin(), part.end()));
        if (member == members.end())
            return nullptr;
        instance = member->second->as_if<ast::InstanceSymbol>();
        if (!instance || (scope == &root && std::ranges::find(root.topInstances, instance) ==
                                               root.topInstances.end()))
            return std::nullopt;
        scope = &instance->body;
    }
    return instance;
}

void part(std::string& out, std::string_view value) {
    auto size = uint64_t(value.size());
    for (unsigned i = 0; i < 8; ++i)
        out.push_back(char((size >> (i * 8)) & 255));
    out.append(value);
}
struct TaskRanges {
    SourceManager& sm;
    const std::set<std::string>* affectedAncestors = nullptr;
    size_t visited = 0;
    std::map<std::string, std::vector<std::pair<size_t, size_t>>> ranges;
    bool declarations(const syntax::SyntaxNode& node) {
        ++visited;
        const auto name = syntax::toString(node.kind);
        if (name.find("Declaration") != std::string_view::npos ||
            name.find("Directive") != std::string_view::npos ||
            name.find("DefParam") != std::string_view::npos ||
            name.find("Loop") != std::string_view::npos ||
            name.find("BlockStatement") != std::string_view::npos)
            return true;
        for (size_t i = 0; i < node.getChildCount(); ++i)
            if (auto child = node.childNode(i); child && declarations(*child))
                return true;
        return false;
    }
    void walk(const syntax::SyntaxNode& node, unsigned classes = 0, unsigned routines = 0) {
        using syntax::SyntaxKind;
        ++visited;
        // A declaration can include other physical files or span input roots.
        // Skip it only when one physical occurrence contains both ends and no
        // changed source is included through that occurrence's physical file.
        // Candidate failure still rebuilds the entire forest before admission.
        if (affectedAncestors && (syntax::ModuleDeclarationSyntax::isKind(node.kind) ||
                                  node.kind == SyntaxKind::ClassDeclaration)) {
            auto first = sm.getFullyExpandedLoc(node.getFirstToken().location());
            auto last = sm.getFullyExpandedLoc(node.getLastToken().location());
            if (first.valid() && last.valid() && first.buffer() == last.buffer() &&
                !affectedAncestors->contains(sm.getFullPath(first.buffer()).string()))
                return;
        }
        classes += node.kind == SyntaxKind::ClassDeclaration;
        if (node.kind == SyntaxKind::TaskDeclaration && classes && !routines) {
            const auto& task = node.as<syntax::FunctionDeclarationSyntax>();
            bool eligible = task.prototype->lifetime.kind != parsing::TokenKind::StaticKeyword;
            if (auto parent = node.parent.get();
                parent && parent->kind == SyntaxKind::ClassMethodDeclaration)
                for (auto token : parent->as<syntax::ClassMethodDeclarationSyntax>().qualifiers)
                    eligible &= token.kind != parsing::TokenKind::StaticKeyword;
            for (const auto* item : task.items)
                eligible &= syntax::StatementSyntax::isKind(item->kind) && !declarations(*item);
            auto begin = task.semi.location();
            auto end = task.end.location();
            if (eligible && begin.valid() && end.valid() && !sm.isMacroLoc(begin) &&
                !sm.isMacroLoc(end) && begin.buffer() == end.buffer()) {
                const auto bytes = sm.getSourceText(begin.buffer());
                const size_t first = begin.offset() + task.semi.rawText().size();
                const size_t last = end.offset();
                if (first <= last && last <= bytes.size() &&
                    bytes.substr(first, last - first).find('`') == std::string_view::npos) {
                    ranges[sm.getFullPath(begin.buffer()).string()].emplace_back(first, last);
                    return;
                }
            }
        }
        routines += node.kind == SyntaxKind::TaskDeclaration ||
                    node.kind == SyntaxKind::FunctionDeclaration;
        for (size_t i = 0; i < node.getChildCount(); ++i)
            if (auto child = node.childNode(i))
                walk(*child, classes, routines);
    }
    std::optional<std::string> normalize(const std::string& path, std::string_view bytes) {
        auto& values = ranges[path];
        std::sort(values.begin(), values.end());
        values.erase(std::unique(values.begin(), values.end()), values.end());
        std::string key;
        part(key, std::to_string(values.size()));
        size_t offset = 0;
        for (const auto& [begin, end] : values) {
            if (begin < offset || end > bytes.size())
                return {};
            part(key, bytes.substr(offset, begin - offset));
            // __LINE__ and line-directive state after this task depend on its
            // physical line count, even though its runtime statements do not
            // participate in elaboration. Treat CRLF as one logical newline.
            size_t lines = 0;
            for (size_t i = begin; i < end; ++i) {
                if (bytes[i] == '\r') {
                    ++lines;
                    if (i + 1 < end && bytes[i + 1] == '\n')
                        ++i;
                }
                else if (bytes[i] == '\n')
                    ++lines;
            }
            part(key, std::to_string(lines));
            offset = end;
        }
        part(key, bytes.substr(offset));
        return key;
    }
};
} // namespace

FrozenInstanceCache::FrozenInstanceCache(std::vector<std::string> paths, size_t budgetBytes,
                                         SourceManager& sourceManager, Witness witness,
                                         Witness requestWitness) :
    m_budgetBytes(budgetBytes), m_sourceManager(sourceManager), m_witness(std::move(witness)),
    m_requestWitness(std::move(requestWitness)) {
    for (auto& path : paths)
        m_selections.push_back({.instance = std::move(path)});
}
void FrozenInstanceCache::resolveSelections(ast::Compilation& compilation,
                                            const lsp::RequestContext& ctx,
                                            SelectionVisitor visit, bool deferLeafElaboration) {
    commitSelections(prepareSelections(compilation, ctx, visit, deferLeafElaboration));
}
std::vector<FrozenInstanceCache::Selection> FrozenInstanceCache::prepareSelections(
    ast::Compilation& compilation, const lsp::RequestContext& ctx,
    SelectionVisitor visitSelection, bool deferLeafElaboration, bool* onlyDirectPaths,
    bool reuseCanonicalBodies) const {
    SLANG_ASSERT(!reuseCanonicalBodies || onlyDirectPaths);
    if (onlyDirectPaths)
        *onlyDirectPaths = true;
    auto selections = m_selections;
    for (auto& selection : selections) {
        ctx.checkpoint("during full-model frozen selection");
        selection.resolved = false;
        selection.modules.clear();
        selection.reason = "exact instance path was not found";
        if (selection.instance.empty())
            continue;
        const auto direct = onlyDirectPaths ? directInstancePath(compilation, selection.instance)
                                           : std::nullopt;
        const ast::Symbol* found = direct.value_or(nullptr);
        if (!direct) {
            if (onlyDirectPaths)
                *onlyDirectPaths = false;
            // A completed native model is only used for direct lookups.
            // Callers can resolve other paths on a disposable compilation.
            if (reuseCanonicalBodies)
                return {};
            ast::LookupResult result;
            ast::ASTContext context(compilation.getRoot(), ast::LookupLocation::max);
            ast::Lookup::name(compilation.parseName(selection.instance), context,
                              ast::LookupFlags::AllowUnnamedGenerate, result);
            found = result.found;
        }
        const auto* instance = found ? found->as_if<ast::InstanceSymbol>() : nullptr;
        if (!instance || instance->getHierarchicalPath() != selection.instance) {
            if (found)
                selection.reason = "selection must name one canonical module/interface instance";
            continue;
        }
        std::set<std::string> names;
        flat_hash_set<const ast::InstanceBodySymbol*> visitedCanonical;
        auto visit = [&](auto&& self, const ast::Scope& scope) -> void {
            // Temporary hierarchy planning only needs scopes that could contain child instances.
            if (deferLeafElaboration && scope.isUnelaboratedHierarchyLeaf())
                return;
            for (const auto& member : scope.members()) {
                ctx.throwIfCancelled("during full-model frozen subtree");
                if (auto* child = member.as_if<ast::InstanceSymbol>()) {
                    if (child->getDefinition().definitionKind == ast::DefinitionKind::Module)
                        names.emplace(child->getDefinition().name);
                    const auto* body = &child->body;
                    if (reuseCanonicalBodies) {
                        const auto* canonical = compilation.getCanonicalInstanceBody(*child);
                        if (canonical && canonical != body && canonical->parentInstance &&
                            &canonical->getCompilation() == &compilation &&
                            &canonical->getDefinition() == &child->getDefinition() &&
                            canonical->flags == body->flags && !canonical->hierarchyOverrideNode &&
                            !body->hierarchyOverrideNode) {
                            body = canonical;
                            if (!visitedCanonical.insert(body).second)
                                continue;
                        }
                    }
                    self(self, *body);
                }
                else if (auto* array = member.as_if<ast::InstanceArraySymbol>())
                    self(self, *array);
                else if (auto* block = member.as_if<ast::GenerateBlockSymbol>())
                    self(self, *block);
                else if (auto* blocks = member.as_if<ast::GenerateBlockArraySymbol>())
                    for (const auto* block : blocks->entries)
                        self(self, *block);
            }
        };
        if (instance->getDefinition().definitionKind == ast::DefinitionKind::Module)
            names.emplace(instance->getDefinition().name);
        visit(visit, instance->body);
        selection.modules.assign(names.begin(), names.end());
        selection.resolved = true;
        selection.reason =
            "instance subtree selected; hierarchy values require an input certificate";
        if (visitSelection)
            visitSelection(*instance);
    }
    ctx.checkpoint("after full-model frozen selection");
    return selections;
}
bool FrozenInstanceCache::selected(std::string_view path) const {
    return std::ranges::any_of(m_selections, [&](const auto& selection) {
        return selection.resolved &&
               (path == selection.instance ||
                (path.starts_with(selection.instance) && path.size() > selection.instance.size() &&
                 path[selection.instance.size()] == '.'));
    });
}
std::vector<std::string> FrozenInstanceCache::modules() const {
    std::set<std::string> names;
    for (const auto& selection : m_selections)
        names.insert(selection.modules.begin(), selection.modules.end());
    return {names.begin(), names.end()};
}
void FrozenInstanceCache::clear(std::string reason) {
    m_entries.clear();
    m_sourceProofs.clear();
    std::string{}.swap(m_certificate);
    std::string{}.swap(m_checkedGeneration);
    m_statistics.retainedBytes = 0;
    m_statistics.eligibleTaskBodies = 0;
    m_statistics.lastReason = std::move(reason);
}
void FrozenInstanceCache::decline(std::string reason) {
    clear(std::move(reason));
    ++m_statistics.declines;
}
size_t FrozenInstanceCache::baseBytes() const {
    size_t bytes = m_certificate.capacity() + m_checkedGeneration.capacity();
    for (const auto& [path, proof] : m_sourceProofs)
        bytes += sizeof(std::pair<const std::string, SourceProof>) + 64 + path.capacity() +
                 proof.normalized.capacity();
    return bytes;
}
std::optional<FrozenInstanceCache::Certificate> FrozenInstanceCache::certify(
    std::span<const Tree> trees, const lsp::RequestContext& ctx, bool syntaxUnchanged) {
    return certifyImpl(trees, ctx, syntaxUnchanged, false);
}

std::optional<FrozenInstanceCache::Certificate> FrozenInstanceCache::certifyImpl(
    std::span<const Tree> trees, const lsp::RequestContext& ctx, bool syntaxUnchanged,
    bool buffersValidated) {
    auto& sm = m_sourceManager;
    if (!m_budgetBytes || !m_witness) {
        decline("instance hierarchy retention disabled by budget or witness");
        return {};
    }
    // A later library unit or parser error makes the entire request native.
    // Check the batch before formatting paths or building source maps for it.
    for (const auto& tree : trees) {
        ctx.throwIfCancelled("while certifying instance hierarchy inputs");
        if (!tree || &tree->sourceManager() != &sm || tree->getSourceLibrary() ||
            (!buffersValidated && !hasValidBuffers(sm, tree)) ||
            std::ranges::any_of(tree->diagnostics(),
                                [](const auto& diag) { return diag.isError(); })) {
            decline("instance certificate requires current, error-free ordinary syntax inputs");
            return {};
        }
    }
    ctx.checkpoint("before collecting instance hierarchy source proof");
    Certificate result;
    std::string structure;
    part(structure, std::to_string(trees.size()));
    part(result.generation, std::to_string(trees.size()));
    for (const auto& tree : trees) {
        ctx.throwIfCancelled("while collecting instance hierarchy source proof");
        part(result.generation, tree->isLibraryUnit ? "library" : "ordinary");
        part(structure, tree->isLibraryUnit ? "library" : "ordinary");
        part(structure, std::to_string(tree->getSourceBufferIds().size()));
        part(result.generation, std::to_string(tree->getSourceBufferIds().size()));
        for (auto buffer : tree->getSourceBufferIds()) {
            auto path = sm.getFullPath(buffer).string();
            if (path.empty()) {
                decline("instance certificate cannot identify a physical source");
                return {};
            }
            part(result.generation, path);
            part(structure, path);
            part(result.generation, std::to_string(buffer.getId()));
            const auto [first, newPath] =
                result.sources.try_emplace(path, Certificate::Source{buffer, {}});
            if (!newPath && first->second.buffer == buffer)
                continue;
            const auto bytes = sm.getSourceText(buffer);
            if (newPath) {
                first->second.bytes = bytes;
            }
            else if (first->second.bytes != bytes) {
                decline("instance certificate found conflicting physical source occurrences");
                return {};
            }
        }
    }
    const bool sameGeneration = result.generation == m_checkedGeneration;
    const bool bounded = !sameGeneration && m_budgetBytes != std::numeric_limits<size_t>::max();
    size_t remainingProofBytes = m_budgetBytes;
    const auto canRetain = [&](size_t bytes) {
        if (bytes > remainingProofBytes)
            return false;
        remainingProofBytes -= bytes;
        return true;
    };
    if (bounded) {
        constexpr size_t sourceOverhead = sizeof(decltype(m_sourceProofs)::value_type) + 64;
        // Capacities and normalized text may cost more. These are the minimum
        // costs even when every eligible class task body can be masked.
        if (!canRetain(structure.size()) || !canRetain(result.generation.size()) ||
            !std::ranges::all_of(result.sources, [&](const auto& source) {
                return canRetain(sourceOverhead + source.first.size());
            })) {
            decline("instance input certificate exceeds its reserved budget");
            return {};
        }
    }
    if (!sameGeneration) {
        std::set<std::string> changed;
        bool compatible = structure == m_certificate &&
                          result.sources.size() == m_sourceProofs.size();
        size_t visited = 0;
        if (compatible) {
            for (const auto& [path, source] : result.sources) {
                const auto found = m_sourceProofs.find(path);
                if (found != m_sourceProofs.end() && found->second.buffer == source.buffer)
                    continue; // The current buffer was validated above.
                if (found == m_sourceProofs.end() || !sm.isLatestData(found->second.buffer) ||
                    sm.getFullPath(found->second.buffer).string() != path ||
                    sm.getSourceText(found->second.buffer) != source.bytes)
                    changed.insert(path);
            }
        }
        if (compatible && !changed.empty()) {
            std::set<std::string> ancestors;
            for (const auto& tree : trees) {
                ctx.throwIfCancelled("before finding changed instance source ancestors");
                for (auto buffer : tree->getSourceBufferIds()) {
                    if (!changed.contains(sm.getFullPath(buffer).string()))
                        continue;
                    auto location = SourceLocation(buffer, 0);
                    while (location.valid() && location != SourceLocation::NoLocation) {
                        location = sm.getFullyExpandedLoc(location);
                        ancestors.insert(sm.getFullPath(location.buffer()).string());
                        location = sm.getIncludedFrom(location.buffer());
                    }
                }
            }
            TaskRanges candidate{sm, &ancestors};
            for (const auto& tree : trees) {
                ctx.throwIfCancelled("before comparing changed instance source roots");
                candidate.walk(tree->root());
            }
            for (const auto& path : changed) {
                auto normalized = candidate.normalize(path, result.sources.at(path).bytes);
                if (!normalized || *normalized != m_sourceProofs.at(path).normalized) {
                    compatible = false;
                    break;
                }
            }
            visited += candidate.visited;
        }
        if (!compatible) {
            // Changed preprocessing or declaration structure can alter the class
            // context of an unchanged physical file. Never admit a new baseline
            // using its old masks after the partial comparison fails.
            TaskRanges full{sm};
            for (const auto& tree : trees) {
                ctx.throwIfCancelled("before rebuilding an instance input certificate");
                full.walk(tree->root());
            }
            std::map<std::string, SourceProof> proofs;
            for (const auto& [path, source] : result.sources) {
                ctx.throwIfCancelled("while rebuilding instance source proofs");
                auto normalized = full.normalize(path, source.bytes);
                if (!normalized) {
                    decline("overlapping instance certificate task ranges");
                    return {};
                }
                if (bounded && !canRetain(normalized->size())) {
                    decline("instance input certificate exceeds its reserved budget");
                    return {};
                }
                proofs.emplace(path, SourceProof{source.buffer, std::move(*normalized),
                                                 full.ranges.at(path).size()});
            }
            visited += full.visited;
            if (!m_certificate.empty())
                ++m_statistics.invalidations;
            clear("instance elaboration inputs changed");
            m_sourceProofs = std::move(proofs);
            m_certificate = std::move(structure);
            ++m_statistics.fullCertifications;
        }
        else {
            for (const auto& [path, source] : result.sources)
                m_sourceProofs.at(path).buffer = source.buffer;
            ++m_statistics.incrementalCertifications;
            m_statistics.reusedSourceFiles += result.sources.size() - changed.size();
        }
        m_statistics.eligibleTaskBodies = 0;
        for (const auto& [_, proof] : m_sourceProofs)
            m_statistics.eligibleTaskBodies += proof.taskBodies;
        m_statistics.lastVisitedSyntaxNodes = visited;
        m_statistics.visitedSyntaxNodes += visited;
        m_checkedGeneration = result.generation;
        if (baseBytes() > m_budgetBytes) {
            decline("instance input certificate exceeds its reserved budget");
            return {};
        }
        m_statistics.retainedBytes = baseBytes();
        for (const auto& entry : m_entries)
            m_statistics.retainedBytes += entry.bytes;
        while (!m_entries.empty() && m_statistics.retainedBytes > m_budgetBytes) {
            m_statistics.retainedBytes -= m_entries.front().bytes;
            m_entries.pop_front();
            ++m_statistics.evictions;
        }
    }
    ctx.throwIfCancelled("before accepting instance input proof");
    // If there are no entries, this proof can only lead to a native result.
    // Its cache write will independently verify inputs after native analysis.
    if (syntaxUnchanged && (sameGeneration || m_entries.empty()) &&
        m_requestWitness && m_requestWitness(ctx))
        ++m_statistics.requestWitnessReuses;
    else if (!m_witness(ctx)) {
        decline("instance source witness unavailable");
        return {};
    }
    return result;
}
std::optional<std::string> FrozenInstanceCache::find(std::string_view key,
                                                     const Certificate& certificate) {
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
        if (it->key != key)
            continue;
        if (it->generation != certificate.generation) {
            // The generation includes the ordered physical paths and buffer IDs
            // in this SourceManager. An unchanged generation uses the same bytes.
            // After an edit, compare the owned bytes only for changed buffer IDs.
            for (auto& [path, source] : it->locations) {
                const auto found = certificate.sources.find(path);
                if (found != certificate.sources.end() && found->second.buffer == source.buffer)
                    continue;
                if (found != certificate.sources.end())
                    ++m_statistics.locationSourceComparisons;
                if (found == certificate.sources.end() || found->second.bytes != source.bytes) {
                    m_statistics.retainedBytes -= it->bytes;
                    m_entries.erase(it);
                    ++m_statistics.invalidations;
                    m_statistics.lastReason = "cached hierarchy source locations changed";
                    return {};
                }
                source.buffer = found->second.buffer;
            }
            ++m_statistics.crossEditHits;
            m_statistics.retainedBytes -= it->generation.capacity();
            it->bytes -= it->generation.capacity();
            it->generation = certificate.generation;
            it->bytes += it->generation.capacity();
            m_statistics.retainedBytes += it->generation.capacity();
        }
        auto payload = it->payload;
        m_entries.splice(m_entries.end(), m_entries, it);
        while (!m_entries.empty() && m_statistics.retainedBytes > m_budgetBytes) {
            m_statistics.retainedBytes -= m_entries.front().bytes;
            m_entries.pop_front();
            ++m_statistics.evictions;
        }
        ++m_statistics.hits;
        m_statistics.lastReason = "certified instance hierarchy values reused";
        return payload;
    }
    return {};
}
void FrozenInstanceCache::store(std::string key, std::string payload,
                                std::span<const hier::HierItem_t> values,
                                const Certificate& certificate, const lsp::RequestContext& ctx,
                                std::span<const hier::ScopeStep> steps) {
    if (!m_witness)
        return;
    ctx.throwIfCancelled("before preparing a frozen hierarchy result");
    const auto available = m_budgetBytes - baseBytes();
    constexpr auto entryOverhead = sizeof(Entry) + 3 * sizeof(void*);
    constexpr auto locationOverhead =
        sizeof(std::pair<const std::string, Entry::LocationSource>) + 64;
    size_t minimumBytes = entryOverhead + key.size() + payload.size() + certificate.generation.size();
    const auto declineBudget = [&] {
        m_statistics.lastReason = "hierarchy values exceed the reserved instance budget";
        ++m_statistics.declines;
    };
    if (minimumBytes > available) {
        declineBudget();
        return;
    }
    std::map<std::string_view, const Certificate::Source*> locations;
    auto location = [&](const lsp::Location& loc) {
        const auto path = loc.uri.getPath();
        auto [position, inserted] = locations.try_emplace(path, nullptr);
        if (!inserted)
            return true;
        const auto found = certificate.sources.find(std::string(path));
        if (found == certificate.sources.end()) {
            m_statistics.lastReason = "hierarchy location is outside the certified source graph";
            ++m_statistics.declines;
            return false;
        }
        const auto bytes = locationOverhead + path.size() + found->second.bytes.size();
        if (bytes > available - minimumBytes) {
            declineBudget();
            return false;
        }
        minimumBytes += bytes;
        position->second = &found->second;
        return true;
    };
    auto visit = [&](auto&& self, std::span<const hier::HierItem_t> items) -> bool {
        for (const auto& item : items) {
            ctx.throwIfCancelled("while locating a frozen hierarchy result");
            const bool complete = rfl::visit(
                [&](const auto& value) {
                    if (!location(value.instLoc))
                        return false;
                    using T = std::decay_t<decltype(value)>;
                    if constexpr (std::is_same_v<T, hier::Instance>)
                        if (!location(value.declLoc))
                            return false;
                    if constexpr (!std::is_same_v<T, hier::Var>)
                        return self(self, value.children);
                    else
                        return true;
                },
                item);
            if (!complete)
                return false;
        }
        return true;
    };
    // Keep the independent final witness for results that can actually be stored.
    if (!visit(visit, values) ||
        !std::ranges::all_of(steps, [&](const auto& step) { return visit(visit, step.children); }) ||
        !m_witness(ctx))
        return;

    Entry entry{.key = std::move(key),
                .payload = std::move(payload),
                .generation = certificate.generation};
    entry.bytes = entryOverhead + entry.key.capacity() + entry.payload.capacity() +
                  entry.generation.capacity();
    for (const auto& [path, source] : locations) {
        const auto it = entry.locations.try_emplace(std::string(path)).first;
        auto& owned = it->second;
        owned.buffer = source->buffer;
        owned.bytes = source->bytes;
        entry.bytes += locationOverhead + it->first.capacity() + owned.bytes.capacity();
    }
    if (entry.bytes > available) {
        declineBudget();
        return;
    }
    while (!m_entries.empty() &&
           (m_entries.size() >= 128 || entry.bytes > m_budgetBytes - m_statistics.retainedBytes)) {
        m_statistics.retainedBytes -= m_entries.front().bytes;
        m_entries.pop_front();
        ++m_statistics.evictions;
    }
    m_statistics.retainedBytes += entry.bytes;
    m_entries.push_back(std::move(entry));
    ++m_statistics.preparations;
    m_statistics.lastReason = "instance hierarchy values retained";
}
} // namespace server
