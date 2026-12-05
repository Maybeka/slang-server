//------------------------------------------------------------------------------
// MemberCompletions.cpp
// Lexical, member-access, and scoped-access completions.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "completions/MemberCompletions.h"
#include "completions/SystemTaskCompletions.h"

#include "Indexer.h"
#include "ServerDriver.h"
#include "completions/InstanceCompletions.h"
#include "completions/KeywordCompletions.h"
#include "document/ShallowAnalysis.h"
#include "lsp/LspTypes.h"
#include "lsp/SnippetString.h"
#include "lsp/URI.h"
#include "util/Formatting.h"
#include "util/Logging.h"
#include "util/SlangExtensions.h"
#include <algorithm>
#include <fmt/format.h>
#include <rfl/UnderlyingEnums.hpp>
#include <rfl/from_generic.hpp>
#include <rfl/to_generic.hpp>
#include <unordered_map>
#include <unordered_set>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/SemanticFacts.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/TypePrinter.h"
#include "slang/parsing/TokenKind.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxNode.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"

namespace server::completions {
using namespace slang;

namespace {

// Native source views are parsed in their physical include-root context. A
// retained active instance can instead belong to a larger single compilation
// unit; imports from other root files must not leak into that source's UI.
auto completionSourceRoot(const ast::Symbol& symbol) {
    std::filesystem::path result;
    const auto scope = symbol.getParentScope();
    const auto sources = scope ? scope->getCompilation().getSourceManager() : nullptr;
    if (!sources || !symbol.location)
        return result;
    auto location = sources->getFullyExpandedLoc(symbol.location);
    while (auto parent = sources->getIncludedFrom(location.buffer()))
        location = sources->getFullyExpandedLoc(parent);
    return sources->getFullPath(location.buffer());
}

bool sourceMemberVisible(const ast::Symbol& member, const ast::Symbol& boundary) {
    const auto body = boundary.as_if<ast::InstanceBodySymbol>();
    const auto definitionScope = body ? body->getDefinition().getParentScope() : nullptr;
    if (!definitionScope || &body->getCompilation() == &definitionScope->getCompilation())
        return true; // Preserve the ordinary native compilation-unit view.
    const auto source = completionSourceRoot(member);
    const auto target = completionSourceRoot(boundary);
    return source.empty() || target.empty() || source == target;
}

bool sourceImportVisible(const ast::Symbol& import, const ast::Symbol& boundary) {
    // The ordering query returns optional<bool>; a known false result must
    // reject, while incomparable retained scopes retain the source-root check.
    return import.isDeclaredBefore(boundary) != false && sourceMemberVisible(import, boundary);
}

const ast::Symbol& unwrapCompletionMember(const ast::Symbol& symbol) {
    auto* result = &symbol;
    while (auto* member = result->as_if<ast::TransparentMemberSymbol>())
        result = &member->wrapped;
    return *result;
}

bool isClassMemberVisible(const ast::Symbol& member, const ast::Scope* fromScope) {
    const auto& symbol = unwrapCompletionMember(member);
    return fromScope ? ast::Lookup::isVisibleFrom(symbol, *fromScope)
                     : ast::Lookup::getVisibility(symbol) == ast::Visibility::Public;
}

bool isConstructor(const ast::Symbol& symbol) {
    if (auto* method = symbol.as_if<ast::SubroutineSymbol>())
        return method->flags.has(ast::MethodFlags::Constructor);
    if (auto* prototype = symbol.as_if<ast::MethodPrototypeSymbol>())
        return prototype->flags.has(ast::MethodFlags::Constructor);
    return false;
}

void retainFirstCompletionForEachName(std::vector<lsp::CompletionItem>& results) {
    std::unordered_set<std::string> labels;
    std::erase_if(results, [&](const auto& item) { return !labels.insert(item.label).second; });
}

bool requiresClassHandle(const ast::Symbol& symbol) {
    if (auto* property = symbol.as_if<ast::ClassPropertySymbol>())
        return property->lifetime == ast::VariableLifetime::Automatic;
    if (auto* method = symbol.as_if<ast::SubroutineSymbol>())
        return !method->flags.has(ast::MethodFlags::Static) &&
               !method->flags.has(ast::MethodFlags::Constructor);
    if (auto* prototype = symbol.as_if<ast::MethodPrototypeSymbol>())
        return !prototype->flags.has(ast::MethodFlags::Static) &&
               !prototype->flags.has(ast::MethodFlags::Constructor);
    if (auto* constraint = symbol.as_if<ast::ConstraintBlockSymbol>())
        return !constraint->flags.has(ast::ConstraintBlockFlags::Static);
    return false;
}

bool isStaticInitializer(const CompletionContext& context) {
    for (auto* node = context.syntax; node; node = node->parent.get()) {
        if (node->kind != syntax::SyntaxKind::EqualsValueClause || !node->parent)
            continue;
        if (auto* declaration = node->parent->as_if<syntax::DeclaratorSyntax>()) {
            const auto* symbol = context.analysis->getSymbolAtToken(&declaration->name);
            const auto* declaredType = symbol ? symbol->getDeclaredType() : nullptr;
            return declaredType &&
                   !declaredType->getFlags().has(ast::DeclaredTypeFlags::AutomaticInitializer);
        }
    }
    return false;
}

bool visibleInContext(const ast::Symbol& symbol, CompletionContextKind context) {
    if (symbol.kind == ast::SymbolKind::GenericClassDef && symbol.name == "weak_reference") {
        const auto* parent = symbol.getParentScope();
        if (parent && &parent->asSymbol() == &parent->getCompilation().getStdPackage() &&
            parent->getCompilation().languageVersion() < LanguageVersion::v1800_2023)
            return false;
    }
    if (context == CompletionContextKind::Type || context == CompletionContextKind::ModuleMember ||
        context == CompletionContextKind::PortList)
        return symbol.isType() || symbol.kind == ast::SymbolKind::GenericClassDef ||
               symbol.kind == ast::SymbolKind::TypeParameter;
    return context != CompletionContextKind::Expression ||
           (symbol.kind != ast::SymbolKind::ClassType &&
            symbol.kind != ast::SymbolKind::GenericClassDef);
}

// Candidates come from declarations and actual imports. slang decides which names
// may be imported from this package, including re-exports across package chains.
template<typename Emit>
void forEachPublicMember(const ast::PackageSymbol& package, ast::Compilation& consumer, Emit emit) {
    std::unordered_set<std::string_view> seen;
    auto candidate = [&](std::string_view name) {
        if (!name.empty() && seen.insert(name).second) {
            if (auto* symbol = package.findForImport(name))
                emit(*symbol);
        }
    };
    for (const auto& member : package.members())
        candidate(member.name);

    auto* imports = package.getWildcardImportData();
    if (!imports)
        return;
    bool wildcardExports = package.hasExportAll;
    if (auto syntax = package.getSyntax()) {
        for (auto member : syntax->as<syntax::ModuleDeclarationSyntax>().members) {
            if (member->kind != syntax::SyntaxKind::PackageExportDeclaration)
                continue;
            for (auto item : member->as<syntax::PackageExportDeclarationSyntax>().items) {
                if (item->item.kind == parsing::TokenKind::Star)
                    wildcardExports = true;
                else
                    candidate(item->item.valueText());
            }
        }
    }
    if (wildcardExports) {
        package.resolveExports();
        consumer.forceElaborateForWildcardLookup(package);
        SmallVector<std::string_view, 8> importedNames;
        for (const auto& [name, _] : imports->importedSymbols)
            importedNames.push_back(name);
        for (auto name : importedNames)
            candidate(name);
    }
}

bool hasSourceLocation(const ast::Symbol& symbol) {
    return symbol.location && symbol.location != SourceLocation::NoLocation;
}

std::string getCompletionTypeString(const ast::Symbol& symbol, const ast::Type& type) {
    if (type.isError()) {
        if (auto* value = symbol.as_if<ast::ValueSymbol>()) {
            if (auto result = getDeclaredTypeString(*value))
                return std::move(*result);
        }
    }
    ast::TypePrinter printer;
    printer.options.anonymousTypeStyle = ast::TypePrintingOptions::FriendlyName;
    printer.append(type);
    return printer.toString();
}

const ast::Type* getResolvedTypeParameter(const ast::Symbol& symbol) {
    auto* typeSymbol = &symbol;
    if (auto* modportPort = symbol.as_if<ast::ModportPortSymbol>();
        modportPort && modportPort->internalSymbol) {
        typeSymbol = modportPort->internalSymbol;
    }

    auto* value = typeSymbol->as_if<ast::ValueSymbol>();
    if (!value)
        return nullptr;
    return getTypeParameterTargetType(value->getType());
}

std::string getTypeDetail(const ast::Type& type) {
    ast::TypePrinter printer;
    printer.options.elideScopeNames = true;
    printer.options.skipTypeDefs = true;
    printer.options.anonymousTypeStyle = ast::TypePrintingOptions::FriendlyName;
    printer.append(type);
    return printer.toString();
}

class CompletionSymbolFinder
    : public ast::ASTVisitor<CompletionSymbolFinder, ast::VisitFlags::Symbols> {
public:
    CompletionSymbolFinder(SourceLocation location, ast::SymbolKind kind, std::string_view name,
                           std::string_view symbolPath, const lsp::RequestContext& ctx) :
        location(location), kind(kind), name(name), symbolPath(symbolPath), ctx(ctx) {}

    template<typename T>
        requires std::is_base_of_v<ast::Symbol, T>
    void handle(const T& symbol) {
        ctx.checkpoint("while locating completion symbol");
        if (!inspect(symbol))
            return;
        if constexpr (std::is_base_of_v<ast::ValueSymbol, T>) {
            auto type = &unwrapErrorType(symbol.getType());
            while (type->isArray())
                type = &unwrapErrorType(*type->getArrayElementType());
            if (type->isStruct() || type->isUnion())
                type->visit(*this);
        }
        visitDefault(symbol);
    }

    void handle(const ast::TransparentMemberSymbol& symbol) {
        if (inspect(symbol))
            symbol.wrapped.visit(*this);
    }

    void handle(const ast::TypeAliasType& symbol) {
        if (inspect(symbol))
            symbol.getDeclaredType()->getType().visit(*this);
    }

    void handle(const ast::TypeParameterSymbol& symbol) {
        if (inspect(symbol))
            symbol.getTypeAlias().visit(*this);
    }

    const ast::Symbol* result = nullptr;

private:
    bool inspect(const ast::Symbol& symbol) {
        if (result || !visited.insert(&symbol).second)
            return false;
        if (symbol.location == location && symbol.kind == kind && symbol.name == name &&
            symbol.getHierarchicalPath() == symbolPath) {
            result = &symbol;
            return false;
        }
        return true;
    }

    SourceLocation location;
    ast::SymbolKind kind;
    std::string_view name;
    std::string_view symbolPath;
    const lsp::RequestContext& ctx;
    std::unordered_set<const ast::Symbol*> visited;
};

class LexicalCompletionQuery final : public MemberCompletionQuery {
public:
    LexicalCompletionQuery(lsp::Range replacementRange, SourceLocation cursor, bool followedByCall,
                           bool followedByInstantiation, const parsing::Token* constructorPrefix) :
        MemberCompletionQuery(std::move(replacementRange), followedByCall,
                              followedByInstantiation), cursor(cursor),
        constructorPrefix(constructorPrefix) {}

