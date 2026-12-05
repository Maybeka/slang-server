//------------------------------------------------------------------------------
// DefinitionInfo.cpp
// Hover rendering for resolved definitions.
//
// SPDX-FileCopyrightText: Hudson River Trading
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "document/DefinitionInfo.h"

#include "SystemTaskDocs.h"
#include "document/ShallowAnalysis.h"
#include "lsp/URI.h"
#include "util/Converters.h"
#include "util/Formatting.h"
#include "util/Markdown.h"
#include "util/SlangExtensions.h"
#include <algorithm>
#include <filesystem>
#include <span>
#include <type_traits>

#include "slang/analysis/ValueDriver.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/CoverSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/NetType.h"
#include "slang/ast/types/Type.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/syntax/SyntaxNode.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/SmallMap.h"
#include "slang/util/SmallVector.h"

namespace server {
using namespace slang;

std::string formatAssertionFormal(const ast::AssertionPortSymbol& formal) {
    std::string result;
    if (formal.direction) {
        const auto* owner = formal.getParentScope();
        const auto kind = owner ? owner->asSymbol().kind : ast::SymbolKind::Unknown;
        if (kind != ast::SymbolKind::Checker && kind != ast::SymbolKind::CheckerInstanceBody)
            result = "local ";
        result += portString(*formal.direction) + " ";
    }
    auto* typeSyntax = formal.declaredType.getResolvedTypeSyntax();
    result += typeSyntax ? detailFormat(*typeSyntax) : getTypeString(formal.declaredType.getType());
    result += ' ';
    result += escapeIdentifier(formal.name).value_or(std::string(formal.name));
    auto* syntax = formal.getSyntax();
    if (const auto* item = syntax ? syntax->as_if<syntax::AssertionItemPortSyntax>() : nullptr) {
        for (auto* dimension : item->dimensions)
            result += detailFormat(*dimension);
    }
    if (formal.defaultValueSyntax)
        result += " = " + detailFormat(*formal.defaultValueSyntax);
    return result;
}

namespace {

const ast::InstanceSymbol* getFirstInstanceElement(const ast::InstanceArraySymbol& array) {
    auto* current = &array;
    while (current && !current->elements.empty()) {
        auto* element = current->elements.front();
        if (auto* instance = element->as_if<ast::InstanceSymbol>())
            return instance;

        current = element->as_if<ast::InstanceArraySymbol>();
    }

    return nullptr;
}

std::string getInstanceArrayShape(const ast::InstanceArraySymbol& array) {
    std::string shape;
    auto* current = &array;
    while (current) {
        shape += fmt::format("[{}]", current->range.fullWidth());
        if (current->elements.empty())
            break;

        current = current->elements.front()->as_if<ast::InstanceArraySymbol>();
    }

    return shape;
}

std::string_view getPortDirectionHeader(ast::ArgumentDirection direction) {
    switch (direction) {
        case ast::ArgumentDirection::In:
            return "Input";
        case ast::ArgumentDirection::Out:
            return "Output";
        case ast::ArgumentDirection::InOut:
            return "InOut";
        case ast::ArgumentDirection::Ref:
            return "Ref";
        default:
            return {};
    }
}

void renderSymbolHeaderName(markup::Paragraph& infoPg, const ast::Symbol& symbol,
                            std::string_view kindOverride = {}) {
    if (!kindOverride.empty()) {
        infoPg.appendBold(kindOverride).appendCode(symbol.name);
        return;
    }

    if (auto* parameter = symbol.as_if<ast::ParameterSymbol>();
        parameter && parameter->isFromGenvar()) {
        infoPg.appendBold("Genvar").appendCode(symbol.name);
        return;
    }

    if (auto* definition = symbol.as_if<ast::DefinitionSymbol>()) {
        infoPg.appendBold(toString(definition->definitionKind)).appendCode(symbol.name);
        return;
    }

    if (auto* instance = symbol.as_if<ast::InstanceSymbol>()) {
        infoPg.appendCode(instance->getDefinition().name).appendText(" ").appendCode(symbol.name);
        return;
    }

    if (auto* array = symbol.as_if<ast::InstanceArraySymbol>()) {
        if (auto* instance = getFirstInstanceElement(*array)) {
            infoPg
                .appendCode(fmt::format("{}{}", instance->getDefinition().name,
                                        getInstanceArrayShape(*array)))
                .appendText(" ")
                .appendCode(symbol.name);
            return;
        }
    }

    if (auto* port = symbol.as_if<ast::ModportPortSymbol>()) {
        infoPg
            .appendBold(fmt::format("{} {}", getPortDirectionHeader(port->direction),
                                    toString(symbol.kind)))
            .appendCode(symbol.name);
        return;
    }

    // Better handling for ports to show direction
    if (auto* value = symbol.as_if<ast::ValueSymbol>()) {
        if (auto* port = value->getFirstPortBackref()) {
            infoPg
                .appendBold(fmt::format("{} {}", getPortDirectionHeader(port->port->direction),
                                        toString(symbol.kind)))
                .appendCode(symbol.name);
            return;
        }
    }

    infoPg.appendBold(toString(symbol.kind)).appendCode(symbol.name);
}

bool appendSourceLink(markup::Paragraph& paragraph, SourceLocation location,
                      const SourceManager& sourceManager, std::string_view label = {});

struct IncompleteSubtype {
    std::string type;
    SourceLocation location;
};

bool collectIncompleteSubtypes(const ast::Type& type, std::vector<IncompleteSubtype>& subtypes,
                               SmallSet<const ast::Type*, 8>& seenTypes,
                               std::vector<const ast::Type*>& activeTypes) {
    if (!type.isError())
        return false;

    const auto& recoveredType = unwrapErrorType(type);
    if ((!recoveredType.isStruct() && !recoveredType.isUnion()) ||
        std::ranges::find(activeTypes, &recoveredType) != activeTypes.end()) {
        return false;
    }

    bool found = false;
    activeTypes.push_back(&recoveredType);
    for (const auto& member : recoveredType.as<ast::Scope>().members()) {
        auto* field = member.as_if<ast::FieldSymbol>();
        if (!field || !field->getType().isError())
            continue;

        if (!collectIncompleteSubtypes(field->getType(), subtypes, seenTypes, activeTypes)) {
            std::string typeText = "Incomplete type";
            SourceLocation typeLocation = field->location;
            if (auto* fieldSyntax = field->getSyntax()) {
                if (auto* declarator = fieldSyntax->as_if<syntax::DeclaratorSyntax>()) {
                    if (auto* memberSyntax =
                            declarator->parent->as_if<syntax::StructUnionMemberSyntax>()) {
                        typeText = detailFormat(*memberSyntax->type);
                        typeLocation = memberSyntax->type->getFirstToken().location();
                    }
                }
            }
            if (field->getType().kind == ast::SymbolKind::TypeAlias)
                typeLocation = field->getType().location;
            if (seenTypes.insert(&field->getType()).second)
                subtypes.emplace_back(std::move(typeText), typeLocation);
        }
        found = true;
    }
    activeTypes.pop_back();
    return found;
}

void renderIncompleteSubtypes(markup::Paragraph& infoPg, const ast::Type& type,
                              const SourceManager& sourceManager) {
    if (!type.isError())
        return;

    std::vector<IncompleteSubtype> subtypes;
    SmallSet<const ast::Type*, 8> seenTypes;
    std::vector<const ast::Type*> activeTypes;
    collectIncompleteSubtypes(type, subtypes, seenTypes, activeTypes);
    if (subtypes.empty())
        return;

    infoPg.appendText("Incomplete subtypes: ");
    for (size_t i = 0; i < subtypes.size(); i++) {
        if (i > 0)
            infoPg.appendText(", ");
        appendSourceLink(infoPg, subtypes[i].location, sourceManager, subtypes[i].type);
    }
    infoPg.newLine();
}

void renderSymbolType(markup::Paragraph& infoPg, const ast::Symbol& symbol,
                      const SourceManager& sourceManager) {
    if (const auto* alias = symbol.as_if<ast::TypeAliasType>(); alias && !symbol.getSyntax()) {
        const auto* scope = alias->getParentScope();
        if (scope && scope->asSymbol().kind == ast::SymbolKind::CoverCrossBody) {
            infoPg.appendText("Type: ").appendCode(getTypeString(alias->targetType.getType())).newLine();
            return;
        }
    }
    if (getExplicitNonAnsiPort(symbol)) {
        auto describePort = [&](const auto& port) {
            auto& type = port.getType();
            infoPg.appendText("Direction: ").appendCode(portString(port.direction)).newLine();
            if (!type.isError()) {
                infoPg.appendText("Type: ")
                    .appendText(getTypeString(type, TypeStringMode::FriendlyMarkdownQuoted))
                    .newLine();
            }
        };
        if (auto* port = symbol.as_if<ast::PortSymbol>())
            describePort(*port);
        else
            describePort(symbol.as<ast::MultiPortSymbol>());
        return;
    }
    if (auto* formal = symbol.as_if<ast::AssertionPortSymbol>()) {
        infoPg.appendText("Formal parameter: ").appendCode(formatAssertionFormal(*formal)).newLine();
        return;
    }
    if (ast::ValueSymbol::isKind(symbol.kind) && symbol.kind != ast::SymbolKind::EnumValue) {
        const auto& valSym = symbol.as<ast::ValueSymbol>();
        const auto& type = valSym.getType();
        auto declaredType = type.isError() ? getDeclaredTypeString(valSym) : std::nullopt;
        if (declaredType) {
            infoPg.appendText("Declared Type: ");
            if (!type.isAlias() ||
                !appendSourceLink(infoPg, type.location, sourceManager, *declaredType)) {
                infoPg.appendCode(*declaredType);
            }
        }
        else {
            infoPg.appendText("Type: ");
            auto typeString = getTypeString(type, TypeStringMode::Friendly);
            auto* resolvedType = getTypeParameterTargetType(type);
            if ((!resolvedType ||
                 !appendSourceLink(infoPg, resolvedType->location, sourceManager, typeString)) &&
                !appendSourceLink(infoPg, type.location, sourceManager, typeString)) {
                infoPg.appendText(getTypeString(type, TypeStringMode::FriendlyMarkdownQuoted));
            }
        }
        infoPg.newLine();
        if (const auto* iterator = symbol.as_if<ast::IteratorSymbol>();
            iterator && iterator->getParentScope()) {
            const auto* point = iterator->getParentScope()->asSymbol().as_if<ast::CoverpointSymbol>();
            const auto* sampled = point ? point->declaredType.getInitializer() : nullptr;
            const auto* source = sampled ? sampled->getSymbolReference() : nullptr;
            const auto* value = source ? source->as_if<ast::ValueSymbol>() : nullptr;
            if (value && value->getType().isAlias() && &value->getType() != &type) {
                const auto& sourceType = value->getType();
                infoPg.appendText("Sampled value type: ");
                if (!appendSourceLink(infoPg, sourceType.location, sourceManager, sourceType.name))
                    infoPg.appendCode(sourceType.name);
                infoPg.newLine();
            }
        }
        if (auto* net = symbol.as_if<ast::NetSymbol>(); net && net->isImplicit &&
            !net->netType.isError()) {
            infoPg.appendText("Net type: ").appendCode(net->netType.name).newLine();
        }
        if (!ast::ParameterSymbol::isKind(symbol.kind) && !type.isError() &&
            type.getBitWidth() > 1) {
            infoPg.appendText("Width: ")
                .appendCode(fmt::format("{}", type.getBitWidth()))
                .newLine();
        }
    }
}

struct DriverGroup {
    const ast::Symbol* containingSymbol;
    std::vector<const analysis::ValueDriver*> drivers;
    SmallVector<DefinitionInfo::SyntaxTarget, 4> displayTargets;
};

bool isPortDriver(const analysis::ValueDriver& driver) {
    return driver.isUnidirectionalPort() ||
           driver.flags.has(analysis::DriverFlags::ViaIndirectPort);
}

std::string getDriverInstanceDescription(const DriverGroup& group) {
    const ast::InstanceSymbol* instance = nullptr;
    if (group.containingSymbol->kind == ast::SymbolKind::Instance) {
        instance = &group.containingSymbol->as<ast::InstanceSymbol>();
    }
    else if (group.containingSymbol->kind == ast::SymbolKind::InstanceBody) {
        instance = group.containingSymbol->as<ast::InstanceBodySymbol>().parentInstance;
    }

    if (!instance)
        return {};

    return fmt::format("{} {}", instance->getDefinition().name, instance->getArrayName());
}

std::string getDriverDescription(const analysis::ValueDriver& driver) {
    if (isPortDriver(driver))
        return "via port";

    if (driver.flags.has(analysis::DriverFlags::Initializer))
        return "by initializer";

    if (driver.source == analysis::DriverSource::Subroutine)
        return "by subroutine";

    if (driver.source != analysis::DriverSource::Other) {
        return fmt::format("by {}", ast::SemanticFacts::getProcedureKindStr(
                                        static_cast<ast::ProceduralBlockKind>(driver.source)));
    }

    if (driver.kind == analysis::DriverKind::Continuous)
        return "by continuous assignment";

    return "by procedural assignment";
}

std::string getDriverGroupHeader(const DriverGroup& group) {
    std::vector<std::string> descriptions;
    const auto instanceDescription = getDriverInstanceDescription(group);
    for (const auto* driver : group.drivers) {
        auto description = getDriverDescription(*driver);
        if (isPortDriver(*driver) && !instanceDescription.empty())
            description += fmt::format(" from `{}`", instanceDescription);
        if (std::ranges::find(descriptions, description) == descriptions.end())
            descriptions.push_back(std::move(description));
    }

    std::string result = "Driven ";
    for (size_t i = 0; i < descriptions.size(); i++) {
        if (i != 0)
            result += " and ";
        result += descriptions[i];
    }
    return result;
}

const syntax::SyntaxNode* findSyntaxAt(const syntax::SyntaxNode& root, SourceLocation location) {
    if (!root.sourceRange().contains(location))
        return nullptr;

    for (size_t i = 0; i < root.getChildCount(); i++) {
        if (const auto* child = root.childNode(i)) {
            if (const auto* result = findSyntaxAt(*child, location))
                return result;
        }
    }
    return &root;
}

const syntax::SyntaxNode* getDriverSourceNode(const analysis::ValueDriver& driver) {
    if (!driver.flags.has(analysis::DriverFlags::Initializer) &&
        driver.containingSymbol->kind == ast::SymbolKind::ProceduralBlock) {
        return driver.containingSymbol->getSyntax();
    }

    if (driver.flags.has(analysis::DriverFlags::Initializer)) {
        if (auto* syntax = driver.getSymbol().getSyntax())
            return syntax;
    }

    const auto* expressionSyntax = driver.path.fullExpr ? driver.path.fullExpr->syntax : nullptr;
    if (expressionSyntax)
        return expressionSyntax;

    const auto* containingSyntax = driver.containingSymbol->getSyntax();
    const auto range = driver.getSourceRange();
    if (containingSyntax && range != SourceRange::NoLocation) {
        if (const auto* syntax = findSyntaxAt(*containingSyntax, range.start()))
            return syntax;
    }
    return containingSyntax;
}

const syntax::SyntaxNode* getDriverDisplayNode(const analysis::ValueDriver& driver) {
    const auto* node = getDriverSourceNode(driver);
    if (!node)
        return nullptr;

    if (isPortDriver(driver)) {
        for (auto* current = node; current; current = current->parent) {
            switch (current->kind) {
                case syntax::SyntaxKind::ExplicitAnsiPort:
                case syntax::SyntaxKind::ImplicitAnsiPort:
                case syntax::SyntaxKind::NamedPortConnection:
                case syntax::SyntaxKind::OrderedPortConnection:
                case syntax::SyntaxKind::PortDeclaration:
                    return current;
                default:
                    break;
            }
        }
    }
    else if (driver.kind == analysis::DriverKind::Continuous) {
        for (auto* current = node; current; current = current->parent) {
            if (current->kind == syntax::SyntaxKind::ContinuousAssign)
                return current;
        }
    }

    for (auto* current = node; current; current = current->parent) {
        switch (current->kind) {
            case syntax::SyntaxKind::ExpressionStatement:
            case syntax::SyntaxKind::ProceduralAssignStatement:
            case syntax::SyntaxKind::ProceduralDeassignStatement:
            case syntax::SyntaxKind::ProceduralForceStatement:
            case syntax::SyntaxKind::ProceduralReleaseStatement:
                return current;
            default:
                break;
        }
    }

    return &selectDisplayNode(*node);
}

bool appendSourceLink(markup::Paragraph& paragraph, SourceLocation location,
                      const SourceManager& sourceManager, std::string_view label) {
    const auto originalLoc = sourceManager.getFullyOriginalLoc(location);
    if (!sourceManager.isFileLoc(originalLoc))
        return false;

    const auto& path = sourceManager.getFullPath(originalLoc.buffer());
    if (path.empty())
        return false;

    const auto line = sourceManager.getRawLineNumber(originalLoc);
    const auto column = sourceManager.getColumnNumber(originalLoc);
    const auto linkLabel = label.empty()
                               ? fmt::format("{}:{}:{}", path.filename().string(), line, column)
                               : fmt::format("`{}`", label);
    const auto target = fmt::format("{}#L{},{}", URI::fromFile(path), line, column);
    if (label.empty())
        paragraph.appendText(" at ");
    paragraph.appendText(fmt::format("[{}](<{}>)", linkLabel, target));
    return true;
}

void appendSyntaxTargets(markup::Document& doc,
                         std::span<const DefinitionInfo::SyntaxTarget> targets,
                         const SourceManager& sm, const Config::HoverConfig& hovers) {
    const auto docCommentFormat = hovers.docCommentFormat.value();
    SmallVector<DefinitionInfo::SyntaxTarget, 4> renderedTargets;
    const bool rawDocComments = docCommentFormat == Config::HoverConfig::DocCommentFormat::raw;
    for (const auto& target : targets) {
        if (std::ranges::find(renderedTargets, target) != renderedTargets.end())
            continue;

        renderedTargets.push_back(target);
        const auto& displayNode = selectDisplayNode(*target.node);
        if (!rawDocComments) {
            const auto docComments = getDocCommentForHover(displayNode, docCommentFormat);
            if (!docComments.empty())
                doc.addParagraph().appendText(docComments).newLine();
        }
        target.renderCode(doc.addParagraph(), sm, rawDocComments, hovers.macroView.value());
    }
}

using DriverBits = std::pair<uint64_t, uint64_t>;

struct DrivenValue {
    const ast::ValueSymbol* symbol;
    std::optional<DriverBits> bits;
    bool operator==(const DrivenValue&) const = default;
};

std::optional<DriverBits> intersectDriverBits(DriverBits left, DriverBits right) {
    DriverBits intersection{std::max(left.first, right.first), std::min(left.second, right.second)};
    if (intersection.first > intersection.second)
        return std::nullopt;
    return intersection;
}

// Bounds are packed offsets from the least significant bit, independent of
// declaration direction and index base. Follow only the portions that survive
// assignment conversion and concatenation.
void appendDriverOperands(const ast::Expression& expression, DriverBits bits,
                          ast::EvalContext& context, SmallVectorBase<DrivenValue>& values) {
    const auto& expr = expression.unwrapImplicitConversions();
    const uint64_t width = expr.type->getBitWidth();
    if (!width)
        return;
    if (bits.first >= width && !expr.type->isSigned())
        return;
    bits = {std::min(bits.first, width - 1), std::min(bits.second, width - 1)};

    if (auto* concat = expr.as_if<ast::ConcatenationExpression>()) {
        uint64_t offset = width;
        for (const auto* operand : concat->operands()) {
            const uint64_t operandWidth = operand->type->getBitWidth();
            if (!operandWidth)
                continue;
            offset -= operandWidth;
            if (auto overlap = intersectDriverBits(bits, {offset, offset + operandWidth - 1})) {
                appendDriverOperands(*operand, {overlap->first - offset, overlap->second - offset},
                                     context, values);
            }
        }
        return;
    }

    ast::ValuePath path(expr, context);
    const auto* root = path.rootSymbol();
    if (!root)
        return;
    if (!path.lsp) {
        values.push_back({root, std::nullopt});
        return;
    }
    if (!path.isFullyStatic()) {
        values.push_back({root, path.lspBounds});
        return;
    }
    auto [low, high] = path.lspBounds;
    if (bits.first <= high - low)
        values.push_back(
            {root, DriverBits{low + bits.first, low + std::min(bits.second, high - low)}});
}

void appendInputDrivers(const analysis::ValueDriver& driver, DriverBits bits,
                        SmallVectorBase<DrivenValue>& values) {
    const auto* body = driver.containingSymbol->as_if<ast::InstanceBodySymbol>();
    const auto* instance = body ? body->parentInstance : nullptr;
    if (!instance || !instance->getParentScope())
        return;

    ast::EvalContext internalContext(ast::ASTContext(*body, ast::LookupLocation::max));
    ast::EvalContext externalContext(
        ast::ASTContext(*instance->getParentScope(), ast::LookupLocation::max));
    for (const auto* connection : instance->getPortConnections()) {
        const auto* port = connection->port.as_if<ast::PortSymbol>();
        if (!port || port->direction != ast::ArgumentDirection::In)
            continue;
        const auto* expression = connection->getExpression();
        if (!expression || expression->bad())
            continue;
        if (const auto* internal = port->getInternalExpr()) {
            ast::ValuePath path(*internal, internalContext);
            if (!path.isFullyStatic() || path.rootSymbol() != &driver.getSymbol() ||
                internal->sourceRange != driver.getSourceRange())
                continue;
            if (auto overlap = intersectDriverBits(bits, path.lspBounds)) {
                appendDriverOperands(*expression,
                                     {overlap->first - path.lspBounds.first,
                                      overlap->second - path.lspBounds.first},
                                     externalContext, values);
            }
        }
        else if (port->internalSymbol == &driver.getSymbol()) {
            appendDriverOperands(*expression, bits, externalContext, values);
        }
    }
}

void appendOutputDrivers(const analysis::ValueDriver& driver, DriverBits bits, bool filterBits,
                         SmallVectorBase<DrivenValue>& values) {
    const auto* instance = driver.containingSymbol->as_if<ast::InstanceSymbol>();
    if (!instance || !instance->getParentScope())
        return;

    ast::EvalContext externalContext(
        ast::ASTContext(*instance->getParentScope(), ast::LookupLocation::max));
    ast::EvalContext internalContext(ast::ASTContext(instance->body, ast::LookupLocation::max));
    for (auto* connection : instance->getPortConnections()) {
        auto* expression = connection->getExpression();
        if (!expression)
            continue;
        if (auto* assignment = expression->as_if<ast::AssignmentExpression>())
            expression = &assignment->left();
        if (expression->sourceRange != driver.getSourceRange())
            continue;

        const auto addWholePort = [&](const ast::PortSymbol& port) {
            if (const auto* value = port.internalSymbol
                                        ? port.internalSymbol->as_if<ast::ValueSymbol>()
                                        : nullptr)
                values.push_back({value, std::nullopt});
        };
        if (auto* port = connection->port.as_if<ast::PortSymbol>()) {
            ast::ValuePath path(*expression, externalContext);
            if (!path.isFullyStatic() || path.rootSymbol() != &driver.getSymbol()) {
                if (!filterBits)
                    addWholePort(*port);
                continue;
            }
            const auto overlap = intersectDriverBits(bits, path.lspBounds);
            if (!overlap)
                continue;
            DriverBits portBits{overlap->first - path.lspBounds.first,
                                overlap->second - path.lspBounds.first};
            if (const auto* internal = port->getInternalExpr()) {
                appendDriverOperands(*internal, portBits, internalContext, values);
            }
            else if (const auto* value = port->internalSymbol
                                             ? port->internalSymbol->as_if<ast::ValueSymbol>()
                                             : nullptr) {
                const uint64_t width = value->getType().getBitWidth();
                if (width) {
                    if (portBits.first < width || value->getType().isSigned()) {
                        values.push_back({value, DriverBits{std::min(portBits.first, width - 1),
                                                            std::min(portBits.second, width - 1)}});
                    }
                }
                else if (!filterBits) {
                    addWholePort(*port);
                }
            }
        }
        else if (!filterBits) {
            if (auto* multiPort = connection->port.as_if<ast::MultiPortSymbol>()) {
                for (auto* port : multiPort->ports)
                    addWholePort(*port);
            }
        }
    }
}

void renderDrivers(markup::Document& doc, const ast::Symbol& symbol, ShallowAnalysis& analysis,
                   const SourceManager& sourceManager, const Config::HoverConfig& hovers,
                   bool renderInputPortDriver, bool followPortDriver) {
    // Constants cannot have drivers. Asking the analysis manager here would
    // bind the private hover model before the full-design diagnostic pass.
    if (!ast::ValueSymbol::isKind(symbol.kind) || symbol.kind == ast::SymbolKind::EnumValue ||
        symbol.kind == ast::SymbolKind::Parameter || symbol.kind == ast::SymbolKind::Specparam)
        return;

    std::vector<DriverGroup> groups;
    SmallVector<DrivenValue, 4> values;
    values.push_back({&symbol.as<ast::ValueSymbol>(), std::nullopt});
    for (size_t i = 0; i < values.size(); ++i) {
        const auto [value, bits] = values[i];
        const auto priorEnd = values.begin() + i;
        if (std::find(values.begin(), priorEnd, values[i]) != priorEnd)
            continue;
        for (const auto* driver : analysis.getDrivers(*value)) {
            if (!driver || (driver->isInputPort() && !renderInputPortDriver && i == 0))
                continue;
            const auto overlap = bits ? intersectDriverBits(*bits, driver->getBounds())
                                      : std::optional(driver->getBounds());
            if (!overlap)
                continue;

            if (driver->isInputPort()) {
                appendInputDrivers(*driver, *overlap, values);
                // Only show the requested input boundary; forwarding inputs
                // along the chain do not add an assignment to the hover.
                if (i > 0)
                    continue;
            }
            else if ((followPortDriver || i > 0) &&
                     driver->flags.has(analysis::DriverFlags::OutputPort)) {
                appendOutputDrivers(*driver, *overlap, bits.has_value(), values);
            }

            const ast::Symbol* containingSymbol = driver->containingSymbol;
            const auto* containingSyntax = containingSymbol->getSyntax();
            auto groupIt = std::ranges::find_if(groups, [&](const auto& group) {
                return group.containingSymbol == containingSymbol ||
                       (containingSyntax &&
                        group.containingSymbol->getSyntax() == containingSyntax);
            });
            if (groupIt == groups.end()) {
                groups.push_back({.containingSymbol = containingSymbol});
                groupIt = std::prev(groups.end());
            }

            auto& group = *groupIt;
            group.drivers.push_back(driver);
            if (const auto* node = getDriverDisplayNode(*driver)) {
                auto target = DefinitionInfo::SyntaxTarget::fromNode(node, node->getFirstToken(),
                                                                     sourceManager);
                if (std::ranges::find(group.displayTargets, target) == group.displayTargets.end())
                    group.displayTargets.push_back(std::move(target));
            }
        }
    }

    for (const auto& group : groups) {
        markup::Paragraph paragraph;
        paragraph.appendText(getDriverGroupHeader(group));

        auto location = group.containingSymbol->location;
        if (!group.displayTargets.empty()) {
            const auto& target = group.displayTargets.front();
            location = target.macroUsageRange == SourceRange::NoLocation
                           ? target.nameToken.location()
                           : target.macroUsageRange.start();
        }
        appendSourceLink(paragraph, location, sourceManager);
        if (group.displayTargets.empty()) {
            doc.addParagraph(std::move(paragraph));
            continue;
        }

        for (const auto& target : group.displayTargets) {
            target.renderCode(paragraph, sourceManager, true, hovers.macroView.value());
            doc.addParagraph(std::move(paragraph));
            paragraph = {};
        }
    }
}

void renderSymbolValue(markup::Paragraph& infoPg, const ast::Symbol& symbol,
                       const SourceManager& sourceManager) {
    auto appendTypeParameterValue = [&](const ast::Type& type) {
        if (!type.isError()) {
            infoPg.appendText("Value: ");
            if (!appendSourceLink(infoPg, type.location, sourceManager,
                                  getTypeString(type, TypeStringMode::Friendly))) {
                infoPg.appendText(getTypeString(type, TypeStringMode::FriendlyMarkdownQuoted));
            }
            infoPg.newLine();
        }
    };

    const auto* typeParam = symbol.as_if<ast::TypeParameterSymbol>();
    if (typeParam) {
        appendTypeParameterValue(typeParam->targetType.getType());
    }
    else if (auto* typeAlias = symbol.as_if<ast::TypeAliasType>()) {
        if (auto* targetType = getTypeParameterTargetType(*typeAlias))
            appendTypeParameterValue(*targetType);
    }

    // Values for elab-known values like parameters, type aliases, and enum values
    if (ast::ParameterSymbol::isKind(symbol.kind)) {
        auto& param = symbol.as<ast::ParameterSymbol>();
        const auto& value = param.getValue();
        if (!value.bad()) {
            infoPg.appendText("Value: ").appendCode(formatConstantValue(value)).newLine();
        }
    }
    else if (typeParam || ast::Type::isKind(symbol.kind)) {
        auto& type = typeParam ? typeParam->getTypeAlias() : symbol.as<ast::Type>();
        if (!unwrapErrorType(type).isError()) {
            infoPg.appendText(type.isError() ? "Declared Type: " : "Resolved Type: ");
            if (!appendSourceLink(infoPg, type.location, sourceManager,
                                  getTypeString(type, TypeStringMode::Friendly)))
                infoPg.appendText(getTypeString(type, TypeStringMode::FriendlyMarkdownQuoted));
            infoPg.newLine();
            if (type.isError()) {
                renderIncompleteSubtypes(infoPg, type, sourceManager);
            }
            else if (type.getBitWidth() > 0) {
                infoPg.appendText("Resolved Width: ")
                    .appendCode(fmt::format("{}", type.getBitWidth()))
                    .newLine();
            }
        }
    }
    else if (ast::EnumValueSymbol::isKind(symbol.kind)) {
        auto& enumVal = symbol.as<ast::EnumValueSymbol>();
        const auto& value = enumVal.getValue();
        if (!value.bad()) {
            infoPg.appendText("Value: ").appendCode(formatConstantValue(value)).newLine();
        }
    }
}

void renderSymbolHeader(markup::Paragraph& infoPg, const ast::Symbol& symbol,
                        const SourceManager& sm, std::string_view kindOverride = {}) {
    // <Kind/Type> <Name> in <Scope>
    auto* parent = symbol.getParentScope();
    if (auto* method = symbol.as_if<ast::SubroutineSymbol>();
        method && !method->getSyntax() && method->flags.has(ast::MethodFlags::BuiltIn)) {
        kindOverride = parent && parent->asSymbol().kind == ast::SymbolKind::Package
                           ? "Built-in function"
                           : "Built-in method";
    }
    renderSymbolHeaderName(infoPg, symbol, kindOverride);

    if (!parent) {
        infoPg.newLine();
        return;
    }
    auto& parentSym = parent->asSymbol();
    auto lexicalPath = bodyQueryLexicalPath(parentSym, sm);
    for (const auto* scope = parent; scope; scope = scope->asSymbol().getParentScope()) {
        const auto& owner = scope->asSymbol();
        if (owner.kind == ast::SymbolKind::CovergroupType) {
            // Embedded covergroup types are anonymous; reinsert the property's declared name
            // before any named coverpoint or cross in the lexical path.
            const auto* declaration = owner.getSyntax();
            const auto* group = declaration ? declaration->as_if<syntax::CovergroupDeclarationSyntax>()
                                            : nullptr;
            if (owner.name.empty() && group && !group->name.valueText().empty()) {
                const auto prefix = bodyQueryLexicalPath(owner, sm);
                if (lexicalPath.starts_with(prefix)) {
                    lexicalPath.insert(prefix.size(), group->name.valueText());
                    if (!prefix.empty())
                        lexicalPath.insert(prefix.size(), "::");
                }
            }
            break;
        }
        if (owner.kind != ast::SymbolKind::CovergroupBody &&
            owner.kind != ast::SymbolKind::Coverpoint && owner.kind != ast::SymbolKind::CoverCross &&
            owner.kind != ast::SymbolKind::CoverCrossBody &&
            owner.kind != ast::SymbolKind::UnpackedStructType)
            break;
    }
    if (parentSym.isType()) {
        const auto& type = parentSym.as<ast::Type>();
        auto scope = type.getParentScope();
        if (auto view = scope ? scope->getCompilation().getInstanceBodyTypePresentation(type)
                              : nullptr) {
            lexicalPath = view->scope;
            if (!view->name.empty())
                lexicalPath += view->name;
            else if (lexicalPath.ends_with("::"))
                lexicalPath.resize(lexicalPath.size() - 2);
            else if (lexicalPath.ends_with('.'))
                lexicalPath.pop_back();
        }
    }

    // The typedef name needs to be appended; it's not attached to the type
    auto parentSyntax = parentSym.getSyntax();
    if (parentSyntax && parentSyntax->parent &&
        parentSyntax->parent->kind == syntax::SyntaxKind::TypedefDeclaration &&
        parentSym.kind != ast::SymbolKind::EnumType) {
        lexicalPath += "::";
        lexicalPath +=
            parentSyntax->parent->as<syntax::TypedefDeclarationSyntax>().name.valueText();
    }

    if (!lexicalPath.empty())
        infoPg.appendText(" in ").appendCode(lexicalPath);
    infoPg.newLine();
}

const ast::Symbol& getDriverSymbol(const DefinitionInfo::SymbolTarget& target) {
    if (auto* modportPort = target.symbol->as_if<ast::ModportPortSymbol>()) {
        if (modportPort->internalSymbol)
            return *modportPort->internalSymbol;
    }
    return *target.symbol;
}

std::string formatFormal(const ast::FormalArgumentSymbol& argument) {
    auto direction = portString(argument.direction);
    if (argument.direction == ast::ArgumentDirection::Ref) {
        if (argument.flags.has(ast::VariableFlags::Const))
            direction.insert(0, "const ");
        if (argument.flags.has(ast::VariableFlags::RefStatic))
            direction += " static";
    }
    const auto* element = &argument.getType();
    std::string packed, unpacked;
    bool hasOpenDimension = false;
    for (;;) {
        if (const auto* open = element->as_if<ast::DPIOpenArrayType>()) {
            hasOpenDimension = true;
            (open->isPacked ? packed : unpacked) += "[]";
            element = &open->elementType;
        }
        else if (const auto* array = element->as_if<ast::FixedSizeUnpackedArrayType>()) {
            unpacked += fmt::format("[{}:{}]", array->range.left, array->range.right);
            element = &array->elementType;
        }
        else if (const auto* array = element->as_if<ast::PackedArrayType>()) {
            packed += fmt::format("[{}:{}]", array->range.left, array->range.right);
            element = &array->elementType;
        }
        else {
            break;
        }
    }
    auto result = hasOpenDimension
                      ? fmt::format("{} {}{} {}{}", direction, getTypeString(*element), packed,
                                    argument.name, unpacked)
                      : fmt::format("{} {} {}", direction, getTypeString(argument.getType()),
                                    argument.name);
    if (const auto* value = argument.getDefaultValue()) {
        if (value->getConstant())
            result += " = " + value->getConstant()->toString();
        else if (const auto* literal = value->as_if<ast::IntegerLiteral>())
            result += " = " + literal->getValue().toString();
        else if (value->syntax)
            result += " = " + value->syntax->toString();
    }
    return result;
}

lsp::SignatureInformation formatSignature(std::string label,
                                           const ShallowAnalysis::CallFormals& arguments) {
    lsp::SignatureInformation result;
    result.label = std::move(label);
    result.label += "(";
    result.parameters.emplace();
    for (size_t i = 0; i < arguments.size(); i++) {
        if (!result.parameters->empty())
            result.label += ", ";
        const auto* argument = arguments[i];
        auto formal = argument->kind == ast::SymbolKind::AssertionPort
                          ? formatAssertionFormal(argument->as<ast::AssertionPortSymbol>())
                          : formatFormal(argument->as<ast::FormalArgumentSymbol>());
        result.label += formal;
        result.parameters->push_back({.label = std::move(formal)});
    }
    result.label += ")";
    return result;
}

lsp::SignatureInformation formatSubroutine(const ast::SubroutineSymbol& method) {
    std::string label = subroutineString(method.subroutineKind);
    if (method.subroutineKind == ast::SubroutineKind::Function &&
        !method.flags.has(ast::MethodFlags::Constructor)) {
        label += " " + getTypeString(method.getReturnType());
    }
    label += fmt::format(" {}", method.name);
    return formatSignature(std::move(label), method.getArguments());
}

lsp::SignatureInformation formatProduction(const ast::RandSeqProductionSymbol& production) {
    auto name = escapeIdentifier(production.name).value_or(std::string(production.name));
    return formatSignature(fmt::format("{} {}", getTypeString(production.getReturnType()), name),
                           production.arguments);
}

void renderSymbolSyntaxes(markup::Document& doc, const DefinitionInfo::SymbolTarget& target,
                          const SourceManager& sm, const Config::HoverConfig& hovers) {
    appendSyntaxTargets(doc, target.syntaxes, sm, hovers);
    if (!target.syntaxes.empty())
        return;
    if (const auto* group = target.symbol->as_if<ast::CovergroupType>()) {
        doc.addParagraph().appendCodeBlock(
            formatSignature("function new", group->getArguments()).label);
        return;
    }
    if (const auto* production = target.symbol->as_if<ast::RandSeqProductionSymbol>()) {
        doc.addParagraph().appendCodeBlock(formatProduction(*production).label);
        return;
    }
    const auto* method = target.symbol->as_if<ast::SubroutineSymbol>();
    if (!method)
        return;

    if (const auto* info = getRandomizeDoc(*method)) {
        doc.addParagraph().appendCodeBlock(info->signature);
        doc.addParagraph().appendText(info->description);
        return;
    }

    doc.addParagraph().appendCodeBlock(formatSubroutine(*method).label);
}

struct RenderedSymbolHover {
    markup::Paragraph header;
    markup::Paragraph type;
    markup::Paragraph generatedSignals;
    markup::Paragraph value;
    markup::Document syntaxes;
    markup::Document drivers;

