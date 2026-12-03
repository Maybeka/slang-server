// SPDX-License-Identifier: MIT
#include "util/MethodPreprocessingProof.h"

#include "util/RawBodyDirectives.h"
#include <algorithm>
#include <regex>
#include <stdexcept>
#include <vector>

#include "slang/parsing/PreprocessorMetadata.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/util/FlatMap.h"
namespace server {
using namespace slang;
namespace {
void need(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

std::string checkedExpansion(const syntax::DefineDirectiveSyntax& definition) {
    std::string expansion;
    for (auto token : definition.body) {
        expansion += token.rawText();
        expansion += ' ';
    }
    const auto directives = inspectRawBodyDirectives(expansion);
    need(!directives.changesState && !directives.hasConditionals,
         "macro expansion can change surrounding preprocessing state");
    return expansion;
}
} // namespace
void validateBodyPreprocessing(std::string_view methodText) {
    const auto directives = inspectRawBodyDirectives(methodText);
    need(!directives.changesState, "body changes preprocessing state");
    need(!directives.changesEnclosingConditional, "body changes enclosing conditional state");
    need(directives.openConditionals == 0, "body leaves conditional preprocessing state open");
}
void validateMacroPreprocessing(const parsing::MacroRefMetadata& reference) {
    if (reference.definition)
        (void)checkedExpansion(*reference.definition);
}

void validateMacroPreprocessing(std::span<const parsing::MacroRefMetadata> references,
                                std::span<const syntax::DefineDirectiveSyntax* const> inherited,
                                const lsp::RequestContext& ctx) {
    if (std::ranges::none_of(references, [](const auto& ref) { return ref.definition; }))
        return;
    using Definition = const syntax::DefineDirectiveSyntax*;
    flat_hash_map<std::string_view, Definition> environment;
    if (!inherited.empty()) {
        ctx.checkpoint("before inherited macro preprocessing index");
        environment.reserve(inherited.size());
        for (auto definition : inherited)
            environment.emplace(definition->name.valueText(), definition);
    }
    static const std::regex uses(R"(`([a-zA-Z_][a-zA-Z_0-9]*))");
    auto follow = [&](const std::string& text, std::vector<Definition>& pending) {
        for (std::sregex_iterator it(text.begin(), text.end(), uses), end; it != end; ++it) {
            const auto& name = (*it)[1];
            auto spelling =
                std::string_view(text).substr(size_t(name.first - text.begin()), name.length());
            if (auto found = environment.find(spelling); found != environment.end())
                pending.push_back(found->second);
        }
    };
    // Definitions and inherited names are immutable for this parsed fragment.
    // Reuse expansion dependencies, but still walk each invocation's actual
    // arguments and enforce the bound on its complete reachable definitions.
    flat_hash_map<Definition, std::vector<Definition>> dependencies;
    std::vector<Definition> pending;
    flat_hash_set<Definition> checked;
    for (const auto& reference : references) {
        if (!reference.definition)
            continue;
        checked.clear();
        pending.push_back(reference.definition);
        if (!environment.empty())
            follow(reference.syntax->toString(), pending);
        while (!pending.empty()) {
            ctx.checkpoint("macro preprocessing proof");
            auto definition = pending.back();
            pending.pop_back();
            if (!checked.insert(definition).second)
                continue;
            need(checked.size() < 4096, "macro preprocessing proof exceeds definition bound");
            auto [found, inserted] = dependencies.try_emplace(definition);
            if (inserted) {
                ctx.checkpoint("inspect macro expansion definition");
                const auto expansion = checkedExpansion(*definition);
                if (!environment.empty()) {
                    need(expansion.find("``") == std::string::npos,
                         "macro token concatenation requires full preprocessing");
                    follow(expansion, found->second);
                }
            }
            pending.insert(pending.end(), found->second.begin(), found->second.end());
        }
    }
}

} // namespace server