    CompletionQueryKind kind() const final { return CompletionQueryKind::Lexical; }

    void getCompletions(std::vector<lsp::CompletionItem>& results, CompletionDispatch& dispatch,
                        const std::shared_ptr<SlangDoc>& doc,
                        const CompletionContext& context) const final {
        if (context.lspContext.triggerKind == lsp::CompletionTriggerKind::TriggerCharacter)
            return;

        if (auto randomize = context.analysis->getRandomizeCompletions(cursor, false)) {
            const bool deferEdits = resolvesCompletionEdits(dispatch);
            for (auto* member : randomize->members) {
                if (visibleInContext(*member, CompletionContextKind::Expression)) {
                    results.push_back(getCompletion(*member, randomize->caller, doc->getURI().str(),
                                                    followedByCall, deferEdits));
                }
            }
            if (randomize->caller) {
                addCompletions(results, randomize->caller, CompletionContextKind::Expression,
                               randomize->caller, doc->getURI().str(), followedByCall, deferEdits);
                retainFirstCompletionForEachName(results);
            }
            return;
        }

        INFO("General completions with context: {}", toString(context.kind));
        const auto* binItem = context.analysis->getCoverageBinItemType(cursor);
        if (binItem) {
            results.push_back(lsp::CompletionItem{
                .label = "item",
                .labelDetails = lsp::CompletionItemLabelDetails{.detail = " " + getTypeString(*binItem)},
                .kind = lsp::CompletionItemKind::Variable,
            });
        }
        InstanceCompletionQuery::addCompletions(results, getIndexer(dispatch), context);
        if (context.scope) {
            if (context.kind == CompletionContextKind::ModuleMember)
                addKeywordCompletions(results, *context.analysis->getSyntaxTree(), cursor);
            addCompletions(results, context.scope, context.kind, context.scope, doc->getURI().str(),
                           followedByCall, resolvesCompletionEdits(dispatch));
        }
        if (binItem)
            retainFirstCompletionForEachName(results);
        if (!constructorPrefix)
            return;
        const auto* type = context.analysis->getNewCompletionTarget(*constructorPrefix);
        const auto* cls = type ? type->as_if<ast::ClassType>() : nullptr;
        if (!cls || cls->isAbstract || cls->isInterface)
            return;
        const auto* ctor = cls->getConstructor();
        if (ctor && !isClassMemberVisible(*ctor, context.scope))
            return;
        const bool needsArguments = ctor && std::ranges::any_of(
            ctor->getArguments(), [](const auto* argument) { return !argument->getDefaultValue(); });
        lsp::CompletionItem item = needsArguments
            ? getCompletion(*ctor, context.scope, doc->getURI().str(), followedByCall, false)
            : lsp::CompletionItem{.label = "new", .kind = lsp::CompletionItemKind::Constructor,
                                  .insertText = followedByCall ? "new" : "new()"};
        std::erase_if(results, [](const auto& candidate) { return candidate.label == "new"; });
        results.push_back(std::move(item));
    }

private:
    SourceLocation cursor;
    const parsing::Token* constructorPrefix;
};

class MemberAccessCompletionQuery final : public MemberCompletionQuery {
public:
    MemberAccessCompletionQuery(lsp::Range replacementRange, const parsing::Token* dot,
                                bool followedByCall) :
        MemberCompletionQuery(std::move(replacementRange), followedByCall), dot(dot) {}

    CompletionQueryKind kind() const final { return CompletionQueryKind::MemberAccess; }