    void appendTo(markup::Document& doc) {
        header.append(std::move(type));
        header.append(std::move(generatedSignals));
        header.append(std::move(value));
        doc.addParagraph(std::move(header));
        doc.append(std::move(syntaxes));
        doc.append(std::move(drivers));
    }
};

RenderedSymbolHover renderSymbolHover(const DefinitionInfo::SymbolTarget& target,
                                      std::string_view label, const SourceManager& sm,
                                      const Config::HoverConfig& hovers,
                                      bool followPortDriver = true) {
    RenderedSymbolHover result;
    if (!label.empty())
        result.header.appendBold(label);
    const auto kind = target.symbol->kind;
    const bool stdClass = target.syntaxes.empty() &&
                          (kind == ast::SymbolKind::GenericClassDef ||
                           kind == ast::SymbolKind::ClassType);
    renderSymbolHeader(result.header, *target.symbol, sm, stdClass ? "Built-in class" : "");

    // Show design info for iface ports
    if (auto* ifacePort = target.renderInterfaceConnection
                              ? target.symbol->as_if<ast::InterfacePortSymbol>()
                              : nullptr) {
        if (auto* activeConnection = target.analysis->getActiveInterfaceConnection(*ifacePort);
            activeConnection && !activeConnection->sourcePath.empty()) {
            auto* connection = activeConnection->sourcePath.back();
            if (sm.getFullyOriginalLoc(connection->location) !=
                sm.getFullyOriginalLoc(ifacePort->location)) {
                result.header.appendText("Connected to ");
                if (!appendSourceLink(result.header, connection->location, sm,
                                      connection->getHierarchicalPath())) {
                    result.header.appendCode(connection->getHierarchicalPath());
                }
                result.header.newLine();
            }
        }
    }

    renderSymbolType(result.type, *target.symbol, sm);
    if (target.generatedSignalCount > 1) {
        result.generatedSignals.appendText("Generated signals: ")
            .appendCode(fmt::format("{}", target.generatedSignalCount))
            .newLine();
    }
    renderSymbolValue(result.value, *target.symbol, sm);
    renderSymbolSyntaxes(result.syntaxes, target, sm, hovers);
    if (!target.syntaxes.empty() && target.symbol->kind != ast::SymbolKind::Iterator) {
        renderDrivers(result.drivers, getDriverSymbol(target), *target.analysis, sm, hovers,
                      target.renderInputPortDriver, followPortDriver);
    }
    return result;
}

void deduplicatePortHoverParts(const RenderedSymbolHover& outer, RenderedSymbolHover& inner) {
    if (inner.type == outer.type)
        inner.type = {};
    if (inner.value == outer.value)
        inner.value = {};
    if (inner.drivers == outer.drivers)
        inner.drivers = {};
}

std::optional<lsp::MarkupContent> renderElaboratedParameterSummary(
    const std::vector<DefinitionInfo::Target>& targets, const SourceManager& sm,
    const Config::HoverConfig& hovers) {
    if (targets.size() < 2)
        return {};

    std::vector<const DefinitionInfo::SymbolTarget*> parameters;
    std::vector<const ConstantValue*> values;
    const ConstantValue* minValue = nullptr;
    const ConstantValue* maxValue = nullptr;
    const DefinitionInfo::SymbolTarget* genvar = nullptr;
    bool isGenvar = false;
    SourceLocation declarationLocation;
    const ast::Type* parameterType = nullptr;
    for (const auto& target : targets) {
        auto* symbolTarget = std::get_if<DefinitionInfo::SymbolTarget>(&target);
        if (!symbolTarget)
            return {};

        if (symbolTarget->symbol->kind == ast::SymbolKind::Genvar) {
            if (genvar || !parameters.empty())
                return {};
            genvar = symbolTarget;
            isGenvar = true;
            continue;
        }

        auto* parameter = symbolTarget->symbol->as_if<ast::ParameterSymbol>();
        if (!parameter)
            return {};

        auto originalLocation = sm.getFullyOriginalLoc(parameter->location);
        if (parameters.empty()) {
            declarationLocation = originalLocation;
            parameterType = &parameter->getType();
            isGenvar = isGenvar || parameter->isFromGenvar();
        }
        else if (originalLocation != declarationLocation || parameter->isFromGenvar() != isGenvar ||
                 !parameter->getType().isMatching(*parameterType)) {
            return {};
        }

        const auto& value = parameter->getValue();
        if (!value.isInteger() || value.hasUnknown())
            return {};

        if (!minValue || value < *minValue)
            minValue = &value;
        if (!maxValue || value > *maxValue)
            maxValue = &value;
        if (std::ranges::none_of(values, [&](const auto* existing) { return *existing == value; }))
            values.push_back(&value);
        parameters.push_back(symbolTarget);
    }

    if (parameters.empty() || (values.size() < 2 && !genvar))
        return {};

    auto sortedValues = values;
    std::ranges::sort(sortedValues,
                      [](const auto* left, const auto* right) { return *left < *right; });
    bool isContiguous = true;
    for (size_t i = 1; i < sortedValues.size(); i++) {
        auto expected = sortedValues[i - 1]->integer();
        if (++expected != sortedValues[i]->integer()) {
            isContiguous = false;
            break;
        }
    }

    markup::Document doc;
    auto& header = doc.addParagraph();
    // TODO: when we have focused instances, gen loops will also have focused scopes
    // in which we will both render the genvar (showing all values) and the internal parameter
    // symbol
    auto kindOverride = !genvar && isGenvar ? "Genvar" : "";
    renderSymbolHeader(header, genvar ? *genvar->symbol : *parameters.front()->symbol, sm,
                       kindOverride);
    renderSymbolType(header, *parameters.front()->symbol, sm);
    if (values.size() == 1) {
        header.appendText("Value: ").appendCode(formatConstantValue(*values.front()));
    }
    else if (isContiguous) {
        header.appendText("Value range: ")
            .appendCode(formatConstantValue(*minValue))
            .appendText(" through ")
            .appendCode(formatConstantValue(*maxValue));
    }
    else {
        header.appendText("Values: ");
        for (size_t i = 0; i < values.size(); i++) {
            if (i)
                header.appendText(", ");
            header.appendCode(formatConstantValue(*values[i]));
        }
    }
    header.newLine();

    std::vector<DefinitionInfo::SyntaxTarget> syntaxes;
    for (const auto* target : parameters) {
        syntaxes.insert(syntaxes.end(), target->syntaxes.begin(), target->syntaxes.end());
    }
    if (syntaxes.empty() && genvar)
        appendSyntaxTargets(doc, genvar->syntaxes, sm, hovers);
    else
        appendSyntaxTargets(doc, syntaxes, sm, hovers);
    return doc.build();
}

std::optional<lsp::MarkupContent> renderElaboratedParameterValues(
    const std::vector<DefinitionInfo::Target>& targets, const SourceManager& sm,
    const Config::HoverConfig& hovers) {
    if (targets.size() < 2)
        return {};

    std::vector<const DefinitionInfo::SymbolTarget*> parameterTargets;
    for (const auto& target : targets) {
        auto* symbolTarget = std::get_if<DefinitionInfo::SymbolTarget>(&target);
        if (!symbolTarget || !symbolTarget->symbol->as_if<ast::ParameterSymbol>())
            return {};
        if (!parameterTargets.empty() &&
            symbolTarget->syntaxes != parameterTargets.front()->syntaxes) {
            return {};
        }
        parameterTargets.push_back(symbolTarget);
    }

    markup::Document result;
    markup::Paragraph sharedType;
    renderSymbolType(sharedType, *parameterTargets.front()->symbol, sm);
    std::vector<const ConstantValue*> renderedValues;
    for (auto* target : parameterTargets) {
        const auto& value = target->symbol->as<ast::ParameterSymbol>().getValue();
        if (value.bad())
            return {};
        if (std::ranges::any_of(renderedValues,
                                [&](auto* rendered) { return *rendered == value; })) {
            continue;
        }

        auto hover = renderSymbolHover(*target, {}, sm, hovers);
        if (!renderedValues.empty() && hover.type == sharedType)
            hover.type = {};
        hover.appendTo(result);
        renderedValues.push_back(&value);
    }
    return result.build();
}

void renderMacroHeader(markup::Paragraph& infoPg, const DefinitionInfo::MacroTarget& macro,
                       const SourceManager& sm, BufferID docBuffer) {
    // <Kind> <Name>
    // From <File>
    if (auto* macroSyntax = macro.syntaxTarget()) {
        auto macroBuf = macroSyntax->nameToken.location().buffer();
        infoPg.appendText(toString(macroSyntax->node->kind));
        infoPg.appendText(" ").appendText(macroSyntax->nameToken.valueText()).newLine();
        if (macroBuf != docBuffer && sm.isLatestData(macroBuf)) {
            const auto& path = sm.getFullPath(macroBuf);
            auto pathStr = path.filename().string();
            if (!pathStr.empty() && pathStr[0] != '<')
                infoPg.appendText("From ").appendCode(pathStr).newLine();
        }
    }
    else if (auto* define = macro.commandLineDefine()) {
        infoPg.appendText("DefineDirective ");
        infoPg.appendText(define->nameToken.valueText()).newLine();
        if (!define->defineSourceFile.empty()) {
            namespace fs = std::filesystem;
            auto srcPath = fs::path(define->defineSourceFile);
            auto rel = srcPath.lexically_relative(fs::current_path());
            auto display = (!rel.empty() && *rel.begin() != "..") ? rel.string() : srcPath.string();
            infoPg.appendText("From ").appendCode(display).newLine();
        }
        else {
            infoPg.appendText("Defined via command-line flags").newLine();
        }
    }
}

} // namespace

std::optional<lsp::SignatureHelp> DefinitionInfo::getSignatureHelp(
    size_t activeArgument, std::string_view namedArgument, bool closedEmpty) const {
    lsp::SignatureHelp result;
    const SystemTaskDoc* docs = nullptr;
    auto name = nameToken().valueText();
    if (auto* builtin = systemSubroutine()) {
        if (builtin->boundSignature)
            result.signatures.push_back(*builtin->boundSignature);
        else
            docs = builtin->doc;
    }
    else if (const auto* target = symbol()) {
        auto arguments = ShallowAnalysis::getCallableFormals(*target);
        if (const auto* method = target->as_if<ast::SubroutineSymbol>()) {
            name = method->name;
            docs = getRandomizeDoc(*method);
            if (!docs) {
                result.signatures.push_back(formatSubroutine(*method));
            }
        }
        else if (const auto* group = target->as_if<ast::CovergroupType>()) {
            const auto* symbolTarget = std::get_if<SymbolTarget>(&primaryTarget());
            if (symbolTarget && symbolTarget->syntaxes.empty()) {
                arguments = ShallowAnalysis::CallFormals(group->getArguments());
                result.signatures.push_back(formatSignature("function new", *arguments));
            }
        }
        else if (const auto* production = target->as_if<ast::RandSeqProductionSymbol>()) {
            result.signatures.push_back(formatProduction(*production));
        }
        else if (arguments) {
            std::string_view keyword;
            switch (target->kind) {
                case ast::SymbolKind::Property: keyword = "property"; break;
                case ast::SymbolKind::Sequence: keyword = "sequence"; break;
                case ast::SymbolKind::LetDecl: keyword = "let"; break;
                default: break;
            }
            if (!keyword.empty()) {
                auto spelling = escapeIdentifier(target->name).value_or(std::string(target->name));
                result.signatures.push_back(formatSignature(fmt::format("{} {}", keyword, spelling),
                                                            *arguments));
            }
        }
        if (arguments && !namedArgument.empty())
            activeArgument = arguments->indexOf(namedArgument).value_or(activeArgument);
    }

    if (docs) {
        auto signatures = docs->signature;
        const auto iterator = docs == getSystemMethodDoc(parsing::KnownSystemName::Index,
                                                        ast::SymbolKind::Iterator);
        while (!signatures.empty()) {
            const auto end = signatures.find('\n');
            const auto label = signatures.substr(0, end);
            auto parameters = getSystemParameters(iterator ? "index" : name, label);
            lsp::SignatureInformation signature{.label = std::string(label),
                                                .parameters = std::vector<lsp::ParameterInformation>{}};
            if (iterator && name != "index") {
                auto escaped = escapeIdentifier(name);
                signature.label = getIteratorIndexSignature(escaped ? std::string_view(*escaped)
                                                                    : name);
            }
            if (!docs->description.empty())
                signature.documentation = std::string(docs->description);
            for (auto& param : parameters)
                signature.parameters->push_back({.label = std::move(param.label)});
            result.signatures.push_back(std::move(signature));
            if (end == std::string_view::npos)
                break;
            signatures.remove_prefix(end + 1);
        }
    }
    if (result.signatures.empty())
        return std::nullopt;
    auto activeSignature = std::ranges::find_if(result.signatures, [&](const auto& signature) {
        return closedEmpty ? signature.parameters->empty()
                           : signature.parameters->size() > activeArgument;
    });
    if (activeSignature == result.signatures.end())
        activeSignature = result.signatures.begin();
    result.activeSignature = lsp::uint(activeSignature - result.signatures.begin());
    const auto& parameters = *activeSignature->parameters;
    if (!parameters.empty())
        result.activeParameter = lsp::uint(std::min(activeArgument, parameters.size() - 1));
    return result;
}

DefinitionInfo::SyntaxTarget DefinitionInfo::SyntaxTarget::fromNode(
    const syntax::SyntaxNode* node, parsing::Token nameToken, const SourceManager& sourceManager) {
    auto macroUsageRange = SourceRange::NoLocation;
    if (sourceManager.isMacroLoc(nameToken.location())) {
        auto tokenRange = SourceRange(nameToken.location(),
                                      nameToken.location() + nameToken.rawText().length());
        auto expansionRange = sourceManager.getFullyExpandedRange(tokenRange);
        if (!sourceManager.getSourceText(expansionRange).empty())
            macroUsageRange = expansionRange;
    }
    return SyntaxTarget{node, std::move(nameToken), macroUsageRange};
}

void DefinitionInfo::SyntaxTarget::renderCode(markup::Paragraph& paragraph, const SourceManager& sm,
                                              bool rawDocComments,
                                              Config::HoverConfig::MacroView macroView) const {
    if (!paragraph.isEmpty())
        paragraph.newLine();
    const auto& displayNode = selectDisplayNode(*node);
    if (macroView == Config::HoverConfig::MacroView::source) {
        // Read the retained editor buffer, not disk and not formatted expanded tokens.
        auto range = macroUsageRange != SourceRange::NoLocation
                         ? macroUsageRange
                         : sm.getFullyExpandedRange(displayNode.sourceRange());
        auto source = sm.getSourceText(range);
        if (!source.empty()) {
            auto comments = rawDocComments ? formatDocComment(displayNode) : std::string{};
            paragraph.appendCodeBlock(comments + std::string(source));
            return;
        }
        paragraph.appendText("Source unavailable");
        return;
    }
    paragraph.appendCodeBlock(rawDocComments ? formatCodeWithLeadingComments(displayNode)
                                             : formatCode(displayNode));
    if (macroView == Config::HoverConfig::MacroView::both &&
        macroUsageRange != SourceRange::NoLocation) {
        paragraph.newLine()
            .appendText("Expanded from ")
            .newLine()
            .appendCodeBlock(sm.getSourceText(macroUsageRange));
    }
}

DefinitionInfo::MacroTarget::MacroTarget(Definition definition,
                                         const syntax::SyntaxNode& referenceSyntax,
                                         const ShallowAnalysis& analysis) :
    definition(std::move(definition)) {
    if (referenceSyntax.kind != syntax::SyntaxKind::MacroUsage)
        return;

    auto it = analysis.syntaxes.macroExpansions.find(&referenceSyntax);
    if (it != analysis.syntaxes.macroExpansions.end())
        macroExpansionText = it->second.getText();
    macroUsageText = analysis.getSourceManager().getSourceText(referenceSyntax.sourceRange());
}

markup::Document DefinitionInfo::SymbolTarget::getHover(const SourceManager& sm,
                                                        BufferID /*docBuffer*/,
                                                        const Config::HoverConfig& hovers) const {
    markup::Document doc;
    renderSymbolHover(*this, {}, sm, hovers).appendTo(doc);
    return doc;
}

markup::Document DefinitionInfo::PortConnectionTarget::getHover(
    const SourceManager& sm, BufferID /*docBuffer*/, const Config::HoverConfig& hovers) const {
    auto outerHover = renderSymbolHover(outer, "Outer", sm, hovers, false);
    auto innerHover = renderSymbolHover(inner, "Inner", sm, hovers);
    deduplicatePortHoverParts(outerHover, innerHover);

    markup::Document result;
    outerHover.appendTo(result);
    innerHover.appendTo(result);
    return result;
}

markup::Document DefinitionInfo::MacroTarget::getHover(const SourceManager& sm, BufferID docBuffer,
                                                       const Config::HoverConfig& hovers) const {
    markup::Document doc;
    renderMacroHeader(doc.addParagraph(), *this, sm, docBuffer);

    const auto* syntax = syntaxTarget();
    const auto mode = hovers.macroView.value();
    if (syntax && (mode != Config::HoverConfig::MacroView::expanded || macroUsageText.empty()))
        appendSyntaxTargets(doc, std::span<const SyntaxTarget>(syntax, 1), sm, hovers);
    if (mode == Config::HoverConfig::MacroView::source && !macroUsageText.empty())
        doc.addParagraph().appendText("Source").newLine().appendCodeBlock(macroUsageText);

    if (mode != Config::HoverConfig::MacroView::source && !macroExpansionText.empty()) {
        // Macro usage: show the expanded text at this call site
        doc.addParagraph()
            .appendText("Expands to ")
            .newLine()
            .appendText(svCodeBlockString(macroExpansionText));
    }

    return doc;
}

markup::Document DefinitionInfo::NestedMacroTarget::getHover(const SourceManager&, BufferID,
                                                             const Config::HoverConfig&) const {
    markup::Document doc;
    auto& header = doc.addParagraph();
    header.appendText("DefineDirective ").appendCode(reference.rawText().substr(1)).newLine();
    const auto label = fmt::format("{}:{}", definition.targetUri.getPath(),
                                   definition.targetSelectionRange.start.line + 1);
    header.appendText("From ").appendCode(label);
    if (!text.empty())
        doc.addParagraph().appendCodeBlock(text);
    return doc;
}

markup::Document DefinitionInfo::SystemSubroutineTarget::getHover(
    const SourceManager& /*sm*/, BufferID /*docBuffer*/,
    const Config::HoverConfig& /*hovers*/) const {
    markup::Document md;

    auto& head = md.addParagraph();
    switch (kind) {
        case Kind::Function: head.appendBold("System function"); break;
        case Kind::Task: head.appendBold("System task"); break;
        case Kind::TimingCheck: head.appendBold("System timing check"); break;
        case Kind::Method: head.appendBold("Built-in method"); break;
    }
    head.appendText(" ").appendCode(token.valueText());
    if (doc && !doc->ieeeSection.empty()) {
        head.appendText(" (IEEE 1800 §").appendText(doc->ieeeSection).appendText(")");
    }
    if (boundSignature) {
        md.addParagraph().appendCodeBlock(boundSignature->label);
    }
    else if (doc && token.valueText() != "index" &&
        doc == getSystemMethodDoc(parsing::KnownSystemName::Index, ast::SymbolKind::Iterator)) {
        auto escaped = escapeIdentifier(token.valueText());
        md.addParagraph().appendCodeBlock(getIteratorIndexSignature(escaped ? std::string_view(*escaped)
                                                                           : token.valueText()));
    }
    else if (doc) {
        md.addParagraph().appendCodeBlock(doc->signature);
    }
    if (doc && !doc->description.empty()) {
        md.addParagraph().appendText(doc->description);
    }
    return md;
}

std::vector<lsp::LocationLink> DefinitionInfo::SyntaxTarget::getDefinition(
    const SourceManager& sm) const {
    auto targetRange = (macroUsageRange != SourceRange::NoLocation) ? macroUsageRange
                                                                    : nameToken.range();
    auto path = sm.getFullPath(targetRange.start().buffer());
    auto lspRange = toRange(targetRange, sm);
    auto selectionRange = lspRange;
    if (macroUsageRange != SourceRange::NoLocation) {
        auto argument = ShallowAnalysis::editableMacroArgument(
            nameToken.location(), nameToken.valueText(), sm);
        if (argument && argument->start().buffer() == targetRange.start().buffer() &&
            targetRange.start() <= argument->start() && argument->end() <= targetRange.end()) {
            selectionRange = toRange(*argument, sm);
        }
    }

    return {lsp::LocationLink{
        .targetUri = URI::fromFile(path),
        .targetRange = lspRange,
        .targetSelectionRange = selectionRange,
    }};
}

markup::Document DefinitionInfo::LibraryTarget::getHover(
    const SourceManager& sm, BufferID, const Config::HoverConfig& hovers) const {
    markup::Document result;
    result.addParagraph().appendBold("Library").appendText(" ").appendCode(
        declaration.nameToken.valueText());
    declaration.renderCode(result.addParagraph(), sm, false, hovers.macroView.value());
    return result;
}

std::vector<lsp::LocationLink> DefinitionInfo::LibraryTarget::getDefinition(
    const SourceManager& sm) const {
    return declaration.getDefinition(sm);
}

markup::Document DefinitionInfo::MacroFormalTarget::getHover(
    const SourceManager& sm, BufferID, const Config::HoverConfig& hovers) const {
    markup::Document result;
    result.addParagraph().appendBold("Macro parameter").appendText(" ").appendCode(
        declaration.nameToken.valueText());
    declaration.renderCode(result.addParagraph(), sm, false, hovers.macroView.value());
    return result;
}

std::vector<lsp::LocationLink> DefinitionInfo::MacroFormalTarget::getDefinition(
    const SourceManager& sm) const {
    return declaration.getDefinition(sm);
}

std::vector<lsp::LocationLink> DefinitionInfo::SymbolTarget::getDefinition(
    const SourceManager& sm) const {
    std::vector<lsp::LocationLink> result;
    for (const auto& syntax : syntaxes) {
        for (auto& link : syntax.getDefinition(sm)) {
            auto duplicate = std::ranges::any_of(result, [&](const auto& existing) {
                return existing.targetUri == link.targetUri &&
                       existing.targetSelectionRange == link.targetSelectionRange;
            });
            if (!duplicate)
                result.push_back(std::move(link));
        }
    }
    return result;
}

std::vector<lsp::LocationLink> DefinitionInfo::PortConnectionTarget::getDefinition(
    const SourceManager& sm) const {
    auto result = outer.getDefinition(sm);
    for (auto& link : inner.getDefinition(sm)) {
        auto duplicate = std::ranges::any_of(result, [&](const auto& existing) {
            return existing.targetUri == link.targetUri &&
                   existing.targetSelectionRange == link.targetSelectionRange;
        });
        if (!duplicate)
            result.push_back(std::move(link));
    }
    return result;
}

std::vector<lsp::LocationLink> DefinitionInfo::MacroTarget::getDefinition(
    const SourceManager& sm) const {
    if (auto* define = commandLineDefine()) {
        if (define->definitionRange == SourceRange::NoLocation) {
            if (define->defineSourceFile.empty())
                return {};
            // Configuration strings and generated arguments can identify a file without
            // identifying a physical spelling of the macro name in that file.
            return {lsp::LocationLink{.targetUri = URI::fromFile(define->defineSourceFile),
                                      .targetRange = {},
                                      .targetSelectionRange = {}}};
        }

        auto location = toOriginalLocation(define->definitionRange, sm);
        return {lsp::LocationLink{
            .targetUri = std::move(location.uri),
            .targetRange = location.range,
            .targetSelectionRange = location.range,
        }};
    }

    if (auto* syntax = syntaxTarget())
        return syntax->getDefinition(sm);

    return {};
}

std::vector<lsp::LocationLink> DefinitionInfo::SystemSubroutineTarget::getDefinition(
    const SourceManager& sm) const {
    if (!declaration)
        return {};
    return SyntaxTarget::fromNode(nullptr, declaration, sm).getDefinition(sm);
}

markup::Document DefinitionInfo::IncludeTarget::getHover(const SourceManager& sm, BufferID docBuffer,
                                                         const Config::HoverConfig&) const {
    markup::Document md;
    const auto& path = sm.getFullPath(header);
    auto relative = path.lexically_relative(sm.getFullPath(docBuffer).parent_path());
    md.addParagraph().appendText("Included file ").appendCode(
        (relative.empty() ? path : relative).string());
    return md;
}

std::vector<lsp::LocationLink> DefinitionInfo::IncludeTarget::getDefinition(
    const SourceManager& sm) const {
    return {lsp::LocationLink{.targetUri = URI::fromFile(sm.getFullPath(header)),
                              .targetRange = {},
                              .targetSelectionRange = {}}};
}

lsp::MarkupContent DefinitionInfo::getHover(BufferID docBuffer,
                                            const Config::HoverConfig& hovers) const {
    const auto& sm = sourceManager.get();
    if (auto parameterSummary = renderElaboratedParameterSummary(targets, sm, hovers))
        return std::move(*parameterSummary);
    if (auto parameterValues = renderElaboratedParameterValues(targets, sm, hovers))
        return std::move(*parameterValues);

    std::vector<std::pair<SourceLocation, markup::Document>> renderedTargets;
    for (const auto& target : targets) {
        auto rendered = std::visit(
            [&](const auto& concreteTarget) {
                return std::pair{concreteTarget.nameToken().location(),
                                 concreteTarget.getHover(sm, docBuffer, hovers)};
            },
            target);
        auto duplicate = std::ranges::any_of(renderedTargets, [&](const auto& existing) {
            if (existing.second != rendered.second)
                return false;
            if (existing.first == rendered.first)
                return true;
            // Separate parses can refer to the same unchanged file declaration.
            // Preserve distinct macro expansion sites and distinct source versions.
            if (!existing.first || !rendered.first || sm.isMacroLoc(existing.first) ||
                sm.isMacroLoc(rendered.first))
                return false;
            return existing.first.offset() == rendered.first.offset() &&
                   sm.getFullPath(existing.first.buffer()) ==
                       sm.getFullPath(rendered.first.buffer()) &&
                   sm.getSourceText(existing.first.buffer()) ==
                       sm.getSourceText(rendered.first.buffer());
        });
        if (!duplicate)
            renderedTargets.push_back(std::move(rendered));
    }

    markup::Document result;
    for (auto& rendered : renderedTargets)
        result.append(std::move(rendered.second));
    return result.build();
}

std::vector<lsp::LocationLink> DefinitionInfo::getDefinitionLspLinks() const {
    const auto& sm = sourceManager.get();
    std::vector<lsp::LocationLink> result;
    for (const auto& target : targets) {
        auto links = std::visit([&](const auto& t) { return t.getDefinition(sm); }, target);
        for (auto& link : links) {
            auto duplicate = std::ranges::any_of(result, [&](const auto& existing) {
                return existing.targetUri == link.targetUri &&
                       existing.targetSelectionRange == link.targetSelectionRange;
            });
            if (!duplicate)
                result.push_back(std::move(link));
        }
    }
    return result;
}

std::vector<lsp::Location> DefinitionInfo::getDefinitionLspLocs() const {
    auto links = getDefinitionLspLinks();
    std::vector<lsp::Location> result;
    result.reserve(links.size());
    for (auto& link : links)
        result.emplace_back(std::move(link.targetUri), link.targetRange);
    return result;
}

} // namespace server
