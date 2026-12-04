//------------------------------------------------------------------------------
// SyntaxIndexer.cpp
// Implementation of syntax visitor for collecting macro usages
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------

#include "document/SyntaxIndexer.h"

#include "util/Logging.h"
#include <algorithm>

#include "slang/parsing/Token.h"
#include "slang/parsing/TokenKind.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxFacts.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxNode.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceLocation.h"
#include "slang/util/SmallMap.h"
#include "slang/util/Util.h"

namespace server {
using namespace slang;

std::string SyntaxIndexer::MacroExpansionTokens::getText() const {
    std::string result;
    for (const auto* tok : tokens) {
        for (const auto& t : tok->trivia())
            result += t.getRawText();
        result += tok->rawText();
    }
    return result;
}

SyntaxIndexer::SyntaxIndexer(const slang::syntax::SyntaxTree& tree, slang::BufferID buffer) :
    SyntaxIndexer(tree, buffer, false) {}

std::vector<SourceRange> SyntaxIndexer::collectInactiveRegions(const syntax::SyntaxTree& tree,
                                                              BufferID buffer) {
    return SyntaxIndexer(tree, buffer, true).disabledRegions;
}

SyntaxIndexer::SyntaxIndexer(const slang::syntax::SyntaxTree& tree, slang::BufferID buffer,
                             bool inactiveOnly) : m_inactiveOnly(inactiveOnly) {
    SLANG_ASSERT(tree.getSourceBufferIds().size() >= 1);
    m_buffer = buffer ? buffer : tree.getSourceBufferIds()[0];
    m_sourceManager = &tree.sourceManager();
    for (auto ancestor = m_buffer; ancestor.valid();) {
        m_includeAncestors.push_back(ancestor);
        auto includedFrom = m_sourceManager->getIncludedFrom(ancestor);
        if (!includedFrom)
            break;
        // Includes produced by a macro can name an expansion buffer here.
        ancestor = m_sourceManager->getFullyExpandedLoc(includedFrom).buffer();
    }
    visit(tree.root());
    flushMacroExpansion();
}

void SyntaxIndexer::visit(const slang::syntax::SyntaxNode& root) {
    auto enter = [&](const slang::syntax::SyntaxNode& node) {
        using enum syntax::SyntaxKind;
        const bool isDesignDeclaration = node.kind == ModuleDeclaration ||
                                         node.kind == InterfaceDeclaration ||
                                         node.kind == ProgramDeclaration ||
                                         node.kind == PackageDeclaration;
        // Keep following expansion tokens while an editor macro is active.
        if (node.kind == ClassDeclaration || (isDesignDeclaration && !m_currentMacroUsage)) {
            const auto first = node.getFirstToken();
            const auto lastToken = node.getLastToken();
            auto firstBuffer = first && first.location() != SourceLocation::NoLocation &&
                                       first.location().valid()
                                   ? m_sourceManager->getFullyExpandedLoc(first.location()).buffer()
                                   : BufferID{};
            auto last = lastToken.location();
            auto lastBuffer = last.valid() && last != SourceLocation::NoLocation
                                  ? m_sourceManager->getFullyExpandedLoc(last).buffer()
                                  : BufferID{};
            if ((!isDesignDeclaration || (!first.isMissing() && !lastToken.isMissing())) &&
                firstBuffer.valid() && firstBuffer == lastBuffer &&
                std::ranges::find(m_includeAncestors, firstBuffer) == m_includeAncestors.end()) {
                // An unrelated declaration cannot contain this include occurrence.
                // Its first token can still carry pending directives from the editor buffer.
                processTrivia(first.trivia(), node);
                flushMacroExpansion();
                return false;
            }
        }
        if (m_inactiveOnly)
            return true;
        switch (node.kind) {
            case syntax::SyntaxKind::MacroUsage: {
                if (node.getFirstToken().location().buffer() == m_buffer) {
                    collectedHints.emplace(
                        static_cast<uint32_t>(node.getFirstToken().location().offset()), &node);
                }
                break;
            }
            case syntax::SyntaxKind::ArgumentList:
            case syntax::SyntaxKind::SystemTimingCheck:
            case syntax::SyntaxKind::HierarchyInstantiation:
            case syntax::SyntaxKind::ClassName:
            case syntax::SyntaxKind::AssignmentPatternExpression:
                if (node.getFirstToken().location().buffer() == m_buffer)
                    collectedHints.emplace(
                        static_cast<uint32_t>(node.getFirstToken().location().offset()), &node);
                break;
            case syntax::SyntaxKind::ParameterDeclaration:
                if (node.getFirstToken().location().buffer() == m_buffer) {
                    collectedHints.emplace(
                        static_cast<uint32_t>(node.getFirstToken().location().offset()), &node);
                }
                break;
            default:
                break;
        }

        return true;
    };
    if (!enter(root))
        return;
    struct Frame {
        const syntax::SyntaxNode* node;
        uint32_t nextChild = 0;
    };
    std::vector<Frame> stack{{&root}};
    while (!stack.empty()) {
        auto& frame = stack.back();
        const auto& node = *frame.node;
        if (frame.nextChild == node.getChildCount()) {
            stack.pop_back();
            continue;
        }
        const auto i = frame.nextChild++;
        if (auto child = node.childNode(i)) {
            if (enter(*child))
                stack.push_back({child});
        }
        else {
            auto token = const_cast<slang::syntax::SyntaxNode&>(node).childTokenPtr(i);
            if (!token || !*token)
                continue;
            processTrivia(token->trivia(), node);
            if (m_inactiveOnly)
                continue;

            // Track macro expansion tokens
            if (m_currentMacroUsage) {
                if (m_sourceManager->isMacroLoc(token->location()) &&
                    m_currentMacroUsage->sourceRange().contains(
                        m_sourceManager->getFullyExpandedLoc(token->location()))) {
                    m_currentExpansionTokens.push_back(token);
                    continue;
                }
                flushMacroExpansion();
            }

            if (token->location().buffer() == m_buffer &&
                token->kind != parsing::TokenKind::Placeholder) {
                collected.push_back(token);

                tokenToParent[token] = &node;
            }
        }
    }
}

void SyntaxIndexer::flushMacroExpansion() {
    if (m_currentMacroUsage) {
        macroExpansions[m_currentMacroUsage].tokens = std::move(m_currentExpansionTokens);
        m_currentExpansionTokens = {};
    }
    m_currentMacroUsage = nullptr;
}

void SyntaxIndexer::processTrivia(std::span<const slang::parsing::Trivia> triviaList,
                                  const slang::syntax::SyntaxNode& parent) {
    for (const auto& trivia : triviaList) {
        if (trivia.kind == parsing::TriviaKind::Directive) {
            visit(*trivia.syntax());
            // Macro args need to lookup in a scope; we could add a new map, but it's better
            // to keep the same process as normal nodes
            if (!m_inactiveOnly && trivia.syntax()->parent.get() != &parent)
                trivia.syntax()->parent = const_cast<slang::syntax::SyntaxNode*>(&parent);

            // Track macro usage for expansion text collection
            if (!m_inactiveOnly && trivia.syntax()->kind == syntax::SyntaxKind::MacroUsage &&
                trivia.syntax()->as<syntax::MacroUsageSyntax>().directive.location().buffer() ==
                    m_buffer) {
                flushMacroExpansion();
                m_currentMacroUsage = trivia.syntax();
            }
        }

        // Descend into SkippedTokens to find conditional directives
        // that were displaced by parse errors.
        if (trivia.kind == parsing::TriviaKind::SkippedTokens) {
            for (const auto& skippedTok : trivia.getSkippedTokens()) {
                processTrivia(skippedTok.trivia(), parent);
                if (!m_inactiveOnly && skippedTok.location().buffer() == m_buffer &&
                    !skippedTok.isMissing() &&
                    skippedTok.kind != parsing::TokenKind::Placeholder) {
                    collected.push_back(&skippedTok);
                    tokenToParent[&skippedTok] = &parent;
                }
            }
            continue;
        }

        // Check for conditional branch trivia, which will contain disabled tokens
        auto* syntax = trivia.syntax();
        if (!syntax)
            continue;

        // Check that we're in the buffer (not an included buffer or expanded buffer)
        if (syntax->getFirstToken().location().buffer() != m_buffer)
            continue;

        auto addDisabledRange = [&](SourceLocation start, const syntax::TokenList& tokens) {
            if (tokens.empty())
                return;

            // The final placeholder anchors trailing trivia, even in comment-only branches.
            auto end = tokens.back().range().end();
            if (start < end)
                disabledRegions.emplace_back(start, end);
        };

        // Conditional Branch Directives (ie: `ifdef)
        if (syntax::ConditionalBranchDirectiveSyntax::isKind(syntax->kind)) {
            const auto& branch = syntax->as<syntax::ConditionalBranchDirectiveSyntax>();
            addDisabledRange(branch.expr->getLastToken().range().end(), branch.disabledTokens);
        }

        // Unconditional Branch Directives (ie: `else)
        else if (syntax::UnconditionalBranchDirectiveSyntax::isKind(syntax->kind)) {
            const auto& branch = syntax->as<syntax::UnconditionalBranchDirectiveSyntax>();
            addDisabledRange(branch.directive.range().end(), branch.disabledTokens);
        }
    }
}

int SyntaxIndexer::tokenIndexBefore(slang::SourceLocation loc) const {
    if (loc.buffer() != m_buffer) {
        return -1;
    }

    if (collected.size() == 0) {
        return -1;
    }

    /// collected[low].location <= loc < collected[high].location
    // check invariants at initial state
    if (loc < collected[0]->location()) {
        return -1;
    }
    // don't need to check high, since we only return low

    size_t low = 0;
    size_t high = collected.size();
    while (low + 1 < high) {
        size_t mid = low + (high - low) / 2;
        auto node = collected[mid];
        auto range = node->range();
        if (range.start() <= loc) {
            low = mid;
        }
        else {
            high = mid;
        }
    }
    return static_cast<int>(low);
}

bool SyntaxIndexer::editorContains(slang::SourceRange range, slang::SourceLocation loc) const {
    return range.start() <= loc && loc < range.end();
}

bool SyntaxIndexer::isIdToken(const parsing::TokenKind kind) const {
    return kind == parsing::TokenKind::Identifier || kind == parsing::TokenKind::SystemIdentifier ||
           kind == parsing::TokenKind::Directive || kind == parsing::TokenKind::MacroUsage;
}

const slang::parsing::Token* SyntaxIndexer::getWordTokenAt(slang::SourceLocation loc) const {
    auto atInd = tokenIndexBefore(loc);
    if (atInd == -1) {
        return nullptr;
    }
    if (isIdToken(collected[atInd]->kind) && editorContains(collected[atInd]->range(), loc)) {
        return collected[atInd];
    }
    if (atInd == 0) {
        return nullptr;
    }
    // SomePkg::var
    //        ^^ may be the first loc on this token, but want to match to SomePkg
    if (isIdToken(collected[atInd - 1]->kind) &&
        editorContains(collected[atInd - 1]->range(), loc)) {
        return collected[atInd - 1];
    }
    return nullptr;
}

const parsing::Token* SyntaxIndexer::getNavigationTokenAt(SourceLocation loc) const {
    if (auto* token = getWordTokenAt(loc))
        return token;
    auto isKeywordMethod = [&](const parsing::Token* token) {
        if (!token)
            return false;
        using Kind = parsing::TokenKind;
        if (token->kind != Kind::AndKeyword && token->kind != Kind::OrKeyword &&
            token->kind != Kind::XorKeyword && token->kind != Kind::UniqueKeyword)
            return false;
        const auto* previous = getTokenBefore(token->location());
        return previous && previous->kind == Kind::Dot;
    };
    if (const auto* token = getTokenAt(loc); isKeywordMethod(token))
        return token;
    if (auto* token = getTokenAt(loc);
        token && (token->kind == parsing::TokenKind::VirtualKeyword ||
                  token->kind == parsing::TokenKind::InterfaceKeyword)) {
        auto* parent = getTokenParent(token);
        if (parent && parent->kind == syntax::SyntaxKind::VirtualInterfaceType)
            return token;
    }
    auto* left = getTokenBefore(loc);
    return left && left->range().end() == loc && (isIdToken(left->kind) || isKeywordMethod(left))
               ? left : nullptr;
}

const slang::parsing::Token* SyntaxIndexer::getTokenAt(slang::SourceLocation loc) const {
    auto atInd = tokenIndexBefore(loc);
    if (atInd == -1) {
        return nullptr;
    }
    auto tok = collected[atInd];
    if (tok->range().contains(loc)) {
        return tok;
    }
    return nullptr;
}

const slang::parsing::Token* SyntaxIndexer::getTokenBefore(slang::SourceLocation loc) const {
    auto index = tokenIndexBefore(loc);
    while (index >= 0 && collected[index]->location() >= loc)
        index--;
    if (index >= 0 && loc < collected[index]->range().end())
        index--;
    return index >= 0 ? collected[index] : nullptr;
}

const slang::parsing::Token* SyntaxIndexer::getTokenAfter(slang::SourceLocation loc) const {
    if (loc.buffer() != m_buffer || collected.empty())
        return nullptr;

    auto it = std::lower_bound(collected.begin(), collected.end(), loc,
                               [](const parsing::Token* token, SourceLocation location) {
                                   return token->location() < location;
                               });
    return it != collected.end() ? *it : nullptr;
}

const syntax::SyntaxNode* SyntaxIndexer::getTokenParent(const parsing::Token* tok) const {
    auto it = tokenToParent.find(tok);
    if (it == tokenToParent.end()) {
        return nullptr;
    }
    return it->second;
}

const syntax::SyntaxNode* SyntaxIndexer::getSyntaxAt(slang::SourceLocation loc) const {
    auto beforeIndex = tokenIndexBefore(loc);

    // Before first token
    if (beforeIndex == -1) {
        return nullptr;
    }

    auto beforeToken = collected[beforeIndex];

    // Inside a token
    if (loc < beforeToken->range().end() ||
        (beforeToken->isMissing() && loc == beforeToken->location())) {
        return getTokenParent(beforeToken);
    }

    // After last token
    if (beforeIndex + 1 >= static_cast<int>(collected.size())) {
        return nullptr;
    }

    // Find first common ancestor
    auto beforeSyntax = getTokenParent(beforeToken);
    SmallSet<const syntax::SyntaxNode*, 16> beforeParents;
    for (auto ptr = beforeSyntax; ptr != nullptr; ptr = ptr->parent) {
        beforeParents.insert(ptr);
    }
    auto afterSyntax = getTokenParent(collected[beforeIndex + 1]);
    for (auto ptr = afterSyntax; ptr != nullptr; ptr = ptr->parent) {
        if (beforeParents.contains(ptr)) {
            return ptr;
        }
    }
    return nullptr;
}
} // namespace server