    void getCompletions(std::vector<lsp::CompletionItem>& results, CompletionDispatch& dispatch,
                        const std::shared_ptr<SlangDoc>& doc,
                        const CompletionContext& context) const final {
        if (!dot)
            return;
        const auto* receiver = context.analysis->getMemberReceiver(*dot, true);
        const ast::Symbol* symbol = receiver ? receiver->type.get() : nullptr;
        auto* receiverToken = symbol ? dot
                                     : context.analysis->syntaxes.getTokenBefore(dot->location());
        if (!receiverToken)
            return;
        if (!symbol)
            symbol = context.analysis->getSymbolAtToken(receiverToken);
        if (!receiver && (!symbol || receiverToken->kind == parsing::TokenKind::CloseParenthesis ||
                          receiverToken->kind == parsing::TokenKind::CloseBracket)) {
            const auto* bound = context.analysis->getMemberReceiver(*dot, false);
            if (bound && !bound->bad()) {
                receiver = bound;
                symbol = receiver->type.get();
                receiverToken = dot;
            }
        }
        if (!symbol) {
            auto indexMethod = context.analysis->getArrayIteratorIndexMethod(*dot);
            if (!indexMethod.empty()) {
                results.push_back(getIteratorIndexCompletion(indexMethod));
                return;
            }
            WARN("No symbol found for token {}, checking index.", receiverToken->valueText());
            auto symbolLoc = getIndexer(dispatch).getNearestSymbolLoc(receiverToken->valueText(),
                                                                      doc->getURI().getPath());
            if (!symbolLoc) {
                WARN("No symbol found in index for {}", receiverToken->valueText());
                return;
            }
            auto targetDoc = getDriver(dispatch).getDocument(URI::fromFile(*symbolLoc->uri));
            if (!targetDoc)
                return;
            symbol = targetDoc->getAnalysis()->getDefinition(receiverToken->valueText());
            if (!symbol) {
                WARN("No symbol found in compilation for {}", receiverToken->valueText());
                return;
            }
        }

        if (ast::DefinitionSymbol::isKind(symbol->kind)) {
            auto& definition = symbol->as<ast::DefinitionSymbol>();
            if (definition.definitionKind == ast::DefinitionKind::Interface) {
                for (auto& modport : definition.modports) {
                    results.push_back(lsp::CompletionItem{.label = std::string(modport),
                                                          .kind = lsp::CompletionItemKind::Field,
                                                          .documentation = svCodeBlock(
                                                              fmt::format("modport {}", modport)),
                                                          .insertText = escapeIdentifier(modport)});
                }
                return;
            }
        }

        auto* targetScope = context.analysis->getScopeFromSym(symbol);
        const auto* type = symbol->as_if<ast::Type>();
        if (auto* value = symbol->as_if<ast::ValueSymbol>())
            type = &value->getType();
        auto kind = type ? type->getCanonicalType().kind : symbol->kind;
        if (symbol->kind == ast::SymbolKind::Sequence)
            kind = ast::SymbolKind::SequenceType;
        const auto* receiverSymbol = receiver ? receiver->getSymbolReference() : symbol;
        const auto* iterator = receiverSymbol ? receiverSymbol->as_if<ast::IteratorSymbol>()
                                              : nullptr;
        const auto indexMethod = iterator ? iterator->indexMethodName : std::string_view{};
        if (!targetScope || kind == ast::SymbolKind::EnumType ||
            kind == ast::SymbolKind::ConstraintBlock || kind == ast::SymbolKind::SequenceType)
            addBuiltinMethodCompletions(results, *context.analysis->getCompilation(), kind);
        if (!indexMethod.empty()) {
            std::erase_if(results, [&](const auto& item) { return item.label == indexMethod; });
            results.push_back(getIteratorIndexCompletion(indexMethod));
        }
        bool randomReceiver = receiver ? receiver->isRandomVariable()
                                       : symbol->getRandMode() != ast::RandMode::None;
        if (!receiver && !randomReceiver && symbol->kind == ast::SymbolKind::Field) {
            if (const auto* fieldScope = symbol->getParentScope();
                fieldScope && fieldScope->asSymbol().kind == ast::SymbolKind::UnpackedStructType) {
                const auto* fieldReceiver = context.analysis->getMemberReceiver(*dot, false);
                randomReceiver = fieldReceiver && fieldReceiver->isRandomVariable();
            }
        }
        if (randomReceiver)
            addBuiltinMethodCompletions(results, *context.analysis->getCompilation(),
                                        ast::SymbolKind::ClassProperty);
        if (!targetScope) {
            if (!results.empty())
                return;
            WARN("No scope found for sym {}: {}", symbol->getHierarchicalPath(),
                 toString(symbol->kind));
            return;
        }

        INFO("Getting hierarchical completions for symbol {} in scope {}", symbol->name,
             symbol->getHierarchicalPath());
        // Slang hoists inherited members into the derived scope. Preserve their
        // declaring scope so clients can rank the receiver's own members first.
        std::unordered_map<const ast::Scope*, size_t> classDepths;
        auto* classType = targetScope->asSymbol().as_if<ast::ClassType>();
        for (auto* type = classType; type;) {
            if (!classDepths.emplace(type, classDepths.size()).second)
                break;
            auto* base = type->getBaseClass();
            type = base ? base->getCanonicalType().as_if<ast::ClassType>() : nullptr;
        }
        const auto firstMember = results.size();
        std::string_view previousLabel;
        for (auto& member : targetScope->members()) {
            if (member.name.empty() || member.name == previousLabel || member.name == indexMethod)
                continue;
            if (classType && !isClassMemberVisible(member, context.scope))
                continue;
            previousLabel = member.name;
            results.push_back(
                getHierarchicalCompletion(*symbol, member, doc->getURI().str(), followedByCall,
                                          resolvesCompletionEdits(dispatch), {}, receiverToken));
            if (classType) {
                auto* declaringScope = unwrapCompletionMember(member).getParentScope();
                auto found = classDepths.find(declaringScope);
                auto depth = found == classDepths.end() ? classDepths.size() : found->second;
                results.back().sortText = fmt::format("slang-member:{:010}:{}", depth,
                                                      results.back().label);
            }
        }
        if (classType)
            std::stable_sort(results.begin() + firstMember, results.end(),
                             [](const auto& a, const auto& b) { return a.sortText < b.sortText; });

        auto* targetType = targetScope->asSymbol().as_if<ast::Type>();
        if (!targetType || !targetType->isStruct())
            return;

        std::vector<const ast::Type*> activeTypes{&targetType->getCanonicalType()};
        auto addNestedFields = [&](auto&& self, const ast::FieldSymbol& parent,
                                   std::string_view prefix, std::string_view sourcePrefix) -> void {
            auto& fieldType = unwrapErrorType(parent.getType()).getCanonicalType();
            if (!fieldType.isStruct() ||
                std::ranges::find(activeTypes, &fieldType) != activeTypes.end()) {
                return;
            }

            activeTypes.push_back(&fieldType);
            for (auto& nestedMember : fieldType.as<ast::Scope>().members()) {
                auto* nestedField = nestedMember.as_if<ast::FieldSymbol>();
                if (!nestedField || nestedField->name.empty())
                    continue;

                auto label = fmt::format("{}.{}", prefix, nestedField->name);
                auto item = getHierarchicalCompletion(parent, *nestedField, doc->getURI().str(),
                                                      followedByCall, resolvesCompletionEdits(dispatch),
                                                      label);
                auto escaped = escapeIdentifier(nestedField->name);
                if (escaped || prefix != sourcePrefix) {
                    auto segment = escaped ? std::string_view(*escaped) : nestedField->name;
                    item.insertText = fmt::format("{}.{}", sourcePrefix, segment);
                }
                auto spelling = item.insertText;
                results.push_back(std::move(item));
                self(self, *nestedField, label, spelling ? std::string_view(*spelling) : label);
            }
            activeTypes.pop_back();
        };

        for (auto& member : targetScope->members()) {
            if (auto* field = member.as_if<ast::FieldSymbol>(); field && !field->name.empty() &&
                field->name != indexMethod) {
                auto escaped = escapeIdentifier(field->name);
                addNestedFields(addNestedFields, *field, field->name,
                                escaped ? std::string_view(*escaped) : field->name);
            }
        }
    }

private:
    const parsing::Token* dot;
};

class ScopedAccessCompletionQuery final : public MemberCompletionQuery {
public:
    ScopedAccessCompletionQuery(lsp::Range replacementRange, const parsing::Token* receiverToken,
                                bool followedByCall) :
        MemberCompletionQuery(std::move(replacementRange), followedByCall),
        receiverToken(receiverToken) {}

    CompletionQueryKind kind() const final { return CompletionQueryKind::ScopedAccess; }

    void getCompletions(std::vector<lsp::CompletionItem>& results, CompletionDispatch& dispatch,
                        const std::shared_ptr<SlangDoc>& doc,
                        const CompletionContext& context) const final {
        auto& analysis = context.analysis;
        if (!analysis || !analysis->getCompilation()) {
            ERROR("No analysis or compilation available for document {}", doc->getPath());
            return;
        }
        if (!receiverToken) {
            WARN("No receiver token found before '::'");
            return;
        }
        if (receiverToken->kind == parsing::TokenKind::LocalKeyword) {
            if (auto randomize = analysis->getRandomizeCompletions(receiverToken->location(), true)) {
                addCompletions(results, randomize->caller, CompletionContextKind::Expression,
                               randomize->caller, doc->getURI().str(), followedByCall,
                               resolvesCompletionEdits(dispatch));
                retainFirstCompletionForEachName(results);
                return;
            }
        }

        auto* receiver = analysis->getSymbolAtToken(receiverToken);
        if (!receiver)
            receiver = analysis->getCompilation()->getPackage(receiverToken->valueText());
        if (auto* generic = receiver ? receiver->as_if<ast::GenericClassDefSymbol>() : nullptr) {
            const auto& scope = context.scope ? *context.scope : analysis->getCompilation()->getRoot();
            auto [current, _] = ast::Lookup::getContainingClass(scope);
            receiver = current && current->genericClass == generic
                           ? current
                           : generic->getDefaultSpecialization(scope);
        }
        auto* targetScope = analysis->getScopeFromSym(receiver);
        if (!targetScope) {
            WARN("No scoped completion target found for {}", receiverToken->valueText());
            return;
        }

        INFO("Looking for scoped members in {}", targetScope->asSymbol().getHierarchicalPath());
        if (auto* package = targetScope->asSymbol().as_if<ast::PackageSymbol>()) {
            addPackageCompletions(results, *package, CompletionContextKind::Unknown, context.scope,
                                  doc->getURI().str(), followedByCall,
                                  resolvesCompletionEdits(dispatch));
            return;
        }
        if (const auto* classType = targetScope->asSymbol().as_if<ast::ClassType>()) {
            const auto& scope = context.scope ? *context.scope : analysis->getCompilation()->getRoot();
            auto [currentClass, inStatic] = ast::Lookup::getContainingClass(scope);
            const bool hasImplicitHandle = currentClass && !inStatic && !isStaticInitializer(context);
            for (const auto& member : targetScope->members()) {
                if (member.name.empty() || !isClassMemberVisible(member, &scope))
                    continue;
                const auto& symbol = unwrapCompletionMember(member);
                if (classType->isAbstract && isConstructor(symbol))
                    continue;
                if (requiresClassHandle(symbol) &&
                    (!hasImplicitHandle ||
                     !ast::Lookup::isAccessibleFrom(symbol, *currentClass))) {
                    continue;
                }
                results.push_back(getCompletion(symbol, context.scope, doc->getURI().str(),
                                                followedByCall, resolvesCompletionEdits(dispatch)));
            }
            return;
        }
        addCompletions(results, targetScope, CompletionContextKind::Expression, context.scope,
                       doc->getURI().str(), followedByCall, resolvesCompletionEdits(dispatch));
    }

private:
    const parsing::Token* receiverToken;
};

} // namespace

std::unique_ptr<CompletionQuery> MemberCompletionQuery::createLexical(
    lsp::Range replacementRange, SourceLocation cursor, bool followedByCall,
    bool followedByInstantiation, const parsing::Token* constructorPrefix) {
    return std::make_unique<LexicalCompletionQuery>(replacementRange, cursor, followedByCall,
                                                   followedByInstantiation, constructorPrefix);
}

std::unique_ptr<CompletionQuery> MemberCompletionQuery::createMemberAccess(
    lsp::Range replacementRange, const parsing::Token* dot, bool followedByCall) {
    return std::make_unique<MemberAccessCompletionQuery>(replacementRange, dot, followedByCall);
}

std::unique_ptr<CompletionQuery> MemberCompletionQuery::createScopedAccess(
    lsp::Range replacementRange, const parsing::Token* receiverToken, bool followedByCall) {
    return std::make_unique<ScopedAccessCompletionQuery>(replacementRange, receiverToken,
                                                         followedByCall);
}

lsp::CompletionItemKind MemberCompletionQuery::getCompletionKind(const slang::ast::Symbol& symbol) {
    switch (symbol.kind) {
        case slang::ast::SymbolKind::Variable:
        case slang::ast::SymbolKind::Net:
            return lsp::CompletionItemKind::Variable;
        case slang::ast::SymbolKind::Parameter:
            return lsp::CompletionItemKind::TypeParameter;
        case slang::ast::SymbolKind::TypeAlias: {
            auto& typeAlias = symbol.as<slang::ast::TypeAliasType>();
            if (typeAlias.isEnum()) {
                return lsp::CompletionItemKind::Enum;
            }
            else {
                return lsp::CompletionItemKind::Struct;
            }
        }
        case slang::ast::SymbolKind::TypeParameter:
            return lsp::CompletionItemKind::Struct;
        case slang::ast::SymbolKind::ClassType:
        case slang::ast::SymbolKind::GenericClassDef:
            return lsp::CompletionItemKind::Class;
        case slang::ast::SymbolKind::Subroutine:
            if (auto* parent = symbol.getParentScope();
                parent && parent->asSymbol().kind == ast::SymbolKind::ClassType)
                return lsp::CompletionItemKind::Method;
            return lsp::CompletionItemKind::Function;
        case slang::ast::SymbolKind::MethodPrototype:
            return lsp::CompletionItemKind::Method;
        case slang::ast::SymbolKind::Port:
        case slang::ast::SymbolKind::InterfacePort:
            return lsp::CompletionItemKind::Interface;
        case slang::ast::SymbolKind::Instance:
        case slang::ast::SymbolKind::InstanceArray:
        case slang::ast::SymbolKind::UninstantiatedDef:
            return lsp::CompletionItemKind::Class;
        case slang::ast::SymbolKind::EnumValue:
            return lsp::CompletionItemKind::EnumMember;
        case slang::ast::SymbolKind::GenerateBlock:
        case slang::ast::SymbolKind::GenerateBlockArray:
            // Ideally would be "Module" which looks like '{}', but we have to diff between
            // actual module completions
            return lsp::CompletionItemKind::Snippet;
        default:
            return lsp::CompletionItemKind::Property;
    }
};

std::string getInstanceArrayCompletionDetail(const ast::InstanceArraySymbol& array) {
    const ast::Symbol* element = &array;
    std::string dimensions;

    while (auto nestedArray = element->as_if<ast::InstanceArraySymbol>()) {
        if (nestedArray->elements.empty())
            return std::string(toString(array.kind));

        dimensions += fmt::format("[{}]", nestedArray->elements.size());
        element = nestedArray->elements.front();
    }

    if (auto instance = element->as_if<ast::InstanceSymbol>())
        return std::string(instance->getDefinition().name) + dimensions;

    return std::string(toString(element->kind)) + dimensions;
}

std::string getMemberCompletionDetail(const slang::ast::Symbol& symbol) {
    // Detail str is shown in the dropdown next to the names; show brief type information, fall back
    // to kind. The kind is already revealed in the icon (completionKind above), so we don't need to
    // repeat this.
    std::string detailStr;

    if (slang::ast::SubroutineSymbol::isKind(symbol.kind)) {
        auto& subroutine = symbol.as<slang::ast::SubroutineSymbol>();
        detailStr = subroutineString(subroutine.subroutineKind);
    }
    else if (auto* prototype = symbol.as_if<ast::MethodPrototypeSymbol>()) {
        detailStr = subroutineString(prototype->subroutineKind);
    }
    else if (symbol.kind == slang::ast::SymbolKind::TypeAlias) {
        auto& typeAlias = symbol.as<slang::ast::TypeAliasType>();
        auto& unwrapped = unwrapErrorType(typeAlias);
        if (unwrapped.kind != ast::SymbolKind::ErrorType) {
            detailStr = toString(unwrapped.kind);
        }
        else {
            detailStr = "TypeAlias";
        }
    }
    else if (slang::ast::TypeParameterSymbol::isKind(symbol.kind)) {
        detailStr = "type";
    }
    else if (slang::ast::InterfacePortSymbol::isKind(symbol.kind)) {
        auto& port = symbol.as<slang::ast::InterfacePortSymbol>();
        detailStr = port.interfaceDef ? std::string{port.interfaceDef->name} : "interface";
        if (!port.modport.empty()) {
            detailStr += ".";
            detailStr += port.modport;
        }
        if (auto portSyntax = port.getSyntax()) {
            if (auto declarator = portSyntax->as_if<syntax::DeclaratorSyntax>()) {
                for (auto dimension : declarator->dimensions) {
                    detailStr +=
                        syntax::SyntaxPrinter().setIncludeComments(false).print(*dimension).str();
                }
            }
        }
    }
    else if (slang::ast::PortSymbol::isKind(symbol.kind)) {
        auto& port = symbol.as<slang::ast::PortSymbol>();
        auto& typeSymbol = port.internalSymbol ? *port.internalSymbol : symbol;
        detailStr = portString(port.direction) + " " +
                    getCompletionTypeString(typeSymbol, port.getType());
    }
    else if (slang::ast::InstanceSymbol::isKind(symbol.kind)) {
        auto& defName = symbol.as<slang::ast::InstanceSymbol>().getDefinition().name;
        detailStr = std::string{defName};
    }
    else if (auto instance = symbol.as_if<ast::UninstantiatedDefSymbol>()) {
        // A source-only completion context can retain an instance declaration
        // before its provider is available. Its syntactic provider name and
        // instance category remain known without elaborating that provider.
        detailStr = std::string{instance->definitionName};
    }
    else if (slang::ast::InstanceArraySymbol::isKind(symbol.kind)) {
        detailStr = getInstanceArrayCompletionDetail(symbol.as<ast::InstanceArraySymbol>());
    }
    else {
        if (auto* resolvedType = getResolvedTypeParameter(symbol))
            detailStr = getTypeDetail(*resolvedType);

        bool supportsDeclaredTypeDetail = slang::ast::ValueSymbol::isKind(symbol.kind) ||
                                          slang::ast::ParameterSymbol::isKind(symbol.kind);
        auto declType = symbol.getDeclaredType();
        // For value symbols, unwrap their type to see in the dropdown, and go one layer up for
        // the syntax to include the type
        if (detailStr.empty() && supportsDeclaredTypeDetail && declType &&
            declType->getTypeSyntax()) {
            auto typeSyntax = declType->getTypeSyntax();
            if (typeSyntax) {
                detailStr = slang::syntax::SyntaxPrinter()
                                .setIncludeComments(false)
                                .print(*typeSyntax)
                                .str();
            }
        }
        else if (detailStr.empty() && supportsDeclaredTypeDetail) {
            detailStr = toString(symbol.kind);
        }
    }

    ltrim(detailStr);
    squashSpaces(detailStr);
    return detailStr;
}

lsp::CompletionItem MemberCompletionQuery::getHierarchicalCompletion(
    const slang::ast::Symbol& parentSymbol, const slang::ast::Symbol& symbol,
    std::string_view documentUri, bool labelOnly, bool deferCallableEdit,
    std::string_view completionLabel, const parsing::Token* receiver) {

    auto retainReceiver = [&](lsp::CompletionItem item) {
        auto* value = parentSymbol.as_if<ast::ValueSymbol>();
        auto* receiverType = value ? &value->getType() : parentSymbol.as_if<ast::Type>();
        while (receiverType && unwrapErrorType(*receiverType).isArray())
            receiverType = unwrapErrorType(*receiverType).getArrayElementType();
        auto* receiverClass = receiverType ? unwrapErrorType(*receiverType).as_if<ast::ClassType>()
                                           : nullptr;
        auto* declaringScope = unwrapCompletionMember(symbol).getParentScope();
        auto* declaringClass = declaringScope ? declaringScope->asSymbol().as_if<ast::ClassType>()
                                              : nullptr;
        bool specializedClass = (receiverClass && receiverClass->genericClass) ||
                                (declaringClass && declaringClass->genericClass);
        auto* port = parentSymbol.as_if<ast::InterfacePortSymbol>();
        auto* connection = port && port->interfaceDef ? port->getConnection().first : nullptr;
        auto* array = connection ? connection->as_if<ast::InstanceArraySymbol>() : nullptr;
        bool recoveredPort = array && array->elements.empty();
        bool virtualInterface = receiverType &&
                                unwrapErrorType(*receiverType).kind ==
                                    ast::SymbolKind::VirtualInterfaceType;
        if (receiver && item.data && (virtualInterface || recoveredPort ||
                                      (receiverType && specializedClass))) {
            // Virtual and recovered interface receivers can be absent from the
            // hierarchy. Class specializations can share a path with a different
            // signature. Reuse the receiver selected by this completion.
            auto data = rfl::from_generic<CompletionData, rfl::UnderlyingEnums>(*item.data);
            if (data) {
                data->receiverBufferId = receiver->location().buffer().getId();
                data->receiverOffset = receiver->location().offset();
                item.data = rfl::to_generic<rfl::UnderlyingEnums>(*data);
            }
        }
        return item;
    };
    if (ast::FieldSymbol::isKind(symbol.kind)) {
        auto& field = symbol.as<ast::FieldSymbol>();
        auto* resolvedType = getResolvedTypeParameter(symbol);
        auto detailStr = resolvedType ? getTypeDetail(*resolvedType)
                                      : getCompletionTypeString(field, field.getType());
        auto valSym = parentSymbol.as_if<ast::ValueSymbol>();
        auto descStr = valSym ? valSym->getType().getLexicalPath() : parentSymbol.getLexicalPath();
        auto label = completionLabel.empty() ? std::string{symbol.name}
                                             : std::string{completionLabel};
        auto item = lsp::CompletionItem{
            .label = label,
            .labelDetails =
                lsp::CompletionItemLabelDetails{
                    .detail = " " + detailStr,
                    .description = descStr,
                },
            .kind = getCompletionKind(symbol),
            .documentation = std::nullopt,
            .filterText = label,
            .insertText = completionLabel.empty() ? escapeIdentifier(label) : std::nullopt,
            .data = rfl::to_generic<rfl::UnderlyingEnums>(CompletionData{
                .documentUri = std::string(documentUri),
                .symbolPath = symbol.getHierarchicalPath(),
                .symbolName = std::string{symbol.name},
                .bufferId = symbol.location.buffer().getId(),
                .offset = symbol.location.offset(),
                .symbolKind = symbol.kind,
                .labelOnly = labelOnly,
            }),
        };
        if (!hasSourceLocation(symbol)) {
            resolve(symbol, item);
            item.data.reset();
        }
        return retainReceiver(std::move(item));
    }
    else {
        // hierarchical completions;
        return retainReceiver(getCompletion(symbol, symbol.getParentScope(), documentUri, labelOnly,
                                            deferCallableEdit));
    }
}

template<typename Callable>
static void setSubroutineCompletionEdit(const Callable& subroutine, lsp::CompletionItem& item) {
    SnippetString toInsert;
    if (subroutine.flags.has(ast::MethodFlags::Constructor))
        toInsert.appendText(subroutine.name);
    else
        toInsert.appendText(escapeIdentifier(subroutine.name).value_or(std::string(subroutine.name)));
    toInsert.appendText("(");
    auto args = subroutine.getArguments();
    for (auto& arg : args) {
        auto argType = getCompletionTypeString(*arg, arg->getType());
        auto name = escapeIdentifier(arg->name).value_or(std::string(arg->name));

        // TODO: We should use textDocument/signatureHelp to show types and default values
        if (arg->getDefaultValue() && arg->getDefaultValue()->syntax) {
            toInsert.appendPlaceholder(fmt::format("{} /* : {} = {} */", name, argType,
                                                   arg->getDefaultValue()->syntax->toString()));
        }
        else {
            toInsert.appendPlaceholder(fmt::format("{} /* {} */", name, argType));
        }

        if (arg != args.back())
            toInsert.appendText(", ");
    }
    toInsert.appendText(")");
    item.insertText = toInsert.getValue();
    item.insertTextFormat = lsp::InsertTextFormat::Snippet;
}

lsp::CompletionItem MemberCompletionQuery::getCompletion(const slang::ast::Symbol& rawSymbol,
                                                         const slang::ast::Scope* currentScope,
                                                         std::string_view documentUri,
                                                         bool labelOnly, bool deferCallableEdit) {

    const auto& symbol = unwrapCompletionMember(rawSymbol);
    auto detailStr = getMemberCompletionDetail(symbol);

    // Check if symbol is from a different scope and add lexical path
    std::optional<std::string> descriptionStr;
    auto parentScope = symbol.getParentScope();
    bool sameScope = parentScope == currentScope;
    if (!sameScope && parentScope && currentScope) {
        const auto parent = parentScope->asSymbol().as_if<ast::InstanceBodySymbol>();
        const auto current = currentScope->asSymbol().as_if<ast::InstanceBodySymbol>();
        if (parent && current)
            sameScope = &currentScope->getCompilation().getCurrentInstanceBody(*parent) == current;
    }
    if (parentScope && !sameScope) {
        auto hierPath = parentScope->asSymbol().getLexicalPath();
        if (!hierPath.empty()) {
            descriptionStr = hierPath;
        }
    }

    const auto* subroutine = symbol.as_if<ast::SubroutineSymbol>();
    const auto* prototype = symbol.as_if<ast::MethodPrototypeSymbol>();
    const bool constructor = isConstructor(symbol);
    const auto* variable = symbol.name == "this" ? symbol.as_if<ast::VariableSymbol>() : nullptr;
    const bool implicitThis = variable && variable->flags.has(ast::VariableFlags::CompilerGenerated);
    auto item = lsp::CompletionItem{
        .label = std::string{symbol.name},
        .labelDetails = lsp::CompletionItemLabelDetails{.detail = " " + detailStr,
                                                        .description = descriptionStr},
        .kind = getCompletionKind(symbol),
        .documentation = std::nullopt,
        .filterText = std::string{symbol.name},
        .insertText = constructor || implicitThis ? std::nullopt : escapeIdentifier(symbol.name),
        .data = rfl::to_generic<rfl::UnderlyingEnums>(CompletionData{
            .documentUri = std::string(documentUri),
            .symbolPath = symbol.getHierarchicalPath(),
            .symbolName = std::string{symbol.name},
            .bufferId = symbol.location.buffer().getId(),
            .offset = symbol.location.offset(),
            .symbolKind = symbol.kind,
            .labelOnly = labelOnly,
        }),
    };

    if (!deferCallableEdit || !hasSourceLocation(symbol)) {
        if (subroutine)
            setSubroutineCompletionEdit(*subroutine, item);
        else if (prototype)
            setSubroutineCompletionEdit(*prototype, item);
    }

    if (!hasSourceLocation(symbol) || symbol.kind == ast::SymbolKind::Iterator) {
        resolve(symbol, item, true);
        item.data.reset();
    }
    return item;
}

void MemberCompletionQuery::resolve(const slang::ast::Symbol& rawSymbol, lsp::CompletionItem& item,
                                    bool resolveCallableEdit) {
    const auto& symbol = unwrapCompletionMember(rawSymbol);
    const syntax::SyntaxNode* symSyntax = nullptr;
    std::string docStr;

    if (slang::ast::SubroutineSymbol::isKind(symbol.kind)) {
        auto& subroutine = symbol.as<slang::ast::SubroutineSymbol>();
        if (resolveCallableEdit)
            setSubroutineCompletionEdit(subroutine, item);
        if (symbol.getSyntax()) {
            symSyntax = symbol.getSyntax();
        }
        else {
            docStr = fmt::format("{} {}(...)", subroutine.getReturnType().toString(), symbol.name);
        }
    }
    else if (auto* prototype = symbol.as_if<ast::MethodPrototypeSymbol>()) {
        if (resolveCallableEdit)
            setSubroutineCompletionEdit(*prototype, item);
        symSyntax = symbol.getSyntax();
    }
    else if (symbol.kind == slang::ast::SymbolKind::TypeAlias ||
             symbol.kind == slang::ast::SymbolKind::TypeParameter) {
        symSyntax = symbol.kind == slang::ast::SymbolKind::TypeParameter
                        ? symbol.as<ast::TypeParameterSymbol>().getTypeAlias().getSyntax()
                        : symbol.getSyntax();
        if (symSyntax && symSyntax->kind == syntax::SyntaxKind::TypeAssignment &&
            symSyntax->parent &&
            symSyntax->parent->kind == syntax::SyntaxKind::TypeParameterDeclaration)
            symSyntax = symSyntax->parent;
    }
    else if (auto* iterator = symbol.as_if<ast::IteratorSymbol>()) {
        docStr = fmt::format("{} {}", iterator->getType().toString(), iterator->name);
    }
    else if (slang::ast::ValueSymbol::isKind(symbol.kind) ||
             slang::ast::PortSymbol::isKind(symbol.kind) ||
             slang::ast::TypeParameterSymbol::isKind(symbol.kind) ||
             slang::ast::InterfacePortSymbol::isKind(symbol.kind)) {

        // TODO: find a more consistent way to pick out the full decl
        if (symbol.getSyntax()) {
            if (symbol.getSyntax()->parent) {
                symSyntax = symbol.getSyntax()->parent;
            }
            else {
                symSyntax = symbol.getSyntax();
            }
        }
    }
    else if (slang::ast::InstanceSymbol::isKind(symbol.kind)) {
        symSyntax = symbol.getSyntax();
    }
    else if (symbol.getSyntax()) {
        symSyntax = symbol.getSyntax();
    }
    if (symSyntax) {
        item.documentation = svCodeBlock(*symSyntax);
    }
    else {
        item.documentation = docStr;
    }
}

void MemberCompletionQuery::addPackageCompletions(std::vector<lsp::CompletionItem>& results,
                                                  const ast::PackageSymbol& package,
                                                  CompletionContextKind kind,
                                                  const ast::Scope* originalScope,
                                                  std::string_view documentUri, bool labelOnly,
                                                  bool deferCallableEdit) {
    auto& consumer = originalScope ? originalScope->getCompilation() : package.getCompilation();
    forEachPublicMember(package, consumer, [&](const ast::Symbol& symbol) {
        if (visibleInContext(symbol, kind))
            results.push_back(
                getCompletion(symbol, originalScope, documentUri, labelOnly, deferCallableEdit));
    });
}

/// Get completions for members in a scope, including the enclosing compilation unit
void MemberCompletionQuery::addCompletions(std::vector<lsp::CompletionItem>& results,
                                           const slang::ast::Scope* scope,
                                           CompletionContextKind contextKind,
                                           const slang::ast::Scope* originalScope,
                                           std::string_view documentUri, bool labelOnly,
                                           bool deferCallableEdit, bool includeImports) {

    if (!scope) {
        ERROR("No scope for member completion");
        return;
    }

    // Walk up through the compilation unit, but don't include the root's design hierarchy.
    const slang::ast::Scope* currentScope = scope;
    const slang::ast::Symbol* prevSym = nullptr;
    SmallVector<std::string_view, 2> iteratorNames;
    while (currentScope) {
        // Add members from the current scope
        for (auto& member : currentScope->members()) {
            if (&member == prevSym || (prevSym && prevSym->kind == ast::SymbolKind::Subroutine &&
                                       member.kind == ast::SymbolKind::Subroutine &&
                                       &member.as<ast::SubroutineSymbol>().getCompilation() !=
                                           &prevSym->as<ast::SubroutineSymbol>().getCompilation() &&
                                       member.name == prevSym->name &&
                                       member.getParentScope() == prevSym->getParentScope())) {
                // Skip the previous scope, as we should have no reason to reference it
                continue;
            }
            if (member.name.empty() || member.kind == slang::ast::SymbolKind::Package) {
                continue;
            }
            if (prevSym && currentScope->asSymbol().kind == ast::SymbolKind::CompilationUnit &&
                !sourceMemberVisible(member, *prevSym))
                continue;
            if (currentScope->asSymbol().kind == ast::SymbolKind::InstanceBody &&
                !sourceMemberVisible(member, currentScope->asSymbol()))
                continue;
            if (prevSym && currentScope->asSymbol().kind == ast::SymbolKind::CompilationUnit &&
                member.kind == ast::SymbolKind::ExplicitImport &&
                !sourceImportVisible(member, *prevSym))
                continue;
            if (!visibleInContext(unwrapCompletionMember(member), contextKind) &&
                member.kind != ast::SymbolKind::ExplicitImport)
                continue;
            if (!iteratorNames.empty() &&
                std::ranges::find(iteratorNames, member.name) != iteratorNames.end())
                continue;
            if (member.kind == ast::SymbolKind::Iterator)
                iteratorNames.push_back(member.name);

            // ports are in there twice as value symbols and port symbols, so skip the value
            if ((member.kind == slang::ast::SymbolKind::Variable ||
                 member.kind == slang::ast::SymbolKind::Net) &&
                results.size() > 0 && results.back().label == member.name) {
                continue;
            }

            // unwrap enum values, explicit imports
            if (slang::ast::TransparentMemberSymbol::isKind(member.kind)) {
                auto& wrapped = member.as<slang::ast::TransparentMemberSymbol>().wrapped;
                results.push_back(getCompletion(wrapped, originalScope, documentUri, labelOnly,
                                                deferCallableEdit));
            }
            else if (slang::ast::ExplicitImportSymbol::isKind(member.kind)) {
                auto importSym = member.as<slang::ast::ExplicitImportSymbol>().importedSymbol();
                if (importSym && visibleInContext(*importSym, contextKind)) {
                    results.push_back(getCompletion(*importSym, originalScope, documentUri,
                                                    labelOnly, deferCallableEdit));
                }
            }
            else {
                results.push_back(getCompletion(member, originalScope, documentUri, labelOnly,
                                                deferCallableEdit));
            }
        }

        // Add wildcard imports
        if (auto importData = currentScope->getWildcardImportData(); includeImports && importData) {
            for (auto import : importData->wildcardImports) {
                // A retained definition can share a full compilation unit.
                // Use native declaration lookup positions rather than expose
                // wildcard imports outside that definition's visible prefix.
                if (prevSym && currentScope->asSymbol().kind == ast::SymbolKind::CompilationUnit &&
                    !sourceImportVisible(*import, *prevSym))
                    continue;
                auto package = import->getPackage();
                if (package != nullptr) {
                    INFO("Adding wildcard imports from package {}", package->name);
                    addPackageCompletions(results, *package, contextKind, originalScope,
                                          documentUri, labelOnly, deferCallableEdit);
                }
            }
        }

        // Package members are only available through imports or scoped access.
        auto& parentSymbol = currentScope->asSymbol();
        if (parentSymbol.kind == slang::ast::SymbolKind::CompilationUnit ||
            parentSymbol.kind == slang::ast::SymbolKind::Package) {
            break;
        }

        // Move up to parent scope
        prevSym = &currentScope->asSymbol();
        currentScope = parentSymbol.getParentScope();
    }
}

void MemberCompletionQuery::retainReceiverText(lsp::CompletionItem& item, const SlangDoc& doc) {
    if (!item.data || !doc.getVersion())
        return;
    const auto* object = std::get_if<rfl::Generic::Object>(&item.data->variant());
    if (!object || !std::ranges::any_of(*object, [](const auto& entry) {
            return entry.first == "receiverBufferId";
        }))
        return;
    auto data = rfl::from_generic<CompletionData, rfl::UnderlyingEnums>(*item.data);
    if (!data || !data->receiverBufferId)
        return;
    // An include can have a separate physical buffer ID for the same editor
    // text. Admit that alias only by exact file and byte identity. Macro and
    // private slice offsets remain subject to their existing certificate checks.
    if (*data->receiverBufferId != doc.getBuffer().getId()) {
        auto& sm = doc.getSourceManager();
        BufferID receiver(*data->receiverBufferId, "completion receiver source");
        if (!sm.isFileLoc(SourceLocation(receiver, 0)) ||
            sm.getFullPath(receiver) != sm.getFullPath(doc.getBuffer()) ||
            sm.getSourceText(receiver) != doc.getText())
            return;
    }
    data->receiverTextIdentity = doc.getCompletionTextIdentity();
    item.data = rfl::to_generic<rfl::UnderlyingEnums>(*data);
}

void MemberCompletionQuery::resolveLogical(CompletionDispatch& dispatch, lsp::CompletionItem& item,
                                           const lsp::RequestContext& ctx) {
    if (!item.data)
        return;
    auto data = rfl::from_generic<CompletionData, rfl::UnderlyingEnums>(*item.data);
    if (!data) {
        item.data.reset();
        return;
    }
    if (data->receiverBufferId) {
        auto doc = getDriver(dispatch).getDocument(URI(data->documentUri));
        if (!doc || !doc->getVersion() || !data->receiverTextIdentity ||
            *data->receiverTextIdentity != doc->getCompletionTextIdentity() ||
            !data->receiverOffset || *data->receiverOffset >= doc->getText().size()) {
            item.data.reset();
            return;
        }
        auto analysis = doc->getAnalysis(ctx);
        if (!analysis) {
            item.data.reset();
            return;
        }
        // Rebind the same text offset through the current receiver specialization.
        // Never use a buffer ID from the retired source namespace.
        data->receiverBufferId = analysis->getBuffer().getId();
        data->bufferId = 0;
        data->offset = 0;
        item.data = rfl::to_generic<rfl::UnderlyingEnums>(*data);
        resolve(dispatch, item, ctx, std::move(analysis));
        return;
    }
    // Expired physical IDs / offsets are never interpreted in the replacement SourceManager.
    // Native lexical handles already allow a fresh qualified-name lookup when source identity
    // expires.
    data->bufferId = 0;
    data->offset = 0;
    item.data = rfl::to_generic<rfl::UnderlyingEnums>(*data);
    resolve(dispatch, item, ctx);
}

void MemberCompletionQuery::resolve(CompletionDispatch& dispatch, lsp::CompletionItem& item,
                                    const lsp::RequestContext& ctx,
                                    std::shared_ptr<ShallowAnalysis> analysis) {
    if (!item.data)
        return;

    auto data = rfl::from_generic<CompletionData, rfl::UnderlyingEnums>(*item.data);
    item.data.reset();
    if (!data) {
        WARN("Invalid member completion data for {}: {}", item.label, data.error().what());
        return;
    }

    auto doc = getDriver(dispatch).getDocument(URI(data->documentUri));
    if (!doc)
        return;
    if (data->receiverTextIdentity &&
        (!doc->getVersion() || *data->receiverTextIdentity != doc->getCompletionTextIdentity()))
        return;

    if (!analysis)
        analysis = doc->getAnalysis(ctx);
    if (!analysis || !analysis->getCompilation())
        return;

    auto& root = analysis->getCompilation()->getRoot();
    const ast::Symbol* symbol = nullptr;
    if (data->receiverBufferId) {
        // An item from an older edited buffer cannot safely reuse its byte offset.
        if (*data->receiverBufferId != analysis->getBuffer().getId() || !data->receiverOffset)
            return;
        auto* token = analysis->syntaxes.getTokenAt(
            SourceLocation(analysis->getBuffer(), *data->receiverOffset));
        const ast::Symbol* receiver = token && token->kind == parsing::TokenKind::Dot
                                          ? analysis->getMemberReceiverType(*token, false)
                                          : analysis->getSymbolAtToken(token);
        auto* scope = analysis->getScopeFromSym(receiver);
        symbol = scope ? scope->find(data->symbolName) : nullptr;
        if (symbol)
            symbol = &unwrapCompletionMember(*symbol);
        if (!symbol || (symbol->kind != data->symbolKind &&
                        !(data->symbolKind == ast::SymbolKind::MethodPrototype &&
                          symbol->kind == ast::SymbolKind::Subroutine)))
            return;
    }
    const ast::Symbol* logical = nullptr;
    bool lookedUpPath = false;
    auto lookupPath = [&]() -> const ast::Symbol* {
        if (!lookedUpPath) {
            lookedUpPath = true;
            ctx.throwIfCancelled("before completion symbol lookup");
            try {
                logical = root.lookupName(data->symbolPath, ast::LookupLocation::max,
                                          ast::LookupFlags::AllowUnnamedGenerate);
            }
            catch (const std::exception& e) {
                WARN("Invalid symbol path for completion {}: {}", item.label, e.what());
            }
        }
        return logical;
    };
    if (!symbol && data->bufferId) {
        // A completion already carries its exact current-graph address. Most
        // names resolve directly; validate every physical/semantic coordinate
        // before using it instead of scanning unrelated retained design trees.
        auto candidate = lookupPath();
        if (candidate) {
            candidate = &unwrapCompletionMember(*candidate);
            // Hierarchical lookup exposes a port's internal net/variable. The
            // completion selected the port declaration, including its direction.
            if (candidate->kind != data->symbolKind)
                if (auto parent = candidate->getParentScope())
                    if (auto body = parent->asSymbol().as_if<ast::InstanceBodySymbol>())
                        for (auto port : body->getPortList())
                            if (port->kind == data->symbolKind && port->name == data->symbolName) {
                                candidate = port;
                                break;
                            }
            if (data->symbolKind == ast::SymbolKind::MethodPrototype)
                if (auto method = candidate->as_if<ast::SubroutineSymbol>())
                    if (auto prototype = method->getPrototype())
                        candidate = prototype;
            if (candidate->location == SourceLocation(
                    BufferID(data->bufferId, "completion item resolve"), data->offset) &&
                candidate->kind == data->symbolKind && candidate->name == data->symbolName &&
                candidate->getHierarchicalPath() == data->symbolPath)
                symbol = candidate;
        }
    }
    if (!symbol && data->bufferId) {
        // Forwarded nominal fields can belong to an immutable provider buffer,
        // not the querying document's current buffer. Search only the current
        // graph, still requiring exact location, kind, name and instance path.

        CompletionSymbolFinder finder(
            SourceLocation(BufferID(data->bufferId, "completion item resolve"), data->offset),
            data->symbolKind, data->symbolName, data->symbolPath, ctx);
        for (auto fn : analysis->getShallowCompilation()->getBodyQueryRoots())
            fn->visit(finder);
        if (!finder.result)
            root.visit(finder);
        // Imported packages are registered in the compilation's package map,
        // but are not children of its current compilation units. Enum members
        // reached through retained typedefs still need the same exact search.
        if (!finder.result)
            if (auto separator = data->symbolPath.find("::"); separator != std::string::npos)
                if (auto package = analysis->getCompilation()->getPackage(
                        std::string_view(data->symbolPath).substr(0, separator)))
                    package->visit(finder);
        symbol = finder.result;
    }
    if (!symbol)
        symbol = lookupPath();
    if (!symbol) {
        WARN("No symbol found for completion {} at {}", item.label, data->symbolPath);
        return;
    }

    // Name lookup unwraps an extern method prototype to its implementation.
    // Preserve the declaration selected by the completion response, including
    // its documentation, when a logical handle is rebound after retirement.
    if (data->symbolKind == ast::SymbolKind::MethodPrototype) {
        if (auto* subroutine = symbol->as_if<ast::SubroutineSymbol>())
            if (auto* prototype = subroutine->getPrototype())
                symbol = prototype;
    }
    if (symbol->kind == ast::SymbolKind::Subroutine)
        for (auto body : analysis->getShallowCompilation()->getBodyQueryRoots())
            if (symbol->getParentScope() == body->getParentScope() && symbol->name == body->name)
                symbol = body;
    ctx.throwIfCancelled("before formatting completion item");
    resolve(*symbol, item, resolvesCompletionEdits(dispatch));
    if (!data->labelOnly)
        updateCompletionEditText(item);
}

} // namespace server::completions
