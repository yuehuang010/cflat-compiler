#include "MainListener.h"
#include <llvm/Support/SaveAndRestore.h>

int operatorlevel::Rank(size_t ruleIndex)
{
    switch (ruleIndex)
    {
    case CFlatParser::RuleCastExpression: return 1;
    case CFlatParser::RuleMultiplicativeExpression: return 2;
    case CFlatParser::RuleAdditiveExpression: return 3;
    case CFlatParser::RuleShiftExpression: return 4;
    case CFlatParser::RuleSpaceshipExpression: return 5;
    case CFlatParser::RuleRelationalExpression: return 6;
    case CFlatParser::RuleTypeCheckExpression: return 7;
    case CFlatParser::RuleEqualityExpression: return 8;
    case CFlatParser::RuleAndExpression: return 9;
    case CFlatParser::RuleExclusiveOrExpression: return 10;
    case CFlatParser::RuleInclusiveOrExpression: return 11;
    case CFlatParser::RuleLogicalAndExpression: return 12;
    case CFlatParser::RuleLogicalOrExpression: return 13;
    default: return 0;
    }
}

bool operatorlevel::IsFunctionBody(const antlr4::ParserRuleContext* level)
{
    return level->getRuleIndex() == CFlatParser::RuleCompoundStatement && level->parent != nullptr
        && static_cast<const antlr4::RuleContext*>(level->parent)->getRuleIndex()
            == CFlatParser::RuleFunctionDefinition;
}

std::string GenericFunctionTemplateSignature(
        CFlatParser::FunctionDefinitionContext* function, LLVMBackend* compiler)
{
    if (function == nullptr || function->genericTypeParameters() == nullptr) return {};
    auto entries = function->genericTypeParameters()->typeParameterList()->typeParameterEntry();
    std::string signature = std::to_string(entries.size()) + "<";
    std::vector<std::string> parameterNames;
    parameterNames.reserve(entries.size());
    for (auto* entry : entries)
    {
        if (auto* value = entry->valueParameterDeclaration())
        {
            signature += "V;";
            parameterNames.push_back(value->Identifier()->getText());
        }
        else
        {
            signature += "T;";
            parameterNames.push_back(entry->typeSpecifier() != nullptr
                ? entry->typeSpecifier()->getText() : entry->getText());
        }
    }
    signature += ">";
    auto replaceTypeToken = [](std::string& shape, const std::string& from,
                               const std::string& to)
    {
        if (from.empty() || from == to) return;
        const auto isIdent = [](char c) { return (c >= 'a' && c <= 'z')
            || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
        size_t at = 0;
        while ((at = shape.find(from, at)) != std::string::npos)
        {
            const bool left = at == 0 || !isIdent(shape[at - 1]);
            const bool right = at + from.size() == shape.size()
                || !isIdent(shape[at + from.size()]);
            if (left && right)
            {
                shape.replace(at, from.size(), to);
                at += to.size();
            }
            else at += from.size();
        }
    };
    if (function->trailingConst() != nullptr) signature += "const;";
    if (auto* list = function->parameterTypeList(); list != nullptr && list->parameterList() != nullptr)
        for (auto* parameter : list->parameterList()->parameterDeclaration())
        {
            auto* specs = parameter->declarationSpecifiers();
            std::string shape = specs != nullptr ? specs->getText() : std::string{};
            if (compiler != nullptr && specs != nullptr)
            {
                std::function<void(antlr4::tree::ParseTree*)> resolveAliases =
                    [&](antlr4::tree::ParseTree* node)
                {
                    if (auto* generic = RuleAs<CFlatParser::GenericIdentifierContext>(node);
                        generic != nullptr && generic->Identifier() != nullptr)
                    {
                        const std::string name = generic->Identifier()->getText();
                        if (std::find(parameterNames.begin(), parameterNames.end(), name)
                            == parameterNames.end())
                            replaceTypeToken(shape, name, CanonicalPrimitiveTypeName(
                                compiler->ResolveTypeAlias(name)));
                    }
                    else if (auto* qualified =
                        RuleAs<CFlatParser::QualifiedGenericIdentifierContext>(node);
                        qualified != nullptr)
                    {
                        const std::string name = qualified->getText();
                        replaceTypeToken(shape, name, CanonicalPrimitiveTypeName(
                            compiler->ResolveTypeAlias(name)));
                    }
                    else if (auto* type = RuleAs<CFlatParser::TypeSpecifierContext>(node);
                        type != nullptr && type->genericIdentifier() == nullptr
                            && type->qualifiedGenericIdentifier() == nullptr
                            && type->tupleTypeSpecifier() == nullptr
                            && type->functionPointerSpecifier() == nullptr)
                    {
                        const std::string name = type->getText();
                        replaceTypeToken(shape, name, CanonicalPrimitiveTypeName(
                            compiler->ResolveTypeAlias(name)));
                    }
                    for (auto* child : node->children) resolveAliases(child);
                };
                resolveAliases(specs);
            }
            if (specs != nullptr)
                for (auto* spec : specs->declarationSpecifier())
                    if (spec->arrayTypeSuffix() != nullptr
                        && spec->arrayTypeSuffix()->getText() == "[]")
                    {
                        const size_t array = shape.rfind("[]");
                        if (array != std::string::npos) shape.replace(array, 2, "*");
                    }
            for (size_t i = 0; i < parameterNames.size(); ++i)
            {
                const auto& name = parameterNames[i];
                size_t at = 0;
                while ((at = shape.find(name, at)) != std::string::npos)
                {
                    const auto isIdent = [](char c) { return (c >= 'a' && c <= 'z')
                        || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
                    const bool left = at == 0 || !isIdent(shape[at - 1]);
                    const bool right = at + name.size() == shape.size()
                        || !isIdent(shape[at + name.size()]);
                    if (left && right)
                    {
                        shape.replace(at, name.size(), "#" + std::to_string(i));
                        at += 2;
                    }
                    else at += name.size();
                }
            }
            signature += shape + ",";
        }
    return signature;
}

std::string FlexibleArrayMemberLengthError(const LLVMBackend::TypeAndValue& type)
{
    if (!type.IsFlexibleArrayMember) return {};
    const std::string member = type.VariableName.empty() ? "<unknown>" : type.VariableName;
    if (type.IsIncompleteArrayGlobal)
        return std::format("array '{}' of unknown size has no known length", member);
    return std::format("flexible array member '{}' has no known length", member);
}
std::vector<antlr4::ParserRuleContext*> DirectOperandPostfixes(antlr4::tree::ParseTree* node)
{
    std::vector<antlr4::ParserRuleContext*> layers;
    while (node != nullptr)
    {
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
        {
            layers.push_back(postfix);
            auto* primary = postfix->primaryExpression();
            if (postfix->children.size() == 1 && primary != nullptr && primary->children.size() == 3
                && primary->expression() != nullptr && primary->children[0]->getText() == "(")
            {
                node = primary->expression();
                continue;
            }
            return layers;
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
        {
            node = unary->postfixExpression();
            continue;
        }
        if (node->children.size() != 1) return layers;
        node = node->children[0];
    }
    return layers;
}
// `( expression )` as a whole postfix: parentheses keep the value of a flagged `*&X` / `&X` operand.
bool IsParenthesizedPostfix(CFlatParser::PostfixExpressionContext* postfix)
{
    auto* primary = postfix->primaryExpression();
    return postfix->children.size() == 1 && primary != nullptr && primary->children.size() == 3
        && primary->expression() != nullptr && primary->children[0]->getText() == "(";
}

// True when `node` is the whole operand of a prefix '*', reached through single-child rules and parentheses.
bool IsWholeDerefOperand(antlr4::tree::ParseTree* node)
{
    for (auto* p = node->parent; p != nullptr; p = p->parent)
    {
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(p))
        {
            if (unary->unaryOperator() != nullptr) return unary->unaryOperator()->getText() == "*";
            continue;
        }
        const bool parenPrimary = RuleAs<CFlatParser::PrimaryExpressionContext>(p) != nullptr
            && p->children.size() == 3 && p->children[0]->getText() == "(";
        if (p->children.size() != 1 && !parenPrimary) return false;
    }
    return false;
}

// Operator of the unary expression that is the whole operand (through parentheses); empty when none.
std::string LeadingUnaryOperator(antlr4::tree::ParseTree* castNode)
{
    antlr4::tree::ParseTree* node = castNode;
    while (node != nullptr)
    {
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node))
        {
            node = cast->unaryExpression();
            continue;
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
        {
            if (unary->unaryOperator() != nullptr) return unary->unaryOperator()->getText();
            node = unary->postfixExpression();
            continue;
        }
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
        {
            auto* primary = postfix->primaryExpression();
            if (postfix->children.size() == 1 && primary != nullptr && primary->children.size() == 3
                && primary->expression() != nullptr && primary->children[0]->getText() == "(")
            {
                node = primary->expression();
                continue;
            }
            return {};
        }
        if (node->children.size() != 1) return {};
        node = node->children[0];
    }
    return {};
}
LLVM_ATTRIBUTE_NOINLINE CFlatParser::AssignmentExpressionContext* UnwrapInitializerParens(
    CFlatParser::AssignmentExpressionContext* assign)
{
    while (assign != nullptr)
    {
        antlr4::tree::ParseTree* node = assign;
        while (auto* rule = TreeAs<antlr4::ParserRuleContext>(node))
        {
            if (rule->children.size() != 1) break;
            node = rule->children[0];
        }
        auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
        if (primary == nullptr || primary->children.size() != 3 || primary->expression() == nullptr
            || primary->NameOf() != nullptr || primary->TypeOf() != nullptr)
            break;
        auto* inner = primary->expression()->assignmentExpression();
        if (inner == nullptr) break;
        assign = inner;
    }
    return assign;
}
CFlatParser::PostfixExpressionContext* SolePostfixExpressionShape(
    antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return nullptr;
    if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node)) return postfix;
    auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
    if (rule == nullptr) return nullptr;
    if (rule->children.size() == 1) return SolePostfixExpressionShape(rule->children[0]);
    if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(rule);
        primary != nullptr && primary->expression() != nullptr)
        return SolePostfixExpressionShape(primary->expression());
    return nullptr;
}
CFlatParser::BraceConstructionContext* SoleBraceConstruction(antlr4::tree::ParseTree* node)
{
    auto* postfix = SolePostfixExpressionShape(node);
    if (postfix == nullptr || postfix->children.size() != 1) return nullptr;
    auto* primary = postfix->primaryExpression();
    return primary != nullptr ? primary->braceConstruction() : nullptr;
}
std::optional<StringLiteralExpressionInfo> MainListener::StringLiteralExpressionValue(
    antlr4::tree::ParseTree* node)
{
    if (auto* assign = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
        node = UnwrapInitializerParens(assign);
    auto* postfix = SolePostfixExpressionShape(node);
    if (postfix == nullptr || postfix->children.size() != 1
        || postfix->primaryExpression() == nullptr) return std::nullopt;
    auto literals = postfix->primaryExpression()->StringLiteral();
    if (literals.empty()) return std::nullopt;
    StringLiteralExpressionInfo value;
    for (auto* literal : literals)
    {
        const std::string spelling = literal->getText();
        if (!IsRawStringTokenSpelling(spelling))
        {
            const size_t quote = spelling.find('"');
            const std::string prefix = quote == std::string::npos
                ? std::string() : spelling.substr(0, quote);
            if (prefix != "") value.IsNarrow = false;
            if (prefix != "" && prefix != "u8") value.IsNarrowOrUtf8 = false;
            value.HasExpressionSegment = value.HasExpressionSegment
                || HasInterpolationSegment(spelling);
        }
        std::string escapeError;
        value.Value += DecodeStringLiteralToken(spelling, /*foldBraces=*/true, escapeError);
        ReportEscapeError(literal, escapeError);
    }
    return value;
}
CFlatParser::ArgumentExpressionListContext* SoleDirectNamedCallArguments(
    antlr4::tree::ParseTree* node, const std::string& functionName)
{
    auto* postfix = SolePostfixExpressionShape(node);
    if (postfix == nullptr || postfix->children.size() != 4
        || postfix->primaryExpression() == nullptr
        || postfix->argumentExpressionList().size() != 1) return nullptr;
    auto* identifier = postfix->primaryExpression()->genericIdentifier();
    if (identifier == nullptr || identifier->genericTypeParameters() != nullptr
        || identifier->Identifier() == nullptr
        || identifier->Identifier()->getText() != functionName) return nullptr;
    return postfix->argumentExpressionList().front();
}
std::string EnumMemberSourceSpelling(antlr4::tree::ParseTree* node)
{
    while (node != nullptr)
    {
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
        {
            auto* primary = postfix->primaryExpression();
            size_t childCount = postfix->children.size();
            while (childCount > 1 && (postfix->children[childCount - 1]->getText() == "++"
                                      || postfix->children[childCount - 1]->getText() == "--"))
                --childCount;
            if (childCount == 1 && primary != nullptr && primary->expression() != nullptr)
            {
                node = primary->expression();
                continue;
            }
            std::string spelling;
            for (size_t i = 0; i < childCount; ++i) spelling += postfix->children[i]->getText();
            return spelling;
        }
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
            primary != nullptr && primary->expression() != nullptr)
        {
            node = primary->expression();
            continue;
        }
        auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
        if (rule == nullptr) return node->getText();
        if (rule->children.size() != 1) return {};
        node = rule->children[0];
    }
    return {};
}
std::string EnumMemberDiagnosticName(const LLVMBackend::NamedVariable& member,
                                            antlr4::tree::ParseTree* expression,
                                            const llvm::GlobalVariable* foundMember)
{
    std::string sourceName = EnumMemberSourceSpelling(expression);
    if (!sourceName.empty()) return sourceName;
    return foundMember != nullptr ? foundMember->getName().str() : member.TypeAndValue.VariableName;
}
antlr4::tree::TerminalNode* BareIdentifierInExpression(
    antlr4::tree::ParseTree* expression)
{
    auto* postfix = SolePostfixExpressionShape(expression);
    if (postfix == nullptr || postfix->children.size() != 1) return nullptr;
    auto* primary = postfix->primaryExpression();
    auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
    return generic != nullptr ? generic->Identifier() : nullptr;
}
antlr4::tree::TerminalNode* GenericFunctionValueIdentifier(
    antlr4::tree::ParseTree* expression, bool allowAddressOf)
{
    if (auto* identifier = TreeAs<antlr4::tree::TerminalNode>(expression))
    {
        auto bareArmIdentifier = [](antlr4::tree::ParseTree* arm)
            -> antlr4::tree::TerminalNode* {
            auto* postfix = SolePostfixExpressionShape(arm);
            if (postfix == nullptr || postfix->children.size() != 1) return nullptr;
            auto* primary = postfix->primaryExpression();
            auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
            return generic != nullptr && generic->genericTypeParameters() == nullptr
                ? generic->Identifier() : nullptr;
        };
        for (auto* ancestor = identifier->parent; ancestor != nullptr;
             ancestor = ancestor->parent)
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(ancestor))
            {
                if ((conditional->expression() != nullptr
                        && bareArmIdentifier(conditional->expression()) == identifier)
                    || (conditional->conditionalExpression() != nullptr
                        && bareArmIdentifier(conditional->conditionalExpression()) == identifier))
                    return identifier;
            }

        auto* node = identifier->parent;
        while (node != nullptr
            && RuleAs<CFlatParser::AssignmentExpressionContext>(node) == nullptr)
            node = node->parent;
        return node != nullptr && GenericFunctionValueIdentifier(node, allowAddressOf) == identifier
            ? identifier : nullptr;
    }

    auto bareIdentifier = [](antlr4::tree::ParseTree* node)
        -> antlr4::tree::TerminalNode* {
        auto* postfix = SolePostfixExpressionShape(node);
        if (postfix == nullptr || postfix->children.size() != 1) return nullptr;
        auto* primary = postfix->primaryExpression();
        auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
        return generic != nullptr && generic->genericTypeParameters() == nullptr
            ? generic->Identifier() : nullptr;
    };
    if (auto* identifier = bareIdentifier(expression))
        return identifier;

    auto* node = expression;
    while (node != nullptr)
    {
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
            cast != nullptr && cast->castTypeName() != nullptr && cast->castExpression() != nullptr
            && cast->castTypeName()->typeSpecifier().empty()
            && cast->castTypeName()->typeQualifier() == nullptr
            && cast->castTypeName()->abstractDeclarator() == nullptr)
        {
            node = cast->castExpression();
            continue;
        }
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
            primary != nullptr && primary->expression() != nullptr && primary->children.size() == 3)
        {
            node = primary->expression();
            continue;
        }
        auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
        if (rule != nullptr && rule->children.size() == 1)
        {
            node = rule->children[0];
            continue;
        }
        break;
    }

    if (auto* identifier = bareIdentifier(node))
        return identifier;
    auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
    if (!allowAddressOf || unary == nullptr || unary->unaryOperator() == nullptr
        || unary->unaryOperator()->And() == nullptr || unary->castExpression() == nullptr)
        return nullptr;
    return GenericFunctionValueIdentifier(unary->castExpression(), false);
}
size_t CountCallParens(antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return 0;
    size_t count = 0;
    if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
        count += postfix->LeftParen().size();
    else if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
             primary != nullptr && primary->LeftParen() != nullptr)
        ++count;
    for (auto* child : node->children) count += CountCallParens(child);
    return count;
}
bool FieldInitializerIsSingleCall(CFlatParser::AssignmentExpressionContext* expr)
{
    if (expr == nullptr) return true;
    // BRACEVAL: a sole `T{..}` value is one construction too; it builds in an armed slot.
    if (SoleBraceConstruction(expr) != nullptr) return true;
    antlr4::tree::ParseTree* node = UnwrapInitializerParens(expr);
    while (auto* rule = TreeAs<antlr4::ParserRuleContext>(node))
    {
        if (rule->children.size() != 1) break;
        node = rule->children[0];
    }
    auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
    if (postfix == nullptr || postfix->RightParen().empty()
        || postfix->children.back() != postfix->RightParen().back())
        return false;
    return postfix->LeftParen().size() == 1 && CountCallParens(postfix) == 1;
}
bool IsZeroLengthArrayMemberOperand(const LLVMBackend::TypeAndValue& type)
{
    return type.IsFlexibleArrayMember && type.IsZeroLengthArrayMember;
}
bool HasSoftDeclarationSpecifier(CFlatParser::DeclarationSpecifiersContext* specs,
                                        const std::string& name)
{
    if (specs == nullptr) return false;
    for (auto* child : specs->children)
    {
        auto* spec = RuleAs<CFlatParser::DeclarationSpecifierContext>(child);
        auto* type = spec != nullptr ? spec->typeSpecifier() : nullptr;
        if (type == nullptr) continue;
        // A rule's text begins with its first token's: spell the whole specifier only on a match.
        if (type->getStart() != nullptr && !std::string_view(name).starts_with(type->getStart()->getText()))
            continue;
        if (type->getText() == name) return true;
    }
    return false;
}
std::string ImportProgramAlias(CFlatParser::ImportDeclarationContext* imp)
{
    if (imp == nullptr || imp->As() == nullptr) return {};
    for (size_t i = 0; i + 1 < imp->children.size(); i++)
        if (imp->children[i] == imp->As())
            return imp->children[i + 1]->getText();
    return {};
}
std::string ImportNamespace(CFlatParser::ImportDeclarationContext* imp)
{
    if (imp == nullptr || imp->children.size() < 2) return {};
    std::string first = imp->children[1]->getText();
    // `cpp` selects C++ binding mode for the named file or import group, whatever its extension.
    if (first == "program" || first == "package" || first == "framework"
        || first == "cpp" || first == "package-vcpkg" || first == "package-nuget")
        return {};
    auto ids = imp->Identifier();
    return ids.empty() ? std::string{} : ids.front()->getText();
}
bool ImportClauseHasWord(antlr4::ParserRuleContext* clause, const char* word)
{
    return clause != nullptr && !clause->children.empty() && clause->children.front()->getText() == word;
}
std::string ValidateImportSoftKeywords(CFlatParser::ImportDeclarationContext* imp)
{
    std::string error;
    ForEachImportClause(imp, [&](antlr4::ParserRuleContext* clause) {
        if (!error.empty() || clause == nullptr || clause->children.empty()) return;
        std::string actual = clause->children.front()->getText();
        if (actual == "lib" || actual == "framework" || actual == "define"
            || actual == "cache" || actual == "from" || actual == "pri")
            return;
        error = std::format("unknown '{}' in import clause", actual);
    });
    return error;
}
std::string ValidateImportLeadingMarker(CFlatParser::ImportDeclarationContext* imp)
{
    if (imp == nullptr || imp->children.size() < 2) return "malformed import declaration";
    if (RuleAs<CFlatParser::ImportGroupContext>(imp->children[1]) != nullptr)
        return {};
    std::string first = imp->children[1]->getText();
    if (auto* literal = TreeAs<antlr4::tree::TerminalNode>(imp->children[1]);
        literal != nullptr && literal->getSymbol()->getType() == CFlatLexer::StringLiteral)
        return {};
    // `cpp` binds the named file as C++ - the marker, not the extension, selects the mode.
    if (first == "program" || first == "package" || first == "framework"
        || first == "cpp" || first == "package-vcpkg" || first == "package-nuget")
        return {};
    return std::format("unknown '{}' in import marker", first);
}
bool IsReturnBlockFunction(CFlatParser::FunctionDefinitionContext* func)
{
    auto* cs = func->compoundStatement();
    if (!cs) return false;
    auto* bil = cs->blockItemList();
    if (!bil) return false;
    auto items = bil->blockItem();
    if (items.size() != 1) return false;
    auto* stmt = items[0]->statement();
    if (!stmt) return false;
    auto* jump = stmt->jumpStatement();
    if (!jump) return false;
    return jump->Return() != nullptr && jump->compoundStatement() != nullptr;
}
// The block such a function inlines at its call sites.
CFlatParser::CompoundStatementContext* ReturnBlockBody(CFlatParser::FunctionDefinitionContext* func)
{
    return func->compoundStatement()->blockItemList()->blockItem()[0]
        ->statement()->jumpStatement()->compoundStatement();
}
std::string FixedArrayPointerTypeMessage(const std::string& typeName)
{
    return std::format(
        "pointer to fixed array '{}[N]*' is not a valid type; pass '{}*' (a fixed array decays to a pointer to its first element).",
        typeName, typeName);
}
std::string SimdPointerTypeMessage(const std::string& spelling, bool fixedArray)
{
    return std::format(
        "{} is not a valid type: a pointer to a simd vector is not supported. Pass the fixed "
        "array '{}[N]' by value, or use '{}.load(array, index)' / '{}.store(vector, array, "
        "index)' to move between memory and vectors.",
        fixedArray ? std::format("pointer to fixed array '{}[N]*'", spelling)
                   : std::format("'{}*'", spelling),
        spelling, spelling, spelling);
}
std::string JoinTypeSpecifierWords(const std::vector<std::string>& words)
{
    std::string spelling;
    for (const auto& word : words)
    {
        if (!spelling.empty()) spelling += " ";
        spelling += word;
    }
    return spelling;
}
bool HasPrimitiveTypeError(const PrimitiveTypeError& error)
{
    return error.kind != PrimitiveTypeErrorKind::None;
}
bool HasLongDoubleTypeArgument(const std::vector<std::string>& typeArgs)
{
    for (std::string arg : typeArgs)
    {
        while (!arg.empty() && (arg.back() == '*' || arg.back() == '[' || arg.back() == ']'))
            arg.pop_back();
        if (arg == "longdouble") return true;
    }
    return false;
}
std::string LocalizePrimitiveTypeError(const LLVMBackend* compiler,
                                              const PrimitiveTypeError& error)
{
    if (compiler == nullptr) return {};
    switch (error.kind)
    {
    case PrimitiveTypeErrorKind::ExpectedType:
        return compiler->LocalizeMessage("expected a type", {});
    case PrimitiveTypeErrorKind::InvalidSpelling:
        return compiler->LocalizeMessage("invalid type spelling '{}'", { error.spelling });
    case PrimitiveTypeErrorKind::InvalidSpellingSuggestion:
        return compiler->LocalizeMessage("invalid type spelling '{}': use '{}'",
            { error.spelling, error.suggestion });
    case PrimitiveTypeErrorKind::None:
        break;
    }
    return {};
}
bool CanonicalizePrimitiveTypeWords(const std::vector<std::string>& words,
                                           std::string& canonical, PrimitiveTypeError& error)
{
    static const std::unordered_map<std::string, std::string> aliases = {
        { "signed char", "i8" }, { "unsigned char", "u8" },
        { "short int", "short" }, { "signed short", "short" },
        { "signed short int", "short" }, { "unsigned short", "u16" },
        { "unsigned short int", "u16" }, { "signed", "int" },
        { "signed int", "int" }, { "unsigned", "u32" },
        { "unsigned int", "u32" }, { "long int", "long" },
        { "signed long", "long" }, { "signed long int", "long" },
        { "unsigned long", "ulong" }, { "unsigned long int", "ulong" },
        { "uint", "u32" }, { "longlong", "i64" }, { "ulonglong", "u64" },
        { "long long", "i64" }, { "long long int", "i64" },
        { "signed long long", "i64" }, { "signed long long int", "i64" },
        { "unsigned long long", "u64" }, { "unsigned long long int", "u64" },
        { "long double", "longdouble" },
        { "char8_t", "c8" }, { "char16_t", "c16" },
        { "char32_t", "c32" }, { "wchar_t", "wchar" },
    };
    if (words.empty())
    {
        error.kind = PrimitiveTypeErrorKind::ExpectedType;
        return false;
    }
    const std::string spelling = JoinTypeSpecifierWords(words);
    if (auto it = aliases.find(spelling); it != aliases.end())
    {
        canonical = it->second;
        return true;
    }
    if (words.size() == 1)
    {
        canonical = words[0];
        return true;
    }

    // A C sign modifier on a CFlat fixed-width word: name the word that has that signedness.
    static const std::unordered_map<std::string, std::string> signedWords = {
        { "i8", "i8" }, { "u8", "i8" }, { "i16", "i16" }, { "u16", "i16" },
        { "i32", "i32" }, { "u32", "i32" }, { "i64", "i64" }, { "u64", "i64" },
        { "i128", "i128" }, { "u128", "i128" },
    };
    static const std::unordered_map<std::string, std::string> unsignedWords = {
        { "i8", "u8" }, { "u8", "u8" }, { "i16", "u16" }, { "u16", "u16" },
        { "i32", "u32" }, { "u32", "u32" }, { "i64", "u64" }, { "u64", "u64" },
        { "i128", "u128" }, { "u128", "u128" },
    };
    if (words.size() == 2 && (words[0] == "signed" || words[0] == "unsigned"))
    {
        const auto& table = words[0] == "signed" ? signedWords : unsignedWords;
        if (auto it = table.find(words[1]); it != table.end())
        {
            error = { PrimitiveTypeErrorKind::InvalidSpellingSuggestion, spelling, it->second };
            return false;
        }
    }
    error = { PrimitiveTypeErrorKind::InvalidSpelling, spelling, {} };
    return false;
}
bool IsSoftKeywordTypeSpecifier(const std::string& text)
{
    return text == "move" || text == "adopt" || text == "alias" || text == "bond"
        || text == "unique" || text == "manifest" || text == "application"
        || text == "virtual" || text == "override";
}
std::vector<std::string> CollectDeclarationTypeSpecifierWords(
    const std::vector<CFlatParser::DeclarationSpecifierContext*>& declSpecs)
{
    std::vector<std::string> words;
    for (auto* declSpec : declSpecs)
    {
        auto* typeSpec = declSpec->typeSpecifier();
        if (typeSpec == nullptr) continue;
        const std::string rootSpelling = RootQualifiedTypeSpelling(typeSpec);
        const std::string text = rootSpelling.empty() ? typeSpec->getText() : rootSpelling;
        if (IsSoftKeywordTypeSpecifier(text)) continue;
        words.push_back(text);
    }
    return words;
}
CFlatParser::DeclarationSpecifierContext* MisplacedMultiWordTypeSuffix(
    const std::vector<CFlatParser::DeclarationSpecifierContext*>& declSpecs,
    std::string& suffixText)
{
    std::vector<CFlatParser::DeclarationSpecifierContext*> typeWordSpecs;
    for (auto* declSpec : declSpecs)
        if (declSpec->typeSpecifier() != nullptr
            && !IsSoftKeywordTypeSpecifier(declSpec->typeSpecifier()->getText()))
            typeWordSpecs.push_back(declSpec);
    for (size_t i = 0; i + 1 < typeWordSpecs.size(); ++i)
    {
        auto* declSpec = typeWordSpecs[i];
        std::string suffix;
        if (declSpec->Question() != nullptr) suffix += "?";
        if (declSpec->pointer() != nullptr) suffix += declSpec->pointer()->getText();
        if (declSpec->arrayTypeSuffix() != nullptr) suffix += declSpec->arrayTypeSuffix()->getText();
        if (!suffix.empty())
        {
            suffixText = suffix;
            return declSpec;
        }
    }
    return nullptr;
}
CFlatParser::DeclarationSpecifierContext* LastDeclarationTypeSpecifier(
    const std::vector<CFlatParser::DeclarationSpecifierContext*>& declSpecs)
{
    for (auto it = declSpecs.rbegin(); it != declSpecs.rend(); ++it)
        if ((*it)->typeSpecifier() != nullptr)
            return *it;
    return nullptr;
}
std::string CanonicalDeclarationTypeName(
    const std::vector<CFlatParser::DeclarationSpecifierContext*>& declSpecs,
    const std::string& fallback)
{
    std::string canonical;
    PrimitiveTypeError error;
    return CanonicalizePrimitiveTypeWords(CollectDeclarationTypeSpecifierWords(declSpecs), canonical, error)
        ? canonical : fallback;
}
bool IsGenericFunctionScalarDestination(LLVMBackend* compiler,
                                               LLVMBackend::TypeAndValue destination)
{
    if (compiler == nullptr || destination.TypeName.empty() || destination.TypeName == "auto"
        || destination.Pointer || destination.ElemPointer || destination.PointerDepth > 0
        || destination.IsArrayView || destination.IsFunctionPointer
        || !destination.Rare.get().FuncPtrReturnTypeName.empty())
        return false;
    destination.TypeName = compiler->ResolveTypeAlias(destination.TypeName);
    return destination.TypeName != "void" && destination.IsPrimitive();
}
std::string GenericFunctionScalarValueDiagnostic(LLVMBackend* compiler,
                                                        const std::string& functionName)
{
    const std::string spelling = SpellQualifiedFunctionName(*compiler, functionName);
    return std::format(
        "'{}' is a function used as a value - did you mean '{}()'? (a bare function name is only valid as a function<T> value)",
        spelling, spelling);
}
antlr4::tree::TerminalNode* BareGenericFunctionValueIdentifierInExpression(
    antlr4::tree::ParseTree* expression)
{
    auto* postfix = SolePostfixExpressionShape(expression);
    if (postfix == nullptr || postfix->children.size() != 1) return nullptr;
    auto* primary = postfix->primaryExpression();
    auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
    if (generic == nullptr || generic->genericTypeParameters() != nullptr) return nullptr;
    return generic->Identifier();
}
bool NamesVisibleVariable(LLVMBackend* compiler, const std::string& name, antlr4::tree::ParseTree* use)
{
    if (compiler->FindVariableScopeDepth(name) != SIZE_MAX
        || compiler->HasMemberVariable(name, SharedStaticOwnerAt(compiler, use))
        || compiler->GlobalVariableStorage(name) != nullptr)
        return true;
    const std::string nsQualified = compiler->ResolveQualifiedName(name);
    return nsQualified != name && compiler->GlobalVariableStorage(nsQualified) != nullptr;
}
LLVMBackend::TypeAndValue VisibleVariableType(LLVMBackend* compiler, const std::string& name,
                                              antlr4::tree::ParseTree* use)
{
    if (compiler->FindVariableScopeDepth(name) != SIZE_MAX)
        return compiler->GetScopedLocalOrArgument(name).TypeAndValue;
    if (compiler->HasImplicitThisField(name))
        return compiler->GetMemberVariable(name).TypeAndValue;
    if (const std::string shared = FindSharedStaticAt(compiler, use, name); !shared.empty())
        return compiler->GetGlobalVariableNV(shared).TypeAndValue;
    // Same order as ParseIdentifier: an enclosing-namespace variable shadows the global of its name.
    if (const std::string nsQualified = compiler->ResolveQualifiedName(name);
        nsQualified != name && compiler->GlobalVariableStorage(nsQualified) != nullptr)
        return compiler->GetGlobalVariableNV(nsQualified).TypeAndValue;
    return compiler->GetGlobalVariableNV(name).TypeAndValue;
}
// sizeof/alignof operand type for a bare name: a C++ reference global measures its referent (type only, no loads).
LLVMBackend::TypeAndValue SizeOfBareNameType(LLVMBackend* compiler, const std::string& name,
                                             antlr4::tree::ParseTree* use)
{
    auto typeValue = VisibleVariableType(compiler, name, use);
    if (compiler->FindVariableScopeDepth(name) != SIZE_MAX
        || compiler->HasMemberVariable(name, SharedStaticOwnerAt(compiler, use)))
        return typeValue;
    return compiler->CxxReferenceReferentType(typeValue);
}
antlr4::tree::TerminalNode* BareTypeNameIdentifier(CFlatParser::TypeNameContext* typeName)
{
    if (typeName == nullptr || typeName->abstractDeclarator() != nullptr) return nullptr;
    auto* specCtx = typeName->specifierQualifierList();
    if (specCtx == nullptr) return nullptr;
    auto typeSpecs = specCtx->typeSpecifier();
    if (typeSpecs.size() != 1) return nullptr;
    auto* gid = typeSpecs[0]->genericIdentifier();
    if (gid == nullptr || gid->genericTypeParameters() != nullptr) return nullptr;
    return gid->Identifier();
}
antlr4::tree::TerminalNode* BareCastTypeNameIdentifier(CFlatParser::CastTypeNameContext* typeName)
{
    if (typeName == nullptr || typeName->typeQualifier() != nullptr
        || typeName->abstractDeclarator() != nullptr || typeName->typeSpecifier().size() != 1)
        return nullptr;
    auto* gid = typeName->typeSpecifier()[0]->genericIdentifier();
    if (gid == nullptr || gid->genericTypeParameters() != nullptr) return nullptr;
    return gid->Identifier();
}
std::vector<std::string> TypeSpecifierWords(
    CFlatParser::TypeSpecifierContext* typeSpec,
    CFlatParser::MultiWordTypeSuffixContext* suffix)
{
    std::vector<std::string> words;
    if (typeSpec != nullptr)
    {
        const std::string rootSpelling = RootQualifiedTypeSpelling(typeSpec);
        words.push_back(rootSpelling.empty() ? typeSpec->getText() : rootSpelling);
    }
    if (suffix != nullptr)
        for (auto* part : suffix->multiWordPrimitiveSpecifier())
            words.push_back(part->getText());
    return words;
}
bool IsGlobalScopeQualifiedType(CFlatParser::TypeSpecifierContext* typeSpec)
{
    auto* root = typeSpec != nullptr ? typeSpec->rootQualifiedTypeName() : nullptr;
    return root != nullptr && !root->Identifier().empty()
        && root->Identifier().front()->getText() == "global";
}
std::string RootQualifiedTypeSpelling(CFlatParser::TypeSpecifierContext* typeSpec)
{
    auto* root = typeSpec != nullptr ? typeSpec->rootQualifiedTypeName() : nullptr;
    if (root == nullptr || root->Identifier().size() < 2) return {};
    std::string name = root->Identifier()[1]->getText();
    for (auto* member : root->memberNameToken()) name += "." + member->getText();
    return name;
}
std::string ResolveQualifiedTypeSpecifierName(
    LLVMBackend* compiler, CFlatParser::TypeSpecifierContext* typeSpec,
    const std::string& spelling, bool resolveFromRoot)
{
    if (compiler == nullptr) return spelling;
    const bool forceRoot = resolveFromRoot || IsGlobalScopeQualifiedType(typeSpec);
    std::string name = spelling;
    if (name.empty() && typeSpec != nullptr)
        name = forceRoot ? RootQualifiedTypeSpelling(typeSpec) : typeSpec->getText();
    return compiler->ResolveQualifiedName(name, forceRoot);
}
std::string CanonicalTypeSpecifierText(
    CFlatParser::TypeSpecifierContext* typeSpec,
    CFlatParser::MultiWordTypeSuffixContext* suffix,
    bool,
    PrimitiveTypeError* errorOut)
{
    std::string canonical;
    PrimitiveTypeError error;
    if (!CanonicalizePrimitiveTypeWords(TypeSpecifierWords(typeSpec, suffix), canonical, error))
    {
        if (errorOut != nullptr) *errorOut = error;
        return typeSpec != nullptr ? typeSpec->getText() : std::string{};
    }
    return canonical;
}
std::string CanonicalTemplateTypeArgument(
    CFlatParser::TypeParameterEntryContext* entry, PrimitiveTypeError* errorOut)
{
    if (entry == nullptr) return {};
    return CanonicalTypeSpecifierText(entry->typeSpecifier(), entry->multiWordTypeSuffix(), true,
                                      errorOut);
}
bool DimSpecIsUnsizedMultiDim(CFlatParser::ArrayDimSpecContext* dims)
{
    return dims != nullptr && dims->LeftBracket().size() > 1
        && dims->assignmentExpression().size() < dims->LeftBracket().size();
}
std::string UnsizedMultiDimMessage(const std::string& typeName)
{
    return std::format("'{0}' with an empty '[]' among several dimensions ('{0}[][]', '{0}[][M]', "
        "'{0}[N][]') is not a valid type - a '{0}[]' array view is a thin pointer and carries no "
        "row stride. Write a single '{0}[]' for a flat view of the whole allocation, or size "
        "every dimension ('{0}[N][M]'); a row of a sized 2-D array binds to a '{0}[]' one at a "
        "time.", typeName);
}
int PointerDepthOf(CFlatParser::PointerContext* p)
{
    return p == nullptr ? 0 : (int)p->Star().size();
}
std::vector<CFlatParser::TypeQualifierContext*> ConstQualifiersAfterPointerStar(
    CFlatParser::PointerContext* pointer)
{
    std::vector<CFlatParser::TypeQualifierContext*> result;
    if (pointer == nullptr) return result;
    for (auto* qualifierList : pointer->typeQualifierList())
        for (auto* qualifier : qualifierList->typeQualifier())
            if (qualifier->getText() == "const") result.push_back(qualifier);
    return result;
}
std::string ConstAfterPointerDiagnostic(const std::string& spelledBaseType)
{
    return std::format("'const' after '*' is not allowed: const applies to the whole type. "
        "Write 'const {}' (pointer and target fixed) or '(const {})*' (target read-only)",
        spelledBaseType, spelledBaseType);
}
std::string SpelledTypeNameBase(CFlatParser::TypeNameContext* typeName)
{
    auto* spec = typeName == nullptr ? nullptr : typeName->specifierQualifierList();
    if (spec == nullptr) return "T";
    return SpelledTypeNameBase(spec->typeSpecifier());
}
std::string SpelledTypeNameBase(
    const std::vector<CFlatParser::TypeSpecifierContext*>& typeSpecs)
{
    if (typeSpecs.size() == 1 && typeSpecs.front()->typeName() != nullptr)
        return SpelledTypeNameBase(typeSpecs.front()->typeName());
    std::vector<std::string> words;
    words.reserve(words.size() + typeSpecs.size());
    for (auto* spec : typeSpecs) words.push_back(spec->getText());
    return words.empty() ? "T" : JoinTypeSpecifierWords(words);
}
std::string SpelledTypeNameBase(CFlatParser::TypeSpecifierContext* typeSpec,
                                       CFlatParser::MultiWordTypeSuffixContext* suffix)
{
    if (typeSpec != nullptr && typeSpec->typeName() != nullptr)
        return SpelledTypeNameBase(typeSpec->typeName());
    return JoinTypeSpecifierWords(TypeSpecifierWords(typeSpec, suffix));
}
int PeelAliasPointerStars(std::string& name)
{
    int depth = 0;
    while (!name.empty() && name.back() == '*') { name.pop_back(); depth++; }
    return depth;
}
std::string SignatureComponentAliasBase(LLVMBackend* compiler, std::string name)
{
    if (compiler != nullptr) name = compiler->ResolveTypeAlias(name);
    PeelAliasPointerStars(name);
    if (compiler != nullptr)
    {
        std::string resolved;
        std::string error;
        if (compiler->TryResolveDefaultedCxxGenericBaseAlias(name, resolved, error))
            return resolved;
    }
    return name;
}
bool FoldPointerAliasArg(const LLVMBackend* compiler, std::string& name, int& stars)
{
    if (compiler == nullptr) return false;
    if (compiler->FindFunctionTypeAlias(name) != nullptr) return false;
    std::string aliased = compiler->ResolveTypeAlias(name);
    // The scanner's pre-registered pointer aliases live in a mangling-only table, so that a
    // pointer alias stays order-DEPENDENT for ordinary declarations, exactly like a pure rename.
    if (aliased == name) aliased = compiler->ResolveManglingPointerAlias(name);
    if (aliased.empty() || aliased == name) return false;
    int aliasStars = PeelAliasPointerStars(aliased);
    if (aliasStars == 0 || !IsBareTypeName(aliased)) return false;
    name = compiler->ResolveManglingAlias(compiler->ResolveTypeArgBaseName(aliased));
    stars += aliasStars;
    return true;
}
std::string TupleElementBaseName(std::string argName)
{
    while (argName.ends_with("*") || argName.ends_with("[]"))
        argName.resize(argName.size() - (argName.back() == '*' ? 1 : 2));
    return argName;
}
bool TupleElementEntryNamesType(const LLVMBackend* compiler,
    CFlatParser::TupleTypeEntryContext* entry, const std::string& argName)
{
    if (auto* typeSpec = entry != nullptr ? entry->typeSpecifier() : nullptr; typeSpec != nullptr)
    {
        if (typeSpec->simdTypeSpecifier() != nullptr) return true;
        // `function<R(Args)>` / `Lambda<R(Args)>` carry their signature; a bare `function` does not.
        if (auto* fp = typeSpec->functionPointerSpecifier(); fp != nullptr && fp->typeSpecifier() != nullptr)
            return true;
        // A function-type alias element: the resolved argName is already its encoded closure.
        if (typeSpec->tupleTypeSpecifier() == nullptr)
        {
            PrimitiveTypeError spellError;
            const std::string spelled = CanonicalTypeSpecifierText(
                typeSpec, entry->multiWordTypeSuffix(), false, &spellError);
            if (compiler->FindFunctionTypeAlias(spelled) != nullptr) return true;
        }
    }
    if (compiler->FindFunctionTypeAlias(argName) != nullptr) return true;
    if (compiler->IsKnownTypeName(argName) || compiler->IsTypeArgTypeKey(argName)) return true;
    std::string base = argName;
    while (base.ends_with("*") || base.ends_with("[]"))
        base.resize(base.size() - (base.back() == '*' ? 1 : 2));
    return compiler->IsKnownTypeName(base) || compiler->IsTypeArgTypeKey(base);
}
std::string ResolveTupleTypeElementArgName(
    const TupleTypeElementResolveContext& context,
    CFlatParser::TupleTypeEntryContext* entry,
    PrimitiveTypeError* errorOut)
{
    PrimitiveTypeError error;
    auto* typeSpec = entry != nullptr ? entry->typeSpecifier() : nullptr;
    std::string writtenName = CanonicalTypeSpecifierText(
        typeSpec, entry != nullptr ? entry->multiWordTypeSuffix() : nullptr, false, &error);
    std::string argName;
    auto* compiler = context.Compiler;
    bool substituted = false;
    if (compiler != nullptr)
    {
        LLVMBackend::NamespaceScope namespaceScope(compiler, context.Namespace);
        auto substitution = context.Substitutions != nullptr
            ? context.Substitutions->find(writtenName)
            : std::unordered_map<std::string, std::string>::const_iterator{};
        if (context.Substitutions != nullptr && substitution != context.Substitutions->end())
        {
            argName = substitution->second;
            substituted = true;
        }
        else if (!HasPrimitiveTypeError(error) && context.ResolveType && typeSpec != nullptr)
            argName = context.ResolveType(typeSpec, entry->multiWordTypeSuffix());
        else
            argName = std::move(writtenName);
        // A function-type alias element (using Fn = function<int(int)>) keys like its spelled
        // signature, as a generic type argument does, so the instance field is the closure type.
        if (!substituted)
            if (auto* fit = compiler->FindFunctionTypeAlias(argName); fit != nullptr)
                argName = MainListener::EncodeClosureFromSig(compiler, *fit);
    }
    else
        argName = std::move(writtenName);
    if (errorOut != nullptr) *errorOut = error;

    // Substitutions and nested type names can already carry pointer/view suffixes.
    int pointerDepth = PointerDepthOf(entry != nullptr ? entry->pointer() : nullptr);
    bool isArrayView = entry != nullptr && IsArrayViewArg(entry);
    int elementPointerDepth = isArrayView ? pointerDepth : 0;
    if (isArrayView) pointerDepth = 0;
    bool resolvedArrayView = argName.ends_with("[]");
    if (resolvedArrayView) argName.resize(argName.size() - 2);
    const int resolvedPointerDepth = PeelAliasPointerStars(argName);
    if (resolvedArrayView)
    {
        isArrayView = true;
        elementPointerDepth += resolvedPointerDepth;
    }
    else if (isArrayView)
        elementPointerDepth += resolvedPointerDepth;
    else
        pointerDepth += resolvedPointerDepth;

    if (compiler != nullptr)
    {
        LLVMBackend::NamespaceScope namespaceScope(compiler, context.Namespace);
        if (!substituted)
        {
            const bool namesLocalType = context.LocalTypes.count(argName) != 0;
            std::string enumName = compiler->ResolveEnumTypeName(argName);
            if (!enumName.empty()) argName = std::move(enumName);
            else if (!namesLocalType)
            {
                std::string scannedEnum = compiler->ResolveScannedEnumTypeName(argName);
                if (!scannedEnum.empty()) argName = std::move(scannedEnum);
                else argName = compiler->ResolveTypeArgBaseName(argName);
            }
            FoldPointerAliasArg(compiler, argName,
                isArrayView ? elementPointerDepth : pointerDepth);
        }
    }
    if (isArrayView && entry != nullptr && !IsArrayViewArg(entry)
        && PointerDepthOf(entry->pointer()) > 0)
    {
        isArrayView = false;
        pointerDepth = elementPointerDepth + PointerDepthOf(entry->pointer());
        elementPointerDepth = 0;
    }
    if (isArrayView)
        argName += std::string(elementPointerDepth, '*') + "[]";
    else if (pointerDepth > 0)
        argName += std::string(pointerDepth, '*');

    if (entry != nullptr && entry->Identifier() != nullptr)
    {
        const std::string qualifier = entry->Identifier()->getText();
        if (qualifier != "unique")
        {
            if (context.ReportError != nullptr)
                context.ReportError(entry, std::format(
                    "unknown tuple element qualifier '{}'; only 'unique' is allowed", qualifier));
        }
        if (isArrayView || pointerDepth > 1
            || (pointerDepth == 0 && (compiler == nullptr || !compiler->IsInterfaceType(argName))))
        {
            if (context.ReportError != nullptr)
                context.ReportError(entry,
                    "'unique' tuple elements require one pointer or an interface type");
        }
        const std::string pointee = pointerDepth == 1
            ? argName.substr(0, argName.size() - 1) : argName;
        if (context.ResolveUniqueType != nullptr)
            return context.ResolveUniqueType(pointee, pointerDepth == 1, entry);
        if (compiler != nullptr)
        {
            std::string cxxError;
            const std::string cxxUnique = pointerDepth == 1
                ? compiler->CxxUniquePtrForUniqueKeyword(pointee, cxxError) : std::string();
            if (!cxxError.empty() && context.ReportError != nullptr)
                context.ReportError(entry, std::move(cxxError));
            if (!cxxUnique.empty()) return cxxUnique;
        }
        return compiler != nullptr
            ? MangleGenericInstance(*compiler, "unique", { pointee })
            : std::string("unique__") + pointee;
    }
    return argName;
}
std::string getOperatorName(CFlatParser::OperatorFunctionIdContext* opId)
{
    if (opId->New())          return "operator new";
    if (opId->Delete())       return "operator delete";
    if (opId->String())       return "operator string";
    if (opId->Bool())         return "operator bool";
    if (opId->Plus())         return "operator+";
    if (opId->Minus())        return "operator-";
    if (opId->PlusPlus())     return "operator++";
    if (opId->MinusMinus())   return "operator--";
    if (opId->Star())         return "operator*";
    if (opId->Div())          return "operator/";
    if (opId->Mod())          return "operator%";
    if (opId->And())          return "operator&";
    if (opId->Or())           return "operator|";
    if (opId->Caret())        return "operator^";
    if (opId->PlusAssign())       return "operator+=";
    if (opId->MinusAssign())      return "operator-=";
    if (opId->StarAssign())       return "operator*=";
    if (opId->DivAssign())        return "operator/=";
    if (opId->ModAssign())        return "operator%=";
    if (opId->LeftShiftAssign())  return "operator<<=";
    if (opId->RightShiftAssign()) return "operator>>=";
    if (opId->AndAssign())        return "operator&=";
    if (opId->XorAssign())        return "operator^=";
    if (opId->OrAssign())         return "operator|=";
    if (opId->Assign())           return "operator=";
    if (opId->Equal())        return "operator==";
    if (opId->NotEqual())     return "operator!=";
    if (opId->Spaceship())    return "operator<=>";
    if (opId->Less())         return "operator<";
    if (opId->LessEqual())    return "operator<=";
    if (opId->GreaterEqual()) return "operator>=";
    if (opId->LeftShift())    return "operator<<";
    // '>>' is two Greater tokens; '>' is one. Check before single-Greater.
    if (opId->Greater().size() == 2) return "operator>>";
    if (opId->Greater().size() == 1) return "operator>";
    if (opId->LeftBracket())  return "operator[]";
    if (opId->LeftParen())    return "operator()";
    if (opId->Arrow())        return "operator->";
    if (opId->Not())          return "operator!";
    if (opId->Tilde())        return "operator~";
    if (auto* target = opId->typeName())
        return "operator " + target->getText();
    return "";
}
std::string getOperatorName(CFlatParser::OperatorFunctionIdContext* opId,
                                  const LLVMBackend* compiler)
{
    std::string name = getOperatorName(opId);
    auto* target = opId->typeName();
    if (target == nullptr || compiler == nullptr) return name;

    LLVMBackend::TypeAndValue targetType;
    targetType.TypeName = compiler->ResolveTypeAlias(target->getText());
    if (targetType.TypeName == target->getText())
        targetType.TypeName = compiler->ResolveManglingPointerAlias(target->getText());
    if (targetType.TypeName.empty()) targetType.TypeName = target->getText();
    if (auto* abstractDecl = target->abstractDeclarator(); abstractDecl != nullptr
        && abstractDecl->pointer() != nullptr)
    {
        targetType.Pointer = true;
        targetType.PointerDepth = PointerDepthOf(abstractDecl->pointer());
        targetType.ElemPointer = targetType.PointerDepth >= 2;
    }
    std::string spelling = SpellType(*compiler, targetType);
    return "operator " + (spelling.empty() ? target->getText() : spelling);
}
std::string getInterfaceMethodName(CFlatParser::InterfaceMethodContext* m)
{
    if (auto* opId = m->operatorFunctionId())
        return getOperatorName(opId);
    return m->directDeclarator()->getText();
}
std::string AnnotationArgOne(CFlatParser::AnnotationArgContext* arg)
{
    if (arg != nullptr && arg->StringLiteral() != nullptr)
    {
        // Malformed escapes are reported by MainListener::enterAnnotationArg (same tree walk).
        std::string escapeError;
        return DecodeStringLiteralToken(arg->StringLiteral()->getText(), /*foldBraces=*/true, escapeError);
    }
    return arg == nullptr ? std::string{} : arg->getText();
}
std::vector<std::string> AnnotationArgTexts(CFlatParser::AnnotationContext* ann)
{
    std::vector<std::string> out;
    if (!ann->annotationArgList()) return out;
    for (auto* arg : ann->annotationArgList()->annotationArg())
        out.push_back(AnnotationArgOne(arg));
    return out;
}
std::string AnnotationArgText(CFlatParser::AnnotationContext* ann)
{
    auto args = AnnotationArgTexts(ann);
    return args.empty() ? std::string{} : args.front();
}
std::vector<LLVMBackend::AnnotationValue> ExtractAnnotations(CFlatParser::AnnotationListContext* annList)
{
    std::vector<LLVMBackend::AnnotationValue> result;
    if (!annList) return result;
    for (auto* ann : annList->annotation())
    {
        if (!ann->Identifier()) continue;
        auto args = AnnotationArgTexts(ann);
        LLVMBackend::AnnotationValue av;
        av.Name = ann->Identifier()->getText();
        av.Value = args.empty() ? std::string{} : args.front();
        av.Values = std::move(args);
        result.push_back(std::move(av));
    }
    return result;
}
bool HasNoTypedCast(antlr4::tree::ParseTree* node) {
    if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
        cast != nullptr && cast->castTypeName() != nullptr)
        return false;
    for (auto* child : node->children)
        if (!HasNoTypedCast(child)) return false;
    return true;
}
bool HasShortCircuit(antlr4::tree::ParseTree* node) {
    if (node == nullptr) return false;
    if (node->children.size() > 1 && (RuleAs<CFlatParser::LogicalAndExpressionContext>(node) != nullptr
            || RuleAs<CFlatParser::LogicalOrExpressionContext>(node) != nullptr))
        return true;
    for (auto* child : node->children)
        if (HasShortCircuit(child)) return true;
    return false;
}
// As HasShortCircuit, without the operands of sizeof / alignof / offsetof, which are never evaluated.
bool HasEvaluatedShortCircuit(antlr4::tree::ParseTree* node) {
    if (node == nullptr) return false;
    if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
        unary != nullptr && !unary->children.empty())
    {
        const std::string head = unary->children[0]->getText();
        if (head == "sizeof" || head == "alignof" || head == "__builtin_offsetof") return false;
    }
    if (node->children.size() > 1 && (RuleAs<CFlatParser::LogicalAndExpressionContext>(node) != nullptr
            || RuleAs<CFlatParser::LogicalOrExpressionContext>(node) != nullptr))
        return true;
    for (auto* child : node->children)
        if (HasEvaluatedShortCircuit(child)) return true;
    return false;
}
// Every operand is true, false or a decimal integer literal without a suffix: a signed value. A hex
// literal may be unsigned in C, so it is not one.
bool HasOnlySignedIntegerLiterals(antlr4::tree::ParseTree* node) {
    if (node == nullptr) return true;
    if (auto* terminal = dynamic_cast<antlr4::tree::TerminalNode*>(node))
    {
        const size_t type = terminal->getSymbol()->getType();
        if (type == CFlatParser::Identifier || type == CFlatParser::Sizeof || type == CFlatParser::Alignof)
            return false;
        if (type != CFlatParser::Constant) return true;
        const std::string text = terminal->getText();
        if (text == "true" || text == "false") return true;
        if (text.size() > 1 && text[0] == '0') return false;
        for (char c : text)
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        return true;
    }
    for (auto* child : node->children)
        if (!HasOnlySignedIntegerLiterals(child)) return false;
    return true;
}
bool HasTernary(antlr4::tree::ParseTree* node) {
    if (node == nullptr) return false;
    if (auto* c = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
        c != nullptr && c->expression() != nullptr)
        return true;
    for (auto* child : node->children)
        if (HasTernary(child)) return true;
    return false;
}
bool IsStructurallyGrouped(antlr4::tree::ParseTree* node) {
    return HasShortCircuit(node) || HasTernary(node);
}
bool IsGroupedFoldCandidate(antlr4::tree::ParseTree* node) {
    return IsStructurallyGrouped(node) && HasNoTypedCast(node);
}
// If-const fold mode (set only by FoldIfConstChecked). Outside it the scanner keeps its int32 limit.
// In it a static or literal outside int32 folds, and every sign-sensitive operand (an unsigned static of
// any value, or a wide value) is counted: such a fold is kept only if its shape is sign-agnostic.
static thread_local bool gIfConstFoldMode = false;
static thread_local int gIfConstSignHits = 0;
// Set by FoldCaseLabelConstant: a case label refuses alias and for-loop consts (see FoldCompileTimeIdentifier).
static thread_local bool gCaseLabelConstFold = false;

// Wide fold mode (set only by FoldCompileTimeIntWide): every folded value carries its C type, int or a
// 32/64/128-bit (un)signed integer. gFoldType is the type of the value the last fold step returned.
// A 128-bit value is the exact number held in int64; one that does not fit is undecidable.
struct ScannerFoldType
{
    unsigned Bits = 32;
    bool Unsigned = false;
    bool FromSizeof = false;   // sizeof / alignof arithmetic: 64-bit where it leaves the fold
};
static thread_local bool gWideFoldMode = false;
// Set around a value-argument fold: C macros, imported enumerators and enum-typed const globals fold there.
static thread_local bool gValueArgFoldMode = false;
// A 128-bit type took part in the current fold, which holds values in int64 only.
static thread_local bool gFoldSaw128 = false;
// Set around an enum initializer fold: imported enumerators (not C macros) fold there.
static thread_local bool gEnumeratorFoldMode = false;
// Set for a value argument folded by the ForwardRefScanner; the main pass checks sizeof objects against it.
static thread_local bool gValueArgScanPhase = false;
static thread_local ScannerFoldType gFoldType;
static thread_local bool gQuietUndefinedConstantIntegerDiagnostics = false;

QuietConstantIntegerFoldDiagnostics::QuietConstantIntegerFoldDiagnostics()
    : previous_(gQuietUndefinedConstantIntegerDiagnostics)
{
    gQuietUndefinedConstantIntegerDiagnostics = true;
}

QuietConstantIntegerFoldDiagnostics::~QuietConstantIntegerFoldDiagnostics()
{
    gQuietUndefinedConstantIntegerDiagnostics = previous_;
}

static std::optional<int64_t> FoldTyped(std::optional<int64_t> value, ScannerFoldType type = {})
{
    gFoldType = type;
    return value;
}

// `value` converted to `type`: a u32 wraps. A u64 is held as its bit pattern, so a value above INT64_MAX
// is negative here. A signed value outside its type is not representable: the fold answers undecidable.
static std::optional<int64_t> WideConvert(int64_t value, ScannerFoldType type)
{
    if (type.Unsigned && type.Bits == 32) return (int64_t)((uint64_t)value & 0xFFFFFFFFull);
    if (type.Unsigned) return value;
    if (type.Bits == 32 && !InScannerInt32Range(value)) return std::nullopt;
    return value;
}

// A sizeof / alignof / offsetof / countof value: int in the fold, marked so its width survives.
static std::optional<int64_t> FoldSize(std::optional<int64_t> value)
{
    return FoldTyped(value, ScannerFoldType{ 32, false, true });
}

// WideConvert for a destination that may be 128 bits wide: a u64 bit pattern and a negative
// value converted to unsigned have no exact int64 form there.
static std::optional<int64_t> WideConvertFrom(int64_t value, ScannerFoldType from, ScannerFoldType to)
{
    if (to.Bits > 64 && value < 0 && (to.Unsigned || (from.Unsigned && from.Bits == 64))) return std::nullopt;
    return WideConvert(value, to);
}

// Fold type of an integer type name: narrower than int promotes to int. Values still use int64,
// while wider widths are retained so shift-count validation uses the operand's actual width.
// The width and sign a value of this type is stored with.
static std::optional<ScannerFoldType> ScannerFoldStorageTypeOf(LLVMBackend* compiler, const std::string& typeName)
{
    if (compiler == nullptr || typeName.empty()) return std::nullopt;
    int bits = 0;
    bool isUnsigned = false;
    if (!compiler->TryGetConstIntegerType(typeName, bits, isUnsigned)) return std::nullopt;
    // Narrower than int promotes to int: the value fits int, so the promoted type is signed.
    if (bits > 64) gFoldSaw128 = true;
    if (bits < 32) return ScannerFoldType{};
    return ScannerFoldType{ static_cast<unsigned>(bits), isUnsigned };
}

// The type a value of this type has in arithmetic: an unscoped C++ enum reads as its promoted type
// ([conv.prom]), which need not be its underlying type (`enum { N = 7 }`: unsigned, promotes to int).
static std::optional<ScannerFoldType> ScannerFoldTypeOf(LLVMBackend* compiler, const std::string& typeName)
{
    if (compiler == nullptr || typeName.empty()) return std::nullopt;
    const std::string promoted = compiler->CxxEnumPromotedTypeName(typeName);
    return ScannerFoldStorageTypeOf(compiler, promoted.empty() ? typeName : promoted);
}

// A typed const global's value in wide mode, or the int32-capped legacy value for an untyped one.
static std::optional<int64_t> FoldConstGlobalValue(LLVMBackend* compiler, const std::string& key, int64_t value)
{
    if (gWideFoldMode)
        if (auto type = ScannerFoldTypeOf(compiler, compiler->GetConstGlobalIntType(key)))
        {
            // A u128 const above INT64_MAX is stored as its low 64 bits: not exact here.
            if (type->Bits > 64 && type->Unsigned && value < 0) return std::nullopt;
            return FoldTyped(WideConvert(value, *type), *type);
        }
    return FoldTyped(InScannerInt32Range(value) ? std::optional<int64_t>(value) : std::nullopt);
}

// One binary operator under the usual arithmetic conversions; `type` receives the result's type.
static std::optional<int64_t> WideFoldBinary(const std::string& op, int64_t l, ScannerFoldType lt,
                                             int64_t r, ScannerFoldType rt, ScannerFoldType& type)
{
    if (op == "<<" || op == ">>")
    {
        // The left operand's type is the result's; a count outside [0, width) is not a constant.
        type = lt;
        type.FromSizeof = lt.FromSizeof || rt.FromSizeof;
        if (r < 0 || r >= (int64_t)lt.Bits) return std::nullopt;
        if (op == ">>")
        {
            if (r >= 64) return lt.Unsigned ? std::optional<int64_t>(0)
                                            : std::optional<int64_t>(l < 0 ? -1 : 0);
            return lt.Unsigned ? int64_t((uint64_t)l >> r) : l >> r;
        }
        if (lt.Unsigned && lt.Bits <= 64)
        {
            if (r >= 64) return l == 0 ? std::optional<int64_t>(0) : std::nullopt;
            return WideConvert((int64_t)((uint64_t)l << r), lt);
        }
        int64_t out = 0;
        if (r >= 63) return l == 0 ? std::optional<int64_t>(0) : std::nullopt;
        if (ScannerMulOverflow(l, int64_t(1) << r, &out)) return std::nullopt;
        return WideConvert(out, lt);
    }
    // The wider type wins; equal widths go unsigned if either operand is.
    ScannerFoldType common = lt.Bits != rt.Bits ? (lt.Bits > rt.Bits ? lt : rt)
                                                : ScannerFoldType{ lt.Bits, lt.Unsigned || rt.Unsigned };
    common.FromSizeof = lt.FromSizeof || rt.FromSizeof;
    auto a = WideConvertFrom(l, lt, common), b = WideConvertFrom(r, rt, common);
    if (!a || !b) return std::nullopt;
    type = ScannerFoldType{};
    // A u64 compares as its bit pattern read unsigned; narrower unsigned values are already in range.
    const int ord = common.Unsigned && common.Bits == 64
        ? ((uint64_t)*a < (uint64_t)*b ? -1 : (uint64_t)*a > (uint64_t)*b)
        : (*a < *b ? -1 : (*a > *b));
    if (op == "==") return (int64_t)(ord == 0);
    if (op == "!=") return (int64_t)(ord != 0);
    if (op == "<")  return (int64_t)(ord < 0);
    if (op == ">")  return (int64_t)(ord > 0);
    if (op == "<=") return (int64_t)(ord <= 0);
    if (op == ">=") return (int64_t)(ord >= 0);
    type = common;
    if (op == "&") return *a & *b;
    if (op == "|") return *a | *b;
    if (op == "^") return *a ^ *b;
    if (common.Unsigned && common.Bits <= 64)
    {
        const uint64_t x = (uint64_t)*a, y = (uint64_t)*b;
        uint64_t out = 0;
        if (op == "+")      out = x + y;
        else if (op == "-") out = x - y;
        else if (op == "*") out = x * y;
        else if (op == "/") { if (y == 0) return std::nullopt; out = x / y; }
        else if (op == "%") { if (y == 0) return std::nullopt; out = x % y; }
        else return std::nullopt;
        return WideConvert((int64_t)out, common);
    }
    int64_t out = 0;
    if (op == "+")      { if (ScannerAddOverflow(*a, *b, &out)) return std::nullopt; }
    else if (op == "-") { if (ScannerSubOverflow(*a, *b, &out)) return std::nullopt; }
    else if (op == "*") { if (ScannerMulOverflow(*a, *b, &out)) return std::nullopt; }
    else if (op == "/" || op == "%")
    {
        if (*b == 0 || (*a == INT64_MIN && *b == -1)) return std::nullopt;
        out = op == "/" ? *a / *b : *a % *b;
    }
    else return std::nullopt;
    if (common.Unsigned && out < 0) return std::nullopt;   // 128-bit unsigned only
    return WideConvert(out, common);
}

static antlr4::tree::ParseTree* IfConstUnwrapSingle(antlr4::tree::ParseTree* node)
{
    while (auto* rule = TreeAs<antlr4::ParserRuleContext>(node))
    {
        // A primary stops the walk: its single child may be a terminal literal. A postfix with one child
        // is only a wrapper (a parenthesized group, say), so the walk goes on into it.
        if (RuleAs<CFlatParser::PrimaryExpressionContext>(node) != nullptr
            || rule->children.size() != 1)
            break;
        node = rule->children[0];
    }
    return node;
}

// A bare leaf: a primary or postfix leaf, optionally under one `!`. Arithmetic, `~` and unary minus
// are not leaves: over a sign-sensitive operand they wrap in C++ where the int64 fold does not.
static std::optional<int64_t> IfConstBareLeaf(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    auto* n = IfConstUnwrapSingle(node);
    // A parenthesized group is a primary: its inner expression must itself be a bare leaf.
    auto* paren = RuleAs<CFlatParser::PrimaryExpressionContext>(n);
    if (paren != nullptr && paren->expression() != nullptr && paren->children.size() == 3)
        return IfConstBareLeaf(compiler, paren->expression());
    if (RuleAs<CFlatParser::PostfixExpressionContext>(n) != nullptr || paren != nullptr)
        return FoldCompileTimeIntLeaf(compiler, n);
    auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(n);
    if (unary == nullptr || unary->children.size() != 2 || unary->unaryOperator() == nullptr
        || unary->unaryOperator()->getText() != "!")
        return std::nullopt;
    auto inner = IfConstBareLeaf(compiler, unary->children[1]);
    if (!inner) return std::nullopt;
    return (*inner == 0) ? int64_t(1) : int64_t(0);
}

// Sign-agnostic shapes: one bare leaf, or one comparison of two non-negative bare leaves. A value
// >= 0 converts the same way under signed and unsigned rules, so the int64 compare matches C++.
static bool IfConstSignShapeOk(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    auto* top = IfConstUnwrapSingle(node);
    auto* rule = TreeAs<antlr4::ParserRuleContext>(top);
    const bool compare = rule != nullptr && rule->children.size() == 3
        && (RuleAs<CFlatParser::RelationalExpressionContext>(top) != nullptr
            || RuleAs<CFlatParser::EqualityExpressionContext>(top) != nullptr);
    if (!compare) return IfConstBareLeaf(compiler, top).has_value();
    for (size_t k : {size_t(0), size_t(2)})
    {
        auto v = IfConstBareLeaf(compiler, rule->children[k]);
        if (!v || *v < 0) return false;
    }
    return true;
}

// Wide mode, for a literal the int64 parse rejects (a suffix, a leading-zero octal, a value above INT64_MAX):
// the [lex.icon] ladder the runtime literal uses picks the type, so the fold types it as codegen does.
static std::optional<int64_t> ScannerLadderIntegerLiteral(const std::string& text)
{
    size_t end = text.size();
    bool unsignedSuffix = false;
    int longSuffix = 0;
    for (; end > 1 && std::string_view("uUlL").find(text[end - 1]) != std::string_view::npos; --end)
    {
        if (text[end - 1] == 'u' || text[end - 1] == 'U') unsignedSuffix = true;
        else ++longSuffix;
    }
    const std::string digits = text.substr(0, end);
    if (digits.empty() || !std::isdigit(static_cast<unsigned char>(digits[0]))) return std::nullopt;
    const bool nonDecimal = digits.size() > 1 && digits[0] == '0';
    const bool hexOrBin = nonDecimal && digits.size() > 2 && std::string_view("xXbB").find(digits[1]) != std::string_view::npos;
    const int base = hexOrBin ? (digits[1] == 'x' || digits[1] == 'X' ? 16 : 2) : (nonDecimal ? 8 : 10);
    const size_t pos = hexOrBin ? 2 : 0;
    uint64_t magnitude = 0;
    auto res = std::from_chars(digits.data() + pos, digits.data() + digits.size(), magnitude, base);
    if (res.ec != std::errc() || res.ptr != digits.data() + digits.size() || pos >= digits.size())
        return std::nullopt;
    using Rung = LLVMBackend::IntegerLiteralRung;
    const bool longIs64 = LLVMBackend::longBits_ == 64;
    switch (LLVMBackend::IntegerLiteralLadderPick(magnitude, nonDecimal, unsignedSuffix, longSuffix))
    {
    case Rung::Int:   return FoldTyped(int64_t(int32_t(uint32_t(magnitude))), ScannerFoldType{ 32, false });
    case Rung::UInt:  return FoldTyped(int64_t(uint32_t(magnitude)), ScannerFoldType{ 32, true });
    case Rung::Long:
        return FoldTyped(longIs64 ? int64_t(magnitude) : int64_t(int32_t(uint32_t(magnitude))),
                         ScannerFoldType{ longIs64 ? 64u : 32u, false });
    case Rung::ULong:
        return FoldTyped(longIs64 ? int64_t(magnitude) : int64_t(uint32_t(magnitude)),
                         ScannerFoldType{ longIs64 ? 64u : 32u, true });
    case Rung::I64:   return FoldTyped(int64_t(magnitude), ScannerFoldType{ 64, false });
    case Rung::U64:
    case Rung::None:  break;
    }
    // Unsigned 64-bit: the bit pattern of a value above INT64_MAX (clang types it unsigned long).
    return FoldTyped(int64_t(magnitude), ScannerFoldType{ 64, true });
}

std::optional<int64_t> ScannerIntegerLiteralLeaf(const std::string& text)
{
    gFoldType = {};
    if (auto charValue = ScannerCharLiteralLeaf(text)) return charValue;
    if (gWideFoldMode)
    {
        auto v = ParseScannerIntegerLiteralCapped(text, INT64_MAX);
        if (!v) return ScannerLadderIntegerLiteral(text);
        if (InScannerInt32Range(*v)) return v;
        // C literal typing: a decimal outside int is long long; a hex / binary one up to UINT32_MAX
        // is unsigned int.
        const size_t digits = !text.empty() && text[0] == '-' ? 1 : 0;
        const bool radix = text.size() > digits + 1 && text[digits] == '0';
        const bool asU32 = radix && *v > 0 && *v <= (int64_t)UINT32_MAX;
        return FoldTyped(v, ScannerFoldType{ asU32 ? 32u : 64u, asU32 });
    }
    if (!gIfConstFoldMode) return ParseScannerIntegerLiteral(text);
    auto v = ParseScannerIntegerLiteralCapped(text, INT64_MAX);
    if (v && !InScannerInt32Range(*v)) ++gIfConstSignHits;
    return v;
}

std::optional<int64_t> FoldIfConstChecked(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    const bool prevMode = gIfConstFoldMode;
    const bool prevWide = gWideFoldMode;
    const int prevHits = gIfConstSignHits;
    gIfConstFoldMode = true;
    gWideFoldMode = true;
    gIfConstSignHits = 0;
    auto folded = FoldCompileTimeInt(compiler, node);
    bool ok = folded.has_value();
    if (ok && gIfConstSignHits > 0) ok = IfConstSignShapeOk(compiler, node);
    gIfConstFoldMode = prevMode;
    gWideFoldMode = prevWide;
    gIfConstSignHits = prevHits;
    return ok ? folded : std::nullopt;
}

static std::optional<int64_t> FoldWideTyped(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
    ScannerFoldType& type, bool enumInitializer = false)
{
    llvm::SaveAndRestore enumeratorScope(gEnumeratorFoldMode, enumInitializer);
    const bool prevMode = gIfConstFoldMode;
    const bool prevWide = gWideFoldMode;
    const ScannerFoldType prevType = gFoldType;
    gIfConstFoldMode = false;
    gWideFoldMode = true;
    auto folded = FoldCompileTimeInt(compiler, node);
    type = gFoldType;
    gIfConstFoldMode = prevMode;
    gWideFoldMode = prevWide;
    gFoldType = prevType;
    return folded;
}

std::optional<int64_t> FoldCompileTimeIntWide(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
    bool* unsigned64, bool* fromSizeof, bool enumInitializer)
{
    ScannerFoldType type;
    auto folded = FoldWideTyped(compiler, node, type, enumInitializer);
    if (unsigned64 != nullptr) *unsigned64 = type.Unsigned && type.Bits == 64;
    if (fromSizeof != nullptr) *fromSizeof = type.FromSizeof;
    return folded;
}

// An enumerator read in its enum's backing type (an unsigned 200 is 200, not -56); wide mode only.
static std::optional<int64_t> FoldEnumeratorConstant(LLVMBackend* compiler, const llvm::ConstantInt* ci,
    const LLVMBackend::TypeAndValue& enumerator)
{
    // The stored bits are read with the backing sign, the value is typed as the enum promotes.
    const std::string& backing = enumerator.Rare.get().EnumBacking;
    const std::string promoted = compiler->CxxEnumPromotedTypeName(enumerator.TypeName);
    int bits = 0;
    bool isUnsigned = false;
    auto type = ScannerFoldTypeOf(compiler, promoted.empty() ? backing : promoted);
    if (!type || ci->getBitWidth() > 64 || !compiler->TryGetConstIntegerType(backing, bits, isUnsigned))
        return std::nullopt;
    const int64_t raw = isUnsigned ? static_cast<int64_t>(ci->getZExtValue()) : ci->getSExtValue();
    return FoldTyped(WideConvert(raw, *type), *type);
}

// A qualified type-argument spelling can name a namespace constant or an enum member.
static bool QualifierNamesValue(LLVMBackend* compiler, const std::string& name,
    antlr4::tree::ParseTree* use, bool fromScanner);
std::optional<std::string> FoldQualifiedValueArgSpelling(LLVMBackend* compiler,
    CFlatParser::QualifiedGenericIdentifierContext* qgid, bool fromScanner)
{
    if (compiler == nullptr || qgid == nullptr || qgid->genericTypeParameters() != nullptr
        || qgid->memberNameToken().empty() || qgid->Identifier() == nullptr)
        return std::nullopt;
    return FoldCompileTimeValueArgSpelling(compiler, qgid, fromScanner);
}

static std::optional<int64_t> FoldQualifiedConstGlobal(LLVMBackend* compiler,
    const std::string& qualified)
{
    if (compiler == nullptr || qualified.empty()) return std::nullopt;
    auto global = compiler->GetGlobalVariableNV(qualified);
    auto* gv = llvm::dyn_cast_or_null<llvm::GlobalVariable>(global.Storage);
    auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(LLVMBackend::GlobalConstantValue(gv));
    if (ci != nullptr && ci->getBitWidth() <= 64 && global.TypeAndValue.IsConstObject())
    {
        auto type = ScannerFoldTypeOf(compiler, global.TypeAndValue.TypeName);
        if (gWideFoldMode && type)
        {
            // The sign of the DECLARED type (a u8 promotes to int, but its i8 constant is 200, not -56).
            int declaredBits = 0;
            bool declaredUnsigned = false;
            compiler->TryGetConstIntegerType(global.TypeAndValue.TypeName, declaredBits, declaredUnsigned);
            const int64_t raw = declaredUnsigned
                ? static_cast<int64_t>(ci->getZExtValue()) : ci->getSExtValue();
            return FoldTyped(WideConvert(raw, *type), *type);
        }
    }
    int64_t value = 0;
    if (compiler->TryGetConstGlobalInt(qualified, value))
        return FoldConstGlobalValue(compiler, qualified, value);
    return std::nullopt;
}

static std::optional<int64_t> FoldQualifiedEnumValue(LLVMBackend* compiler,
    const std::string& enumName, const std::string& member)
{
    if (compiler == nullptr || compiler->IsImportedCxxEnumType(enumName))
        return std::nullopt;
    int64_t value = 0;
    if (!compiler->TryGetEnumMemberInt(enumName, member, value))
        return std::nullopt;
    if (gWideFoldMode)
        if (auto type = ScannerFoldTypeOf(compiler, enumName))
            return FoldTyped(WideConvert(value, *type), *type);
    if (!gWideFoldMode && !InScannerInt32Range(value) && value > 0 && value <= (int64_t)UINT32_MAX)
        value = (int64_t)(int32_t)(uint32_t)value;
    return FoldTyped(InScannerInt32Range(value) ? std::optional<int64_t>(value) : std::nullopt);
}

// A value argument's spelling: the wide fold in its own C type. A u64 above INT64_MAX is held as its bit
// pattern, so it is spelled unsigned; ParseValueArg reads it back and the range check sees it unsigned.
std::optional<std::string> FoldCompileTimeValueArgSpelling(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
    bool fromScanner, bool* wide128)
{
    llvm::SaveAndRestore saw128Scope(gFoldSaw128, false);
    const bool prevMode = gIfConstFoldMode;
    const bool prevWide = gWideFoldMode;
    const bool prevValueArg = gValueArgFoldMode;
    const bool prevScanPhase = gValueArgScanPhase;
    const ScannerFoldType prevType = gFoldType;
    gIfConstFoldMode = false;
    gWideFoldMode = true;
    gValueArgFoldMode = true;
    gValueArgScanPhase = fromScanner;
    auto folded = FoldCompileTimeInt(compiler, node);
    const ScannerFoldType type = gFoldType;
    gIfConstFoldMode = prevMode;
    gWideFoldMode = prevWide;
    gValueArgFoldMode = prevValueArg;
    gValueArgScanPhase = prevScanPhase;
    gFoldType = prevType;
    if (wide128 != nullptr) *wide128 = gFoldSaw128;
    if (!folded) return std::nullopt;
    if (type.Unsigned && type.Bits == 64 && *folded < 0) return std::to_string((uint64_t)*folded);
    return std::to_string(*folded);
}

std::optional<int64_t> FoldGuardCondition(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    const QuietConstantIntegerFoldDiagnostics quiet;
    return FoldCompileTimeInt(compiler, node);
}

std::optional<int64_t> FoldCompileTimeInt(LLVMBackend* compiler, antlr4::tree::ParseTree* node) {
        gFoldType = {};
        if (node == nullptr) return std::nullopt;
        if (auto* c = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
        {
            if (c->expression() != nullptr)
            {
                auto cond = FoldCompileTimeInt(compiler, operatorlevel::FirstOperand(c));
                if (!cond) return std::nullopt;
                return (*cond != 0) ? FoldCompileTimeInt(compiler, c->expression())
                                    : FoldCompileTimeInt(compiler, c->conditionalExpression());
            }
            if (c->children.size() > 1) return std::nullopt;  // `??` null-coalescing
            return FoldCompileTimeInt(compiler, operatorlevel::FirstOperand(c));
        }
        if (auto* o = RuleAs<CFlatParser::LogicalOrExpressionContext>(node))
        {
            const auto operands = operatorlevel::Operands(o);
            if (operands.size() == 1) return FoldCompileTimeInt(compiler, operands[0]);
            bool allKnownFalse = true;
            for (auto* op : operands)
            {
                auto v = FoldCompileTimeInt(compiler, op);
                if (v && *v != 0) return FoldTyped((int64_t)1);
                if (!v) allKnownFalse = false;
            }
            return FoldTyped(allKnownFalse ? std::optional<int64_t>(0) : std::nullopt);
        }
        if (auto* a = RuleAs<CFlatParser::LogicalAndExpressionContext>(node))
        {
            const auto operands = operatorlevel::Operands(a);
            if (operands.size() == 1) return FoldCompileTimeInt(compiler, operands[0]);
            bool allKnownTrue = true;
            for (auto* op : operands)
            {
                auto v = FoldCompileTimeInt(compiler, op);
                if (v && *v == 0) return FoldTyped((int64_t)0);
                if (!v) allKnownTrue = false;
            }
            return FoldTyped(allKnownTrue ? std::optional<int64_t>(1) : std::nullopt);
        }
        if (auto* e = RuleAs<CFlatParser::ExpressionContext>(node))
            return FoldCompileTimeInt(compiler, e->assignmentExpression());
        if (auto* asn = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
        {
            if (asn->conditionalExpression() != nullptr)
                return FoldCompileTimeInt(compiler, asn->conditionalExpression());
            return std::nullopt;  // an actual assignment is not a constant
        }
        return FoldCompileTimeIntLeaf(compiler, node);
    }

namespace {
struct StaticPathSegment
{
    std::string Name;
    CFlatParser::GenericTypeParametersContext* TypeArgs = nullptr;
};

static bool ResolveStaticPathTypeArgs(LLVMBackend* compiler,
    CFlatParser::GenericTypeParametersContext* params, std::vector<std::string>& args)
{
    if (params == nullptr) return true;
    for (auto* entry : params->typeParameterList()->typeParameterEntry())
    {
        if (entry->shiftExpression() != nullptr && entry->typeSpecifier() == nullptr)
        {
            auto value = FoldCompileTimeIntWide(compiler, entry->shiftExpression());
            if (!value) return false;
            args.push_back(std::to_string(*value));
            continue;
        }
        auto* typeSpec = entry->typeSpecifier();
        if (typeSpec == nullptr || typeSpec->memberTypeSpecifier() != nullptr
            || entry->pointer() != nullptr || entry->arrayTypeSuffix() != nullptr)
            return false;
        std::string genericBase;
        if (auto* generic = GenericSpecOf(typeSpec, genericBase))
        {
            std::vector<std::string> innerArgs;
            if (!ResolveStaticPathTypeArgs(compiler, generic, innerArgs)) return false;
            genericBase = compiler->ResolveQualifiedName(genericBase);
            compiler->CompleteCxxTemplateTypeArgs(genericBase, innerArgs);
            std::string cxxError;
            const std::string candidate = MangleGenericInstance(*compiler, genericBase, innerArgs);
            if (!compiler->TryRequestCxxType(genericBase, innerArgs, candidate, cxxError)) return false;
            args.push_back(compiler->ResolveTypeAlias(candidate));
            continue;
        }
        PrimitiveTypeError error;
        std::string typeName = CanonicalTemplateTypeArgument(entry, &error);
        if (HasPrimitiveTypeError(error) || typeName.empty()) return false;
        typeName = compiler->ResolveTypeAlias(compiler->ResolveQualifiedName(typeName));
        args.push_back(std::move(typeName));
    }
    return true;
}

static bool RequestStaticPathTemplate(LLVMBackend* compiler, const std::string& baseName,
    CFlatParser::GenericTypeParametersContext* params, std::string& owner)
{
    std::vector<std::string> args;
    if (!ResolveStaticPathTypeArgs(compiler, params, args)) return false;
    const std::string base = compiler->ResolveQualifiedName(baseName);
    compiler->CompleteCxxTemplateTypeArgs(base, args);
    const std::string candidate = MangleGenericInstance(*compiler, base, args);
    std::string cxxError;
    if (!compiler->TryRequestCxxType(base, args, candidate, cxxError)) return false;
    owner = compiler->ResolveTypeAlias(candidate);
    return compiler->IsImportedCxxTypeRegistered(owner);
}

static bool RequestStaticPathMemberTemplate(LLVMBackend* compiler, const std::string& parent,
    const StaticPathSegment& segment, std::string& owner)
{
    std::vector<std::string> args;
    if (!ResolveStaticPathTypeArgs(compiler, segment.TypeArgs, args)) return false;
    const std::string base = parent + "." + segment.Name;
    compiler->CompleteCxxTemplateTypeArgs(base, args);
    const std::string candidate = MangleGenericInstance(*compiler, base, args);
    std::string cxxError;
    if (!compiler->TryRequestCxxMemberTemplateType(parent, segment.Name, args, candidate, cxxError))
        return false;
    owner = compiler->ResolveTypeAlias(candidate);
    return compiler->IsImportedCxxTypeRegistered(owner);
}

static StaticMemberFoldResult ResolveStaticPath(LLVMBackend* compiler, const std::string& root,
    CFlatParser::GenericTypeParametersContext* rootArgs,
    const std::vector<StaticPathSegment>& segments, const std::string& shadowName)
{
    StaticMemberFoldResult result;
    if (compiler == nullptr || root.empty() || segments.empty()
        || segments.back().TypeArgs != nullptr || NamesVisibleVariable(compiler, shadowName))
        return result;

    std::string owner;
    std::string prefix = compiler->ResolveQualifiedName(root);
    if (rootArgs != nullptr)
    {
        if (!RequestStaticPathTemplate(compiler, prefix, rootArgs, owner)) return result;
        prefix.clear();
    }
    else
    {
        const std::string aliased = compiler->ResolveTypeAlias(prefix);
        if (compiler->IsImportedCxxTypeRegistered(aliased))
        {
            owner = aliased;
            prefix.clear();
        }
    }

    for (size_t i = 0; i + 1 < segments.size(); ++i)
    {
        const auto& segment = segments[i];
        if (segment.TypeArgs != nullptr)
        {
            std::string nested;
            const bool resolved = owner.empty()
                ? RequestStaticPathTemplate(compiler,
                    prefix.empty() ? segment.Name : prefix + "." + segment.Name,
                    segment.TypeArgs, nested)
                : RequestStaticPathMemberTemplate(compiler, owner, segment, nested);
            if (!resolved) return result;
            owner = std::move(nested);
            prefix.clear();
            continue;
        }
        if (owner.empty())
        {
            prefix += (prefix.empty() ? "" : ".") + segment.Name;
            const std::string aliased = compiler->ResolveTypeAlias(prefix);
            if (compiler->IsImportedCxxTypeRegistered(aliased)) owner = aliased;
            continue;
        }
        LLVMBackend::MemberTypeResult memberResult = LLVMBackend::MemberTypeResult::NotARecord;
        const std::string nested = compiler->ResolveMemberType(owner, segment.Name, memberResult);
        if (nested.empty()) return result;
        owner = compiler->ResolveTypeAlias(nested);
        if (!compiler->IsImportedCxxTypeRegistered(owner)) return result;
    }

    if (owner.empty())
    {
        owner = compiler->ResolveTypeAlias(prefix);
        if (!compiler->IsImportedCxxTypeRegistered(owner))
        {
            std::string cxxError;
            const std::string candidate = prefix;
            if (!compiler->TryRequestCxxType(candidate, {}, candidate, cxxError)) return result;
            owner = compiler->ResolveTypeAlias(candidate);
        }
    }
    if (!compiler->IsImportedCxxTypeRegistered(owner)) return result;

    int64_t value = 0;
    const auto status = compiler->LookupCxxStaticDataValue(owner, segments.back().Name, value);
    if (status == LLVMBackend::CxxStaticDataValueStatus::NotFound) return result;
    result.Found = true;
    result.Accessible = status != LLVMBackend::CxxStaticDataValueStatus::Inaccessible;
    result.IsIntegerConstant = status == LLVMBackend::CxxStaticDataValueStatus::IntegerConstant;
    result.IsUnsigned = result.IsIntegerConstant
        && compiler->CxxStaticDataIsUnsigned(owner, segments.back().Name, &result.TypeName);
    result.Value = value;
    return result;
}
}

antlr4::ParserRuleContext* CxxStaticMemberArgSpelling(CFlatParser::TypeSpecifierContext* typeSpec)
{
    if (typeSpec == nullptr) return nullptr;
    if (typeSpec->memberTypeSpecifier() != nullptr) return typeSpec->memberTypeSpecifier();
    return typeSpec->qualifiedGenericIdentifier();
}

std::string CxxStaticMemberArgName(antlr4::ParserRuleContext* spelling)
{
    if (auto* member = RuleAs<CFlatParser::MemberTypeSpecifierContext>(spelling))
        return member->memberTypeMember().back()->memberNameToken()->getText();
    auto* qualified = RuleAs<CFlatParser::QualifiedGenericIdentifierContext>(spelling);
    return qualified != nullptr ? qualified->memberNameToken().back()->getText() : std::string{};
}

StaticMemberFoldResult ResolveCxxStaticMemberPath(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    if (compiler == nullptr || node == nullptr) return {};
    if (auto* memberType = RuleAs<CFlatParser::MemberTypeSpecifierContext>(node))
    {
        auto* ownerCtx = memberType->memberTypeOwner();
        if (ownerCtx == nullptr || ownerCtx->Identifier() == nullptr) return {};
        std::string root = ownerCtx->Identifier()->getText();
        for (auto* part : ownerCtx->memberNameToken()) root += "." + part->getText();
        std::vector<StaticPathSegment> segments;
        for (auto* member : memberType->memberTypeMember())
            segments.push_back({ member->memberNameToken()->getText(), member->genericTypeParameters() });
        return ResolveStaticPath(compiler, root, ownerCtx->genericTypeParameters(), segments,
                                 ownerCtx->Identifier()->getText());
    }
    if (auto* qualified = RuleAs<CFlatParser::QualifiedGenericIdentifierContext>(node))
    {
        // `Alias.kind` / `ns.Owner.kind`: the qualified-type shape with no type args on the path.
        auto members = qualified->memberNameToken();
        if (qualified->Identifier() == nullptr || qualified->genericTypeParameters() != nullptr
            || members.empty())
            return {};
        std::string root = qualified->Identifier()->getText();
        for (size_t i = 0; i + 1 < members.size(); ++i) root += "." + members[i]->getText();
        // A cached anonymous-class lead may need a type request before its static member is known.
        // CFlat namespace paths stay outside that request path.
        const std::string target = compiler->ResolveTypeAlias(compiler->ResolveQualifiedName(root));
        if (!compiler->IsImportedCxxTypeRegistered(target))
        {
            if (!compiler->IsCxxAnonymousNamespaceClassName(root)) return {};
            std::string cxxError;
            if (!compiler->TryRequestCxxType(root, {}, root, cxxError)) return {};
        }
        const std::string resolvedTarget = compiler->ResolveTypeAlias(
            compiler->ResolveQualifiedName(root));
        if (!compiler->IsImportedCxxTypeRegistered(resolvedTarget)) return {};
        const std::vector<StaticPathSegment> segments{ { members.back()->getText(), nullptr } };
        return ResolveStaticPath(compiler, root, nullptr, segments, qualified->Identifier()->getText());
    }
    auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
    auto* primary = postfix != nullptr ? postfix->primaryExpression() : nullptr;
    auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
    if (postfix == nullptr || generic == nullptr || generic->Identifier() == nullptr) return {};
    std::vector<StaticPathSegment> segments;
    for (size_t i = 1; i < postfix->children.size();)
    {
        auto* op = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
        if (op == nullptr || op->getText() != "." || i + 1 >= postfix->children.size()) return {};
        auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i + 1]);
        if (member == nullptr) return {};
        CFlatParser::GenericTypeParametersContext* args = nullptr;
        size_t next = i + 2;
        if (next < postfix->children.size())
            args = RuleAs<CFlatParser::GenericTypeParametersContext>(postfix->children[next]);
        if (args != nullptr) ++next;
        segments.push_back({ member->getText(), args });
        i = next;
    }
    return ResolveStaticPath(compiler, generic->Identifier()->getText(),
        generic->genericTypeParameters(), segments, generic->Identifier()->getText());
}

static std::optional<LLVMBackend::TypeAndValue> ScanTimeGlobalVariableType(
    LLVMBackend* compiler, const std::string& name)
{
    if (compiler == nullptr || name.empty()) return std::nullopt;
    const std::string resolved = compiler->ResolveQualifiedName(name);
    if (auto scanType = compiler->GetScanTimeGlobalVariableType(resolved)) return scanType;
    auto global = compiler->GetGlobalVariableNV(resolved);
    if (global.Storage != nullptr || !global.TypeAndValue.TypeName.empty())
        return global.TypeAndValue;
    if (resolved != name)
    {
        if (auto scanType = compiler->GetScanTimeGlobalVariableType(name)) return scanType;
        global = compiler->GetGlobalVariableNV(name);
        if (global.Storage != nullptr || !global.TypeAndValue.TypeName.empty())
            return global.TypeAndValue;
    }
    return std::nullopt;
}

static std::optional<LLVMBackend::TypeAndValue> ScanTimeEnclosingFieldType(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node, const std::string& name)
{
    for (auto* parent = node; parent != nullptr; parent = parent->parent)
    {
        std::vector<CFlatParser::AggregateMemberContext*> members;
        if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(parent))
            members = structure->aggregateMember();
        else if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(parent))
            members = classDefinition->aggregateMember();
        else
            continue;
        for (auto* member : members)
        {
            auto* declaration = member->declaration();
            auto* list = declaration != nullptr ? declaration->initDeclaratorList() : nullptr;
            if (list == nullptr) continue;
            for (auto* item : list->initDeclarator())
                if (item->declarator() != nullptr
                    && getDirectDeclName(item->declarator()->directDeclarator()) == name)
            {
                LLVMBackend::ScanTimeVariableTypeScopeGuard scope(compiler);
                SeedScanTimeLocalVariableTypes(compiler, declaration);
                return compiler->GetScanTimeVariableType(name);
            }
        }
        return std::nullopt;
    }
    return std::nullopt;
}

static void ResolveScanTimeAggregateTypeParameter(LLVMBackend* compiler,
    antlr4::tree::ParseTree* node, LLVMBackend::TypeAndValue& type)
{
    if (compiler == nullptr || node == nullptr || type.TypeName.empty()) return;
    for (auto* parent = node; parent != nullptr; parent = parent->parent)
    {
        if (RuleAs<CFlatParser::StructDefinitionContext>(parent) == nullptr
            && RuleAs<CFlatParser::ClassDefinitionContext>(parent) == nullptr) continue;
        auto thisValue = compiler->GetThisPointer();
        std::string concreteName = thisValue.TypeAndValue.TypeName;
        if (concreteName.empty()) return;
        std::string argument;
        if (compiler->TryGetScanTimeGenericTypeArgument(concreteName, type.TypeName, argument))
            type.TypeName = std::move(argument);
        return;
    }
}

// Locals of the enclosing blocks, from the declarations that precede the operand's block item. The
// ForwardRefScanner resolves type arguments before any block is walked, so the scan-time scope is
// empty there; this rebuilds the visible locals from the tree, innermost block first.
static std::optional<LLVMBackend::TypeAndValue> ScanTimeEnclosingLocalType(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node, const std::string& name)
{
    for (auto* parent = node; parent != nullptr; parent = parent->parent)
    {
        if (RuleAs<CFlatParser::FunctionDefinitionContext>(parent) != nullptr) break;
        auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(parent);
        if (compound == nullptr || compound->blockItemList() == nullptr) continue;
        auto* items = compound->blockItemList();
        antlr4::tree::ParseTree* current = node;
        while (current != nullptr && current->parent != items) current = current->parent;
        if (current == nullptr) continue;
        for (auto* item : items->blockItem())
        {
            if (static_cast<antlr4::tree::ParseTree*>(item) == current) break;
            auto* declaration = item->declaration();
            auto* list = declaration != nullptr ? declaration->initDeclaratorList() : nullptr;
            if (list == nullptr) continue;
            for (auto* init : list->initDeclarator())
                if (init->declarator() != nullptr
                    && getDirectDeclName(init->declarator()->directDeclarator()) == name)
            {
                LLVMBackend::ScanTimeVariableTypeScopeGuard scope(compiler);
                SeedScanTimeLocalVariableTypes(compiler, declaration);
                return compiler->GetScanTimeVariableType(name);
            }
        }
    }
    return std::nullopt;
}

static std::optional<LLVMBackend::TypeAndValue> ScanTimeEnclosingParameterType(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node, const std::string& name)
{
    for (auto* parent = node; parent != nullptr; parent = parent->parent)
    {
        auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(parent);
        if (function == nullptr) continue;
        auto* params = function->parameterTypeList();
        auto* list = params != nullptr ? params->parameterList() : nullptr;
        if (list == nullptr) return std::nullopt;
        for (auto* parameter : list->parameterDeclaration())
        {
            auto* declarator = parameter->declarator();
            if (declarator == nullptr || declarator->directDeclarator() == nullptr
                || getDirectDeclName(declarator->directDeclarator()) != name)
                continue;
            auto* specs = parameter->declarationSpecifiers();
            auto* lastSpec = specs != nullptr
                ? LastDeclarationTypeSpecifier(specs->declarationSpecifier()) : nullptr;
            if (lastSpec == nullptr || lastSpec->typeSpecifier() == nullptr) return std::nullopt;
            std::string base = CanonicalTypeSpecifierText(lastSpec->typeSpecifier());
            base = compiler->ResolveTypeAlias(compiler->ResolveQualifiedName(base));
            LLVMBackend::TypeAndValue type{ .TypeName = base };
            for (auto* spec : specs->declarationSpecifier())
                if (spec->pointer() != nullptr) type.Pointer = true;
            if (auto* dimSpec = ArrayDimsOf(lastSpec); dimSpec != nullptr)
            {
                auto dimensions = dimSpec->assignmentExpression();
                if (dimensions.empty())
                {
                    type.IsArrayView = true;
                    type.Pointer = true;
                }
                else
                {
                    std::vector<uint64_t> extents;
                    for (auto* dimension : dimensions)
                    {
                        auto folded = FoldCompileTimeIntWide(compiler, dimension);
                        if (!folded || *folded <= 0) return std::nullopt;
                        extents.push_back(static_cast<uint64_t>(*folded));
                    }
                    type.ConstArraySize = extents.front();
                    if (extents.size() > 1)
                        type.Rare.mut().ConstInnerDimensions.assign(extents.begin() + 1, extents.end());
                }
            }
            ResolveScanTimeAggregateTypeParameter(compiler, node, type);
            if (!type.Pointer && compiler->IsDataStructure(compiler->ResolveTypeAlias(type.TypeName)))
            {
                std::vector<std::string> inProgress;
                if (!compiler->ScannedAggregateLayout(compiler->ResolveTypeAlias(type.TypeName), inProgress))
                    return std::nullopt;
            }
            return type;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

static std::optional<LLVMBackend::TypeAndValue> ScanTimeVariableType(
    LLVMBackend* compiler, const std::string& name, antlr4::tree::ParseTree* node = nullptr)
{
    if (compiler == nullptr || name.empty()) return std::nullopt;
    if (gValueArgScanPhase)
        if (auto scanType = compiler->GetScanTimeVariableType(name))
        {
            auto type = *scanType;
            ResolveScanTimeAggregateTypeParameter(compiler, node, type);
            return type;
        }
    auto local = compiler->GetScopedLocalOrArgument(name);
    if (local.Storage != nullptr || !local.TypeAndValue.TypeName.empty())
    {
        auto type = local.TypeAndValue;
        ResolveScanTimeAggregateTypeParameter(compiler, node, type);
        return type;
    }
    auto argument = compiler->GetFunctionArgument(name);
    if (argument.GetValue() != nullptr || !argument.TypeAndValue.TypeName.empty())
    {
        auto type = argument.TypeAndValue;
        ResolveScanTimeAggregateTypeParameter(compiler, node, type);
        return type;
    }
    if (name == "this")
    {
        auto thisValue = compiler->GetThisPointer();
        if (!thisValue.TypeAndValue.TypeName.empty()) return thisValue.TypeAndValue;
    }
    if (auto local = ScanTimeEnclosingLocalType(compiler, node, name))
    {
        ResolveScanTimeAggregateTypeParameter(compiler, node, *local);
        return local;
    }
    if (auto parameter = ScanTimeEnclosingParameterType(compiler, node, name))
        return parameter;
    const LLVMBackend::StructData* owner = nullptr;
    int fieldIndex = -1;
    if (compiler->FindImplicitThisField(name, &owner, &fieldIndex) != nullptr)
    {
        if (owner == nullptr || fieldIndex < 0
            || static_cast<size_t>(fieldIndex) >= owner->StructFields.size())
            return std::nullopt;
        return static_cast<const LLVMBackend::TypeAndValue&>(owner->StructFields[fieldIndex]);
    }
    if (auto* shared = compiler->FindSharedStatic(
            compiler->LexicalSharedStaticOwner(SharedStaticOwnerAt(compiler, node), name), name))
        return static_cast<const LLVMBackend::TypeAndValue&>(*shared);
    if (auto field = ScanTimeEnclosingFieldType(compiler, node, name)) return field;
    if (auto scanType = compiler->GetScanTimeVariableType(name))
    {
        auto type = *scanType;
        ResolveScanTimeAggregateTypeParameter(compiler, node, type);
        return type;
    }
    return ScanTimeGlobalVariableType(compiler, name);
}

// Sizes of sized object operands, per sizeof node, recorded by the ForwardRefScanner value-argument fold.
// The main pass folds a sizeof object only when the scanner folded the same node to the same size, so
// a generic instantiation is never registered for a size the scanner did not see. Cleared per file.
static thread_local std::unordered_map<const antlr4::tree::ParseTree*, int64_t> gScannerSizeofFolds;
void ClearScannerSizeofFolds()
{
    gScannerSizeofFolds.clear();
}

static std::optional<int64_t> AgreeSizeofObjectFold(const antlr4::tree::ParseTree* node,
    std::optional<int64_t> value)
{
    if (!value || !gValueArgFoldMode) return value;
    if (gValueArgScanPhase)
    {
        gScannerSizeofFolds[node] = *value;
        return value;
    }
    auto it = gScannerSizeofFolds.find(node);
    if (it == gScannerSizeofFolds.end() || it->second != *value) return std::nullopt;
    return value;
}

// One `[]` step on a fixed array: the element type, with the next inner dimension promoted.
static bool ScanTimeStepArrayIndex(LLVMBackend::TypeAndValue& type)
{
    if (type.IsArrayView || (type.ConstArraySize == 0 && type.AliasArraySize == 0)) return false;
    if (type.ConstArraySize != 0)
    {
        type.ConstArraySize = type.Rare.get().ConstInnerDimensions.empty()
            ? 0 : type.Rare.get().ConstInnerDimensions.front();
        if (!type.Rare.get().ConstInnerDimensions.empty())
            type.Rare.mut().ConstInnerDimensions.erase(type.Rare.get().ConstInnerDimensions.begin());
    }
    else
    {
        type.ConstArraySize = type.Rare.get().AliasInnerDims.empty()
            ? 0 : type.Rare.get().AliasInnerDims.front();
        type.AliasArraySize = 0;
        if (!type.Rare.get().AliasInnerDims.empty())
            type.Rare.mut().AliasInnerDims.erase(type.Rare.get().AliasInnerDims.begin());
    }
    return true;
}

static std::optional<LLVMBackend::TypeAndValue> ScanTimeAggregateFieldType(
    LLVMBackend* compiler, const LLVMBackend::TypeAndValue& owner, const std::string& name)
{
    if (compiler == nullptr || owner.TypeName.empty()) return std::nullopt;
    const std::string typeName = compiler->ResolveTypeAlias(owner.TypeName);
    auto structure = compiler->GetDataStructure(typeName);
    for (const auto& field : structure.StructFields)
        if (field.VariableName == name) return static_cast<const LLVMBackend::TypeAndValue&>(field);
    if (auto* shared = compiler->FindSharedStatic(typeName, name))
        return static_cast<const LLVMBackend::TypeAndValue&>(*shared);
    auto scanned = compiler->scannedAggregates_.find(typeName);
    if (scanned == compiler->scannedAggregates_.end()) return std::nullopt;
    for (const auto& field : scanned->second.Members)
        if (field.VariableName == name) return static_cast<const LLVMBackend::TypeAndValue&>(field);
    return std::nullopt;
}

static std::optional<LLVMBackend::TypeAndValue> ScanTimeCountofOperandType(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return std::nullopt;
    if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
    {
        auto* primary = postfix->primaryExpression();
        if (primary == nullptr) return std::nullopt;
        if (primary->expression() != nullptr)
        {
            if (postfix->children.size() != 1) return std::nullopt;
            return ScanTimeCountofOperandType(compiler, primary->expression());
        }
        LLVMBackend::TypeAndValue type;
        if (auto* generic = primary->genericIdentifier(); generic != nullptr
            && generic->Identifier() != nullptr)
        {
            const std::string baseName = generic->Identifier()->getText();
            auto resolved = ScanTimeVariableType(compiler, baseName, primary);
            if (!resolved)
            {
                std::string qualifiedName = baseName;
                bool hasMember = false;
                bool isQualifiedPath = true;
                const auto& children = postfix->children;
                for (size_t i = 1; i < children.size();)
                {
                    auto* dot = TreeAs<antlr4::tree::TerminalNode>(children[i]);
                    auto* member = i + 1 < children.size()
                        ? RuleAs<CFlatParser::MemberNameTokenContext>(children[i + 1]) : nullptr;
                    if (dot == nullptr || dot->getSymbol()->getType() != CFlatParser::Dot
                        || member == nullptr)
                    {
                        isQualifiedPath = false;
                        break;
                    }
                    qualifiedName += "." + member->getText();
                    hasMember = true;
                    i += 2;
                }
                if (isQualifiedPath && hasMember)
                    return ScanTimeGlobalVariableType(compiler, qualifiedName);
                return std::nullopt;
            }
            type = std::move(*resolved);
        }
        else return std::nullopt;

        const auto& children = postfix->children;
        for (size_t i = 1; i < children.size(); ++i)
        {
            auto* terminal = TreeAs<antlr4::tree::TerminalNode>(children[i]);
            if (terminal == nullptr) return std::nullopt;
            const std::string suffix = terminal->getText();
            if (suffix == "[" && i + 2 < children.size()
                && RuleAs<CFlatParser::ExpressionContext>(children[i + 1]) != nullptr
                && children[i + 2]->getText() == "]")
            {
                if (!ScanTimeStepArrayIndex(type)) return std::nullopt;
                i += 2;
                continue;
            }
            if ((suffix == "." || suffix == "->") && i + 1 < children.size())
            {
                auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(children[i + 1]);
                if (member == nullptr) return std::nullopt;
                const std::string owner = compiler->ResolveTypeAlias(type.TypeName);
                auto structure = compiler->GetDataStructure(owner);
                if (structure.StructType == nullptr)
                    structure = compiler->GetDataStructure(type.TypeName);
                if (structure.StructType == nullptr) return std::nullopt;
                bool matched = false;
                for (const auto& field : structure.StructFields)
                    if (field.VariableName == member->getText())
                    {
                        type = static_cast<const LLVMBackend::TypeAndValue&>(field);
                        matched = true;
                        break;
                    }
                if (!matched) return std::nullopt;
                ++i;
                continue;
            }
            return std::nullopt;
        }
        return type;
    }
    auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
    if (rule != nullptr && rule->children.size() == 1)
        return ScanTimeCountofOperandType(compiler, rule->children.front());
    return std::nullopt;
}

static std::optional<int64_t> FoldScanTimeCountof(
    LLVMBackend* compiler, CFlatParser::PostfixExpressionContext* call)
{
    if (compiler == nullptr || call == nullptr || call->children.size() != 4
        || call->primaryExpression() == nullptr
        || call->primaryExpression()->genericIdentifier() == nullptr
        || call->primaryExpression()->genericIdentifier()->Identifier() == nullptr
        || call->primaryExpression()->genericIdentifier()->Identifier()->getText() != "countof"
        || call->argumentExpressionList().size() != 1)
        return std::nullopt;

    auto local = compiler->GetScopedLocalOrArgument("countof");
    auto argument = compiler->GetFunctionArgument("countof");
    if (local.Storage != nullptr || !local.TypeAndValue.TypeName.empty()
        || argument.GetValue() != nullptr || !argument.TypeAndValue.TypeName.empty()
        || compiler->HasMemberVariable("countof", SharedStaticOwnerAt(compiler, call)))
        return std::nullopt;
    const std::string resolvedName = compiler->ResolveQualifiedName("countof");
    auto global = compiler->GetGlobalVariableNV(resolvedName);
    if (global.Storage != nullptr || !global.TypeAndValue.TypeName.empty()) return std::nullopt;
    if (compiler->GetScanTimeGlobalVariableType(resolvedName)
        || compiler->GetScanTimeVariableType("countof")
        || compiler->GetScanTimeGlobalVariableType("countof"))
        return std::nullopt;
    const std::string genericBase = compiler->ResolveGenericFunctionBase(resolvedName);
    if (compiler->GetFunction(resolvedName) != nullptr
        || compiler->GetReturnBlock(resolvedName) != nullptr
        || compiler->IsGenericFunctionKeyInNamespace(genericBase, compiler->GetCurrentNamespace()))
        return std::nullopt;

    const auto* currentFunction = compiler->GetCurrentFunctionSymbol();
    if (currentFunction != nullptr && currentFunction->IsMethod
        && !currentFunction->Parameters.empty())
    {
        const std::string owner = compiler->ResolveTypeAlias(currentFunction->Parameters.front().TypeName);
        if (compiler->GetFunction(owner + ".countof") != nullptr
            || compiler->IsGenericFunctionKeyInNamespace(owner + ".countof", compiler->GetCurrentNamespace()))
            return std::nullopt;
    }

    auto args = call->argumentExpressionList(0)->argumentNamedExpression();
    if (args.size() != 1 || args[0]->assignmentExpression() == nullptr)
        return std::nullopt;
    auto type = ScanTimeCountofOperandType(compiler, args[0]->assignmentExpression());
    if (!type) return std::nullopt;
    const uint64_t extent = type->ConstArraySize != 0
        ? type->ConstArraySize : type->AliasArraySize;
    if (extent == 0 || type->IsArrayView || type->IsUnique
        || compiler->IsCoreUniqueType(type->TypeName)
        || compiler->IsCoreUniqueType(compiler->ResolveTypeAlias(type->TypeName)))
        return std::nullopt;
    return extent <= INT64_MAX ? std::optional<int64_t>(static_cast<int64_t>(extent)) : std::nullopt;
}

// `sizeof expr` over an object whose size is fixed at compile time: a primitive, a pointer, or a
// fixed (nested) array of those. Structs and anything else stay undecidable.
// `sizeof(a.b)` parses as a qualified type name; resolve the object path it spells (a local or global
// head, then struct fields). A generic or abstract form is not an object path.
// `sizeof(src[0])` parses as a type name whose abstract declarator is the index. When the head names an
// object (not a type), the suffix is element indexing; an unsized or pointer suffix is a type, not an object.
static std::optional<LLVMBackend::TypeAndValue> ScanTimeIndexedTypeNameObjectType(
    LLVMBackend* compiler, CFlatParser::TypeNameContext* typeName)
{
    auto* abstractDecl = typeName->abstractDeclarator();
    if (abstractDecl->pointer() != nullptr || abstractDecl->arrayTypeSuffix() == nullptr
        || abstractDecl->arrayTypeSuffix()->arrayPtrSuffix() != nullptr) return std::nullopt;
    auto* dimSpec = ArrayDimsOf(abstractDecl);
    if (dimSpec == nullptr || dimSpec->assignmentExpression().empty()) return std::nullopt;
    for (auto* dim : dimSpec->assignmentExpression())
        if (dim == nullptr) return std::nullopt;
    if (typeName->specifierQualifierList() == nullptr
        || typeName->specifierQualifierList()->typeQualifier() != nullptr
        || typeName->specifierQualifierList()->typeSpecifier().size() != 1)
        return std::nullopt;
    auto* spec = typeName->specifierQualifierList()->typeSpecifier(0);
    // A bare name is a genericIdentifier; a dotted path (`q.a[0]`) is a qualifiedGenericIdentifier.
    std::string head;
    std::vector<CFlatParser::MemberNameTokenContext*> members;
    if (auto* gid = spec->genericIdentifier(); gid != nullptr && gid->Identifier() != nullptr)
    {
        if (gid->genericTypeParameters() != nullptr) return std::nullopt;
        head = gid->Identifier()->getText();
    }
    else if (auto* qgid = spec->qualifiedGenericIdentifier(); qgid != nullptr
        && qgid->genericTypeParameters() == nullptr && qgid->Identifier() != nullptr)
    {
        head = qgid->Identifier()->getText();
        members = qgid->memberNameToken();
    }
    else return std::nullopt;
    if (compiler->IsKnownTypeName(head) || compiler->AnyGenericTypeTemplateNamed(head)) return std::nullopt;
    auto object = ScanTimeVariableType(compiler, head, typeName);
    if (!object) return std::nullopt;
    for (auto* member : members)
    {
        auto field = ScanTimeAggregateFieldType(compiler, *object, member->getText());
        if (!field) return std::nullopt;
        *object = std::move(*field);
    }
    for (size_t i = 0; i < dimSpec->assignmentExpression().size(); ++i)
        if (!ScanTimeStepArrayIndex(*object)) return std::nullopt;
    return object;
}

static std::optional<LLVMBackend::TypeAndValue> ScanTimeQualifiedTypeNameObjectType(
    LLVMBackend* compiler, CFlatParser::TypeNameContext* typeName)
{
    if (compiler != nullptr && typeName != nullptr && typeName->abstractDeclarator() != nullptr)
        return ScanTimeIndexedTypeNameObjectType(compiler, typeName);
    if (compiler == nullptr || typeName == nullptr
        || typeName->specifierQualifierList() == nullptr
        || typeName->specifierQualifierList()->typeQualifier() != nullptr
        || typeName->specifierQualifierList()->typeSpecifier().size() != 1)
        return std::nullopt;
    auto* qgid = typeName->specifierQualifierList()->typeSpecifier(0)->qualifiedGenericIdentifier();
    if (qgid == nullptr || qgid->genericTypeParameters() != nullptr || qgid->Identifier() == nullptr)
        return std::nullopt;
    const std::string head = qgid->Identifier()->getText();
    auto resolved = ScanTimeVariableType(compiler, head, typeName);
    if (!resolved)
    {
        std::string qualifiedName = head;
        for (auto* member : qgid->memberNameToken()) qualifiedName += "." + member->getText();
        return ScanTimeGlobalVariableType(compiler, qualifiedName);
    }
    LLVMBackend::TypeAndValue type = std::move(*resolved);
    for (auto* member : qgid->memberNameToken())
    {
        const std::string owner = compiler->ResolveTypeAlias(type.TypeName);
        auto field = ScanTimeAggregateFieldType(compiler, type, member->getText());
        if (!field) return std::nullopt;
        type = std::move(*field);
    }
    return type;
}

static std::optional<int64_t> FoldScanTimeSizeofObjectType(
    LLVMBackend* compiler, const std::optional<LLVMBackend::TypeAndValue>& type)
{
    if (compiler == nullptr || !type) return std::nullopt;
    if (type->IsUnique || type->IsSimd || type->IsCxxRef()
        || type->IsFunctionPointer || type->IsInterface || type->IsInterfacePointer
        || compiler->IsCoreUniqueType(type->TypeName)
        || compiler->IsCoreUniqueType(compiler->ResolveTypeAlias(type->TypeName)))
        return std::nullopt;
    int64_t elementBytes = 0;
    const bool hasTypeSize = compiler->TryGetScanTimeTypeSize(
        type->Pointer ? type->TypeName + "*" : type->TypeName, elementBytes);
    if (!type->Pointer && !type->ElemPointer && !type->TypeName.empty())
    {
        std::vector<std::string> inProgress;
        auto layout = compiler->ScannedAggregateLayout(compiler->ResolveTypeAlias(type->TypeName), inProgress);
        if (layout)
        {
            if (layout->Size > static_cast<uint64_t>(INT64_MAX)) return std::nullopt;
            elementBytes = static_cast<int64_t>(layout->Size);
        }
        else if (!hasTypeSize) return std::nullopt;
    }
    else if (!hasTypeSize) return std::nullopt;
    const bool isArray = type->ConstArraySize != 0 || type->AliasArraySize != 0;
    std::vector<uint64_t> dims;
    if (isArray)
    {
        dims.push_back(type->ConstArraySize != 0 ? type->ConstArraySize : type->AliasArraySize);
        const auto& inner = type->ConstArraySize != 0 ? type->Rare.get().ConstInnerDimensions : type->Rare.get().AliasInnerDims;
        dims.insert(dims.end(), inner.begin(), inner.end());
    }
    uint64_t total = static_cast<uint64_t>(elementBytes);
    for (uint64_t dim : dims)
    {
        if (dim == 0 || total > static_cast<uint64_t>(INT64_MAX) / dim) return std::nullopt;
        total *= dim;
    }
    return total <= static_cast<uint64_t>(INT64_MAX) ? std::optional<int64_t>(static_cast<int64_t>(total))
                                                     : std::nullopt;
}

bool HasUnfoldableCountofCall(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return false;
    if (auto* call = RuleAs<CFlatParser::PostfixExpressionContext>(node))
    {
        auto* primary = call->primaryExpression();
        auto* identifier = primary != nullptr && primary->genericIdentifier() != nullptr
            ? primary->genericIdentifier()->Identifier() : nullptr;
        if (identifier != nullptr && identifier->getText() == "countof"
            && call->children.size() == 4 && call->argumentExpressionList().size() == 1
            && !FoldScanTimeCountof(compiler, call))
            return true;
    }
    for (auto* child : node->children)
        if (HasUnfoldableCountofCall(compiler, child)) return true;
    return false;
}

void SeedScanTimeLocalVariableTypes(
    LLVMBackend* compiler, CFlatParser::DeclarationContext* declaration)
{
    if (compiler == nullptr || declaration == nullptr) return;
    auto* specs = declaration->declarationSpecifiers();
    auto* initList = declaration->initDeclaratorList();
    auto* lastSpec = specs != nullptr
        ? LastDeclarationTypeSpecifier(specs->declarationSpecifier()) : nullptr;
    if (specs == nullptr || initList == nullptr || lastSpec == nullptr
        || lastSpec->typeSpecifier() == nullptr)
        return;

    std::string baseName = CanonicalTypeSpecifierText(lastSpec->typeSpecifier());
    baseName = compiler->ResolveQualifiedName(baseName);
    std::string aliasBase = compiler->ResolveTypeAlias(baseName);
    std::vector<uint64_t> aliasDims;
    PeelAliasArrayDims(aliasBase, aliasDims);

    LLVMBackend::TypeAndValue value{ .TypeName = aliasBase };
    value.IsUnique = HasSoftDeclarationSpecifier(specs, "unique");
    for (auto* spec : specs->declarationSpecifier())
    {
        if (spec->pointer() != nullptr) value.Pointer = true;
    }
    if (auto* dimSpec = ArrayDimsOf(lastSpec); dimSpec != nullptr)
    {
        auto dimensions = dimSpec->assignmentExpression();
        if (dimensions.empty())
        {
            value.IsArrayView = true;
            value.Pointer = true;
        }
        else
        {
            std::vector<uint64_t> extents;
            for (auto* dimension : dimensions)
            {
                auto folded = FoldCompileTimeIntWide(compiler, dimension);
                if (!folded || *folded <= 0) return;
                extents.push_back(static_cast<uint64_t>(*folded));
            }
            value.ConstArraySize = extents.front();
            if (extents.size() > 1 || value.Rare.engaged())
                value.Rare.mut().ConstInnerDimensions.assign(extents.begin() + 1, extents.end());
        }
    }
    if (!aliasDims.empty())
    {
        value.AliasArraySize = aliasDims.front();
        if (aliasDims.size() > 1 || value.Rare.engaged())
            value.Rare.mut().AliasInnerDims.assign(aliasDims.begin() + 1, aliasDims.end());
    }

    for (auto* init : initList->initDeclarator())
    {
        auto* declarator = init->declarator();
        auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
        const std::string name = getDirectDeclName(direct);
        if (name.empty()) continue;
        compiler->SetScanTimeVariableType(name, value);
    }
}

static bool LexicalGenericValueParamNamed(CFlatParser::GenericTypeParametersContext* params,
    const std::string& name)
{
    if (params == nullptr || params->typeParameterList() == nullptr) return false;
    for (auto* entry : params->typeParameterList()->typeParameterEntry())
    {
        auto* value = entry->valueParameterDeclaration();
        if (value != nullptr && value->Identifier() != nullptr
            && value->Identifier()->getText() == name)
            return true;
    }
    return false;
}

static bool LexicalGenericValueParamVisible(antlr4::tree::ParseTree* use,
    const std::string& name)
{
    for (auto* node = use; node != nullptr; node = node->parent)
    {
        CFlatParser::GenericTypeParametersContext* params = nullptr;
        if (auto* fn = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
            params = fn->genericTypeParameters();
        else if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(node))
            params = structure->genericTypeParameters();
        if (params != nullptr && LexicalGenericParamNamed(params, name))
            return LexicalGenericValueParamNamed(params, name);
    }
    return false;
}

static bool EnclosingAggregateFieldNamed(antlr4::tree::ParseTree* use,
    const std::string& name)
{
    for (auto* node = use; node != nullptr; node = node->parent)
    {
        std::vector<CFlatParser::AggregateMemberContext*> members;
        if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(node))
            members = structure->aggregateMember();
        else if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(node))
            members = classDefinition->aggregateMember();
        if (members.empty()) continue;
        for (auto* member : members)
        {
            auto* declaration = member->declaration();
            auto* list = declaration != nullptr ? declaration->initDeclaratorList() : nullptr;
            if (list == nullptr) continue;
            for (auto* item : list->initDeclarator())
                if (item->declarator() != nullptr
                    && getDirectDeclName(item->declarator()->directDeclarator()) == name)
                    return true;
        }
        return false;
    }
    return false;
}

// True when a name resolves to a value (local, parameter, implicit-this field, member, or
// global) at this point, so `name.K` is member access, not a namespace-qualified lookup.
static bool QualifierNamesValue(LLVMBackend* compiler, const std::string& name,
    antlr4::tree::ParseTree* use, bool fromScanner)
{
    if (fromScanner && use == nullptr) return true;
    if (compiler->ScopedLocalOrArgumentStorage(name) != nullptr) return true;
    if (compiler->FunctionArgumentValue(name) != nullptr) return true;
    if (compiler->HasMemberVariable(name, SharedStaticOwnerAt(compiler, use))) return true;
    if (compiler->GetMemberVariable(name).Storage != nullptr) return true;
    const std::string resolved = compiler->ResolveQualifiedName(name);
    if (compiler->GlobalVariableStorage(resolved) != nullptr) return true;
    if (compiler->GetScanTimeGlobalVariableType(resolved).has_value()) return true;
    if (EnclosingAggregateFieldNamed(use, name)) return true;

    bool valueBinding = false;
    WalkLexicalBindings(use, name, [&](const LexicalBindingEvent& event) {
        switch (event.Kind)
        {
        case LexicalBindingEventKind::Block:
            valueBinding = event.BlockBinding.Kind == LexicalBlockBindingKind::Value;
            return valueBinding;
        case LexicalBindingEventKind::FunctionParameter:
        case LexicalBindingEventKind::LambdaParameter:
        case LexicalBindingEventKind::CaseBinding:
        case LexicalBindingEventKind::RangeBinding:
        case LexicalBindingEventKind::ForDeclaration:
            valueBinding = true;
            return true;
        case LexicalBindingEventKind::GenericParameter:
            valueBinding = LexicalGenericValueParamVisible(use, name);
            return valueBinding;
        }
        return false;
    });
    return valueBinding;
}

static bool QualifierNamesGenericTypeParam(const std::string& name, antlr4::tree::ParseTree* use)
{
    for (auto* node = use; node != nullptr; node = node->parent)
    {
        CFlatParser::GenericTypeParametersContext* params = nullptr;
        if (auto* fn = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
            params = fn->genericTypeParameters();
        else if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(node))
            params = structure->genericTypeParameters();
        if (params != nullptr && LexicalGenericParamNamed(params, name)
            && !LexicalGenericValueParamNamed(params, name))
            return true;
    }
    return false;
}

// A value parameter of the active instantiation is bound as a compile-time macro (GenericValueMacroScope).
// The lexical walk leaves such a parameter to that binding instead of shadowing it.
static bool InstantiationBindsValueParam(LLVMBackend* compiler, const std::string& name)
{
    const auto macro = compiler->GetCompileTimeMacro(name);
    return llvm::isa_and_nonnull<llvm::ConstantInt>(macro.value)
        && (macro.type == "int" || macro.type == "i64" || macro.type.starts_with("value:"));
}
// The C integer type a bound value parameter was declared with ("int" and "i64" for the untyped binds).
static std::string ValueParamDeclaredType(LLVMBackend* compiler, const std::string& name)
{
    const std::string tag = compiler->GetCompileTimeMacro(name).type;
    return tag.starts_with("value:") ? tag.substr(6) : tag;
}
std::optional<int64_t> FoldCompileTimeIntLeaf(LLVMBackend* compiler, antlr4::tree::ParseTree* node) {
        gFoldType = {};
        if (node == nullptr) return std::nullopt;

        // Left-associative binary chains: fold pairwise using the operator token between operands.
        auto foldChain = [&](const std::vector<antlr4::ParserRuleContext*>& ops,
                            antlr4::RuleContext* parent) -> std::optional<int64_t>
        {
            if (ops.empty()) return std::nullopt;
            auto acc = FoldCompileTimeIntLeaf(compiler, ops[0]);
            if (ops.size() == 1 || !acc) return acc;
            ScannerFoldType accType = gFoldType;
            // Walk the parent's children to recover the operator tokens in source order.
            size_t opIdx = 0;
            for (size_t i = 0; i < parent->children.size(); i++)
            {
                auto* term = TreeAs<antlr4::tree::TerminalNode>(parent->children[i]);
                if (term == nullptr) continue;
                std::string op = term->getText();
                if (op == "<" || op == ">")
                {
                    // '>' '>' is a shift written as two tokens; join it when adjacent.
                    if (i + 1 < parent->children.size())
                        if (auto* n2 = TreeAs<antlr4::tree::TerminalNode>(parent->children[i + 1]))
                            if (op == ">" && n2->getText() == ">") { op = ">>"; i++; }
                }
                if (++opIdx > ops.size() - 1) break;
                auto rhs = FoldCompileTimeIntLeaf(compiler, ops[opIdx]);
                if (!rhs) return std::nullopt;
                if (compiler != nullptr)
                {
                    LLVMBackend::Operation operation = LLVMBackend::Operation::None;
                    if (op == "/") operation = LLVMBackend::Operation::Divide;
                    else if (op == "%") operation = LLVMBackend::Operation::Modulo;
                    else if (op == "<<") operation = LLVMBackend::Operation::ShiftLeft;
                    else if (op == ">>") operation = LLVMBackend::Operation::ShiftRight;
                    if (operation != LLVMBackend::Operation::None)
                    {
                        const llvm::APInt leftValue(accType.Bits, static_cast<uint64_t>(*acc),
                                                     !accType.Unsigned);
                        const llvm::APInt rightValue(gFoldType.Bits, static_cast<uint64_t>(*rhs),
                                                      !gFoldType.Unsigned);
                        llvm::SaveAndRestore pureScope(compiler->pureLiteralDivide_, i > 0 && i + 1 < parent->children.size()
                            && LLVMBackend::IsLiteralOperandText(parent->children[i - 1]->getText())
                            && LLVMBackend::IsLiteralOperandText(parent->children[i + 1]->getText()));
                        const bool refused = compiler->CheckUndefinedConstantIntegerOperation(operation,
                                leftValue, accType.Bits, accType.Unsigned,
                                rightValue, gFoldType.Bits, gFoldType.Unsigned,
                                !gQuietUndefinedConstantIntegerDiagnostics
                                && !compiler->DeadDivisionExempt(operation));
                        if (refused) return std::nullopt;
                    }
                }
                if (gWideFoldMode)
                {
                    acc = WideFoldBinary(op, *acc, accType, *rhs, gFoldType, accType);
                    if (!acc) return std::nullopt;
                    continue;
                }
                int64_t l = *acc, r = *rhs, out = 0;
                // Every operand is already inside the 32-bit range (ParseScannerIntegerLiteral and
                // the macro leaf both guarantee it), so computing in int64 and rejecting an
                // out-of-range RESULT means no fold can differ from codegen's i32 arithmetic by a
                // wraparound - it becomes undecidable instead.
                if (op == "|")       out = l | r;
                else if (op == "^")  out = l ^ r;
                else if (op == "&")  out = l & r;
                else if (op == "==") out = (l == r) ? 1 : 0;
                else if (op == "!=") out = (l != r) ? 1 : 0;
                else if (op == "<")  out = (l < r) ? 1 : 0;
                else if (op == ">")  out = (l > r) ? 1 : 0;
                else if (op == "<=") out = (l <= r) ? 1 : 0;
                else if (op == ">=") out = (l >= r) ? 1 : 0;
                else if (op == "<<") { if (r < 0 || r > 31) return std::nullopt; out = l << r; }
                else if (op == ">>") { if (r < 0 || r > 31) return std::nullopt; out = l >> r; }
                else if (op == "+")  { if (ScannerAddOverflow(l, r, &out)) return std::nullopt; }
                else if (op == "-")  { if (ScannerSubOverflow(l, r, &out)) return std::nullopt; }
                else if (op == "*")  { if (ScannerMulOverflow(l, r, &out)) return std::nullopt; }
                else if (op == "/")  { if (r == 0) return std::nullopt; out = l / r; }
                else if (op == "%")  { if (r == 0) return std::nullopt; out = l % r; }
                else return std::nullopt;
                if (!InScannerInt32Range(out)) return std::nullopt;
                acc = out;
            }
            return FoldTyped(acc, accType);
        };

        if (operatorlevel::RankOf(node) > 1 && RuleAs<CFlatParser::LogicalOrExpressionContext>(node) == nullptr
            && RuleAs<CFlatParser::LogicalAndExpressionContext>(node) == nullptr)
        {
            // `is`, `as` and `<=>` are not integer constants; a bare operand passes through.
            if (node->children.size() != 1 && (RuleAs<CFlatParser::TypeCheckExpressionContext>(node) != nullptr
                    || RuleAs<CFlatParser::SpaceshipExpressionContext>(node) != nullptr))
                return std::nullopt;
            return foldChain(operatorlevel::Operands(node), static_cast<antlr4::RuleContext*>(node));
        }
        if (auto* n = RuleAs<CFlatParser::CastExpressionContext>(node))
        {
            if (n->castTypeName() != nullptr)
            {
                // A C-cast to an integer (or enum) target folds as the main pass's truncation;
                // every other target leaves the condition undecidable.
                if (compiler == nullptr) return std::nullopt;
                auto v = FoldCompileTimeIntLeaf(compiler, n->castExpression());
                if (!v) return std::nullopt;
                const ScannerFoldType source = gFoldType;
                std::string targetTypeName = ResolveCastTypeNameForScanner(compiler, n->castTypeName());
                if (targetTypeName.empty()) return std::nullopt;
                int64_t out = 0;
                if (!compiler->TryGetScanTimeIntegerCast(targetTypeName, *v, out))
                    return std::nullopt;
                if (gWideFoldMode)
                {
                    // Convert to the target's storage, then an enum target promotes like any enum value.
                    auto stored = ScannerFoldStorageTypeOf(compiler, targetTypeName);
                    auto type = ScannerFoldTypeOf(compiler, targetTypeName);
                    if (!stored || !type) return FoldTyped(std::nullopt);
                    auto converted = WideConvertFrom(out, source, *stored);
                    if (!converted) return FoldTyped(std::nullopt);
                    return FoldTyped(WideConvert(*converted, *type), *type);
                }
                return FoldTyped(InScannerInt32Range(out) ? std::optional<int64_t>(out) : std::nullopt);
            }
            if (n->unaryExpression() != nullptr) return FoldCompileTimeIntLeaf(compiler, n->unaryExpression());
            return ScannerIntegerLiteralLeaf(n->getText());
        }
        if (auto* n = RuleAs<CFlatParser::UnaryExpressionContext>(node))
        {
            if (n->offsetofFieldPath() != nullptr
                && n->getStart()->getText() == "__builtin_offsetof")
            {
                if (compiler == nullptr) return std::nullopt;
                std::vector<std::string> path;
                for (auto* part : n->offsetofFieldPath()->Identifier()) path.push_back(part->getText());
                int64_t offset = 0;
                if (!compiler->TryGetScanTimeFieldOffset(n->typeName()->getText(), path, offset))
                    return std::nullopt;
                return FoldSize(InScannerInt32Range(offset) ? std::optional<int64_t>(offset) : std::nullopt);
            }
            // `alignof '(' typeName ')'`: the shape alone (no Sizeof token, no comma) tells it from offsetof.
            // Not in an `if const` condition: the forward scanner deliberately leaves alignof undecidable there
            // (err_if_const_generic_interface_undecidable_dead pins that branch).
            if (n->typeName() != nullptr && n->LeftParen() != nullptr && n->Sizeof().empty()
                && n->Comma() == nullptr && n->children.size() == 4 && !gIfConstFoldMode)
            {
                int64_t align = 0;
                std::optional<std::string> bound;
                if (activeFoldTypeParams != nullptr)
                    if (auto* param = BareTypeNameIdentifier(n->typeName()))
                        bound = (*activeFoldTypeParams)(param->getText());
                if (!compiler->TryGetScanTimeTypeAlign(bound ? *bound : n->typeName()->getText(), align))
                    return std::nullopt;
                return FoldSize(InScannerInt32Range(align) ? std::optional<int64_t>(align) : std::nullopt);
            }
            // `sizeof '(' typeName ')'` - exactly four children, so `sizeof alignof(T)` and the
            // expression form are not mistaken for it. Aggregates answer undecidable.
            if (n->typeName() != nullptr && n->children.size() == 4 && !n->Sizeof().empty())
            {
                int64_t bytes = 0;
                if (compiler == nullptr) return std::nullopt;
                // A value parameter of the active instantiation measures its declared integer type.
                if (auto* value = BareTypeNameIdentifier(n->typeName());
                    value != nullptr && InstantiationBindsValueParam(compiler, value->getText()))
                {
                    const std::string declared = ValueParamDeclaredType(compiler, value->getText());
                    if (compiler->TryGetScanTimeTypeSize(declared, bytes))
                        return FoldSize(InScannerInt32Range(bytes) ? std::optional<int64_t>(bytes) : std::nullopt);
                    return std::nullopt;
                }
                // A type parameter of the active instantiation measures the type it is bound to,
                // before any global type of that name.
                std::optional<std::string> bound;
                if (activeFoldTypeParams != nullptr)
                    if (auto* param = BareTypeNameIdentifier(n->typeName()))
                        bound = (*activeFoldTypeParams)(param->getText());
                if (compiler->TryGetScanTimeTypeSize(bound ? *bound : n->typeName()->getText(), bytes))
                    return FoldSize(InScannerInt32Range(bytes) ? std::optional<int64_t>(bytes) : std::nullopt);
                // A bare or qualified name parses as a type; an unknown type name measures an object instead.
                std::optional<LLVMBackend::TypeAndValue> objectType;
                if (auto* bare = BareTypeNameIdentifier(n->typeName()))
                {
                    if (compiler->IsKnownTypeName(bare->getText())
                        || compiler->AnyGenericTypeTemplateNamed(bare->getText()))
                        return std::nullopt;
                    objectType = ScanTimeVariableType(compiler, bare->getText(), n);
                }
                else objectType = ScanTimeQualifiedTypeNameObjectType(compiler, n->typeName());
                auto object = FoldScanTimeSizeofObjectType(compiler, objectType);
                if (!object || !InScannerInt32Range(*object)) return std::nullopt;
                auto agreed = AgreeSizeofObjectFold(n, *object);
                if (!agreed) return std::nullopt;
                return FoldSize(*agreed);
            }
            // `sizeof expr` measures its operand's type, never its VALUE; only sized objects fold.
            if (!n->Sizeof().empty())
            {
                if (n->Sizeof().size() != 1 || n->children.size() != 2 || n->postfixExpression() == nullptr)
                    return std::nullopt;
                auto bytes = FoldScanTimeSizeofObjectType(
                    compiler, ScanTimeCountofOperandType(compiler, n->postfixExpression()));
                if (!bytes || !InScannerInt32Range(*bytes)) return std::nullopt;
                auto agreed = AgreeSizeofObjectFold(n, *bytes);
                if (!agreed) return std::nullopt;
                return FoldSize(*agreed);
            }
            if (n->postfixExpression() != nullptr) return FoldCompileTimeIntLeaf(compiler, n->postfixExpression());
            if (n->unaryOperator() != nullptr && n->castExpression() != nullptr)
            {
                auto v = FoldCompileTimeIntLeaf(compiler, n->castExpression());
                if (!v) return std::nullopt;
                std::string op = n->unaryOperator()->getText();
                if (op == "!") return FoldTyped((*v == 0) ? (int64_t)1 : (int64_t)0);
                if (op == "+") return *v;
                if (gWideFoldMode)
                {
                    // Unsigned negation and complement wrap at the operand's width; signed ones may not overflow.
                    const ScannerFoldType type = gFoldType;
                    int64_t wide = 0;
                    if (op == "-" && type.Unsigned) wide = (int64_t)(0 - (uint64_t)*v);
                    else if (op == "-") { if (ScannerSubOverflow((int64_t)0, *v, &wide)) return std::nullopt; }
                    else if (op == "~") wide = ~*v;
                    else return std::nullopt;
                    if (type.Bits > 64 && type.Unsigned && wide < 0) return std::nullopt;
                    return FoldTyped(WideConvert(wide, type), type);
                }
                int64_t out = 0;
                if (op == "-")      { if (ScannerSubOverflow((int64_t)0, *v, &out)) return std::nullopt; }
                else if (op == "~") out = ~*v;
                else return std::nullopt;  // '&' / '*' are not integer constants
                return InScannerInt32Range(out) ? std::optional<int64_t>(out) : std::nullopt;
            }
            return std::nullopt;      // sizeof/alignof/new/delete/move/operator
        }
        if (auto* n = RuleAs<CFlatParser::PostfixExpressionContext>(node))
        {
            if (auto count = FoldScanTimeCountof(compiler, n)) return FoldSize(count);
            gFoldType = {};
            const auto staticMember = ResolveCxxStaticMemberPath(compiler, n);
            if (staticMember.Found)
            {
                gFoldType = {};
                if (!staticMember.Accessible || !staticMember.IsIntegerConstant) return std::nullopt;
                if (gWideFoldMode && !gIfConstFoldMode)
                    if (auto type = ScannerFoldTypeOf(compiler, staticMember.TypeName))
                        return FoldTyped(WideConvert(staticMember.Value, *type), *type);
                if (!gIfConstFoldMode)
                    return InScannerInt32Range(staticMember.Value)
                        ? std::optional<int64_t>(staticMember.Value) : std::nullopt;
                if (staticMember.IsUnsigned || !InScannerInt32Range(staticMember.Value)) ++gIfConstSignHits;
                return staticMember.Value;
            }
            if (compiler != nullptr && n->primaryExpression() != nullptr
                && n->primaryExpression()->genericIdentifier() != nullptr
                && n->primaryExpression()->genericIdentifier()->Identifier() != nullptr
                && n->primaryExpression()->genericIdentifier()->Identifier()->getText() == "offsetof"
                && n->children.size() == 4 && n->argumentExpressionList().size() == 1
                && compiler->ScopedLocalOrArgumentStorage("offsetof") == nullptr
                && compiler->FunctionArgumentValue("offsetof") == nullptr
                && compiler->GetMemberVariable("offsetof").Storage == nullptr
                && !compiler->HasMemberVariable("offsetof", SharedStaticOwnerAt(compiler, n))
                && compiler->GlobalVariableStorage("offsetof") == nullptr
                && compiler->GetFunction("offsetof") == nullptr)
            {
                auto args = n->argumentExpressionList(0)->argumentNamedExpression();
                if (args.size() == 2 && args[0]->assignmentExpression() != nullptr
                    && args[1]->assignmentExpression() != nullptr)
                {
                    const std::string typeText = args[0]->assignmentExpression()->getText();
                    const std::string pathText = args[1]->assignmentExpression()->getText();
                    std::vector<std::string> path;
                    size_t begin = 0;
                    while (begin < pathText.size())
                    {
                        const size_t dot = pathText.find('.', begin);
                        path.push_back(pathText.substr(begin,
                            dot == std::string::npos ? std::string::npos : dot - begin));
                        if (dot == std::string::npos) break;
                        begin = dot + 1;
                    }
                    int64_t offset = 0;
                    if (compiler->TryGetScanTimeFieldOffset(typeText, path, offset))
                        return FoldSize(InScannerInt32Range(offset) ? std::optional<int64_t>(offset) : std::nullopt);
                }
            }
            // Only a bare primary folds - a call, index or non-enum member access does not.
            if (n->children.size() == 1) return FoldCompileTimeIntLeaf(compiler, n->primaryExpression());
            // Qualified constants and enum members fold only when the root is a namespace/type name.
            if (n->children.size() >= 3 && n->children.size() % 2 == 1
                && n->Dot().size() == (n->children.size() - 1) / 2 && compiler != nullptr)
            {
                auto* prim = n->primaryExpression();
                auto* gid = prim != nullptr ? prim->genericIdentifier() : nullptr;
                std::vector<std::string> path;
                bool simplePath = gid != nullptr && gid->genericTypeParameters() == nullptr
                    && gid->Identifier() != nullptr;
                if (simplePath)
                {
                    path.push_back(gid->Identifier()->getText());
                    for (size_t i = 1; i < n->children.size(); i += 2)
                    {
                        auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(n->children[i + 1]);
                        if (n->children[i] != n->Dot((i - 1) / 2) || member == nullptr)
                        {
                            simplePath = false;
                            break;
                        }
                        path.push_back(member->getText());
                    }
                }
                if (simplePath && path.size() >= 2)
                {
                    std::string enumName = path.front();
                    for (size_t i = 1; i + 1 < path.size(); ++i) enumName += "." + path[i];
                    if (auto value = FoldQualifiedEnumValue(compiler, enumName, path.back()))
                        return value;
                    if (QualifierNamesValue(compiler, path.front(), n, gValueArgScanPhase)
                        || QualifierNamesGenericTypeParam(path.front(), n))
                        return std::nullopt;
                    std::string qualified = path.front();
                    for (size_t i = 1; i < path.size(); ++i) qualified += "." + path[i];
                    if (auto value = FoldQualifiedConstGlobal(
                            compiler, compiler->ResolveQualifiedName(qualified)))
                        return value;
                }
            }
            // C++ enum members keep their fully qualified spelling in the global registry, so
            // use that key for nested owners and unscoped namespace members.
            if (compiler != nullptr)
            {
                auto global = compiler->GetGlobalVariableNV(n->getText());
                if (global.Storage != nullptr && !global.TypeAndValue.Rare.get().EnumBacking.empty())
                {
                    auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(global.Storage);
                    auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(
                        LLVMBackend::GlobalConstantValue(gv));
                    if (ci != nullptr && ci->getBitWidth() <= 64)
                    {
                        if (gWideFoldMode && !gIfConstFoldMode)
                            return FoldEnumeratorConstant(compiler, ci, global.TypeAndValue);
                        // The enum's backing sign: an unsigned char enumerator 200 is 200, not -56.
                        int backingBits = 0;
                        bool backingUnsigned = false;
                        const std::string& backing = global.TypeAndValue.Rare.get().EnumBacking;
                        if (compiler->TryGetConstIntegerType(backing, backingBits, backingUnsigned) && backingUnsigned)
                            return FoldTyped(InScannerInt32Range(static_cast<int64_t>(ci->getZExtValue()))
                                ? std::optional<int64_t>(static_cast<int64_t>(ci->getZExtValue())) : std::nullopt);
                        return FoldTyped(InScannerInt32Range(ci->getSExtValue())
                            ? std::optional<int64_t>(ci->getSExtValue()) : std::nullopt);
                    }
                }
            }
            return std::nullopt;
        }
        if (auto* n = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
        {
            if (n->expression() != nullptr && n->children.size() == 3)
                return FoldCompileTimeIntLeaf(compiler, n->expression());   // redundant parens
            if (n->expression() != nullptr) return std::nullopt;  // nameof/typeof(expr)
            if (auto* gid = n->genericIdentifier())
                return FoldCompileTimeIdentifier(compiler, gid);
            return ScannerIntegerLiteralLeaf(n->getText());
        }
        if (auto* qgid = RuleAs<CFlatParser::QualifiedGenericIdentifierContext>(node))
        {
            if (compiler == nullptr || qgid->Identifier() == nullptr
                || qgid->genericTypeParameters() != nullptr || qgid->memberNameToken().empty())
                return std::nullopt;
            const std::string root = qgid->Identifier()->getText();
            std::string path = root;
            for (auto* member : qgid->memberNameToken()) path += "." + member->getText();
            std::string enumName = root;
            for (size_t i = 0; i + 1 < qgid->memberNameToken().size(); ++i)
                enumName += "." + qgid->memberNameToken(i)->getText();
            if (auto value = FoldQualifiedEnumValue(compiler, enumName,
                    qgid->memberNameToken(qgid->memberNameToken().size() - 1)->getText()))
                return value;
            // Enum members fold first, unchecked as before; a value or generic type parameter of the
            // root's name hides only a namespace constant.
            if (QualifierNamesValue(compiler, root, qgid, gValueArgScanPhase)
                || QualifierNamesGenericTypeParam(root, qgid))
                return std::nullopt;
            const std::string qualified = compiler->ResolveQualifiedName(path);
            if (auto value = FoldQualifiedConstGlobal(compiler, qualified)) return value;
            return std::nullopt;
        }
        // A bare `genericIdentifier` node, which is what the generic-argument funnels hand us for
        // `Buf<int, CAP>` - it never reaches this folder wrapped in a primaryExpression.
        if (auto* gid = RuleAs<CFlatParser::GenericIdentifierContext>(node))
            return FoldCompileTimeIdentifier(compiler, gid);
        if (auto* e = RuleAs<CFlatParser::ExpressionContext>(node))
            return FoldCompileTimeInt(compiler, e);
        return std::nullopt;
    }
std::optional<int64_t> ConstLocalFoldValue(llvm::IntegerType* type, int64_t value, bool isUnsigned,
    bool sourceUnsigned64)
{
    if (type == nullptr) return std::nullopt;
    const unsigned width = type->getBitWidth();
    if (width == 1) return value != 0 ? 1 : 0;   // bool: any nonzero is true
    if (width > 64)
    {
        if (value < 0 && (isUnsigned || sourceUnsigned64)) return std::nullopt;
        if (!InScannerInt32Range(value)) return std::nullopt;
        return value;
    }
    if (width == 64) return value;
    // Keep the low `width` bits, sign-extended for a signed type (C conversion, as the IR constant does).
    const uint64_t bits = static_cast<uint64_t>(value) & ((uint64_t(1) << width) - 1);
    if (isUnsigned) return static_cast<int64_t>(bits);
    const uint64_t sign = uint64_t(1) << (width - 1);
    return static_cast<int64_t>((bits ^ sign) - sign);
}
bool LexicalIsUnder(antlr4::tree::ParseTree* node, antlr4::tree::ParseTree* ancestor)
{
    for (; node != nullptr; node = node->parent)
        if (node == ancestor) return true;
    return false;
}
bool LexicalGenericParamNamed(CFlatParser::GenericTypeParametersContext* g, const std::string& name)
{
    if (g == nullptr || g->typeParameterList() == nullptr) return false;
    for (auto* e : g->typeParameterList()->typeParameterEntry())
    {
        if (auto* v = e->valueParameterDeclaration(); v != nullptr && v->Identifier() != nullptr
            && v->Identifier()->getText() == name)
            return true;
        if (e->typeSpecifier() != nullptr && e->typeSpecifier()->getText() == name) return true;
    }
    return false;
}
CFlatParser::InitDeclaratorContext* LexicalVisibleDeclarator(antlr4::tree::ParseTree* owner,
    CFlatParser::InitDeclaratorListContext* list, const std::string& name, antlr4::tree::ParseTree* use,
    bool* self)
{
    if (list == nullptr) return nullptr;
    const bool inside = LexicalIsUnder(use, owner);
    if (inside && !LexicalIsUnder(use, list)) return nullptr;
    CFlatParser::InitDeclaratorContext* match = nullptr;
    for (auto* init : list->initDeclarator())
    {
        const bool named = init->declarator() != nullptr && init->declarator()->directDeclarator() != nullptr
            && getDirectDeclName(init->declarator()->directDeclarator()) == name;
        if (inside && LexicalIsUnder(use, init))
        {
            if (named) *self = true;
            break;
        }
        if (named) match = init;
    }
    return match;
}
bool LexicalDeclaresTypeNamed(CFlatParser::DeclarationContext* decl, const std::string& name)
{
    if (auto* en = decl->enumSpecifier(); en != nullptr && en->Identifier() != nullptr)
        return en->Identifier()->getText() == name;
    std::vector<antlr4::tree::ParseTree*> pending{ decl->declarationSpecifiers() };
    while (!pending.empty())
    {
        auto* tree = pending.back();
        pending.pop_back();
        if (tree == nullptr) continue;
        if (auto* su = RuleAs<CFlatParser::StructOrUnionSpecifierContext>(tree);
            su != nullptr && su->LeftBrace() != nullptr && su->genericIdentifier() != nullptr
            && su->genericIdentifier()->Identifier() != nullptr
            && su->genericIdentifier()->Identifier()->getText() == name)
            return true;
        for (auto* child : tree->children) pending.push_back(child);
    }
    return false;
}
bool LexicalBlockHasPriorEnum(CFlatParser::BlockItemListContext* list,
    CFlatParser::BlockItemContext* item, const std::string& name)
{
    if (list == nullptr || item == nullptr || name.empty()) return false;
    for (auto* prior : list->blockItem())
    {
        if (prior == item) return false;
        auto* decl = prior->declaration();
        auto* en = decl != nullptr ? decl->enumSpecifier() : nullptr;
        if (en != nullptr && en->Identifier() != nullptr && en->Identifier()->getText() == name)
            return true;
    }
    return false;
}
antlr4::tree::TerminalNode* LexicalDirectDeclaratorIdentifier(
    CFlatParser::DirectDeclaratorContext* direct)
{
    if (direct == nullptr) return nullptr;
    if (direct->Identifier() != nullptr) return direct->Identifier();
    auto* nested = direct->declarator();
    return nested != nullptr
        ? LexicalDirectDeclaratorIdentifier(nested->directDeclarator()) : nullptr;
}
LexicalBlockBinding FindLexicalBlockBinding(CFlatParser::BlockItemListContext* list,
    antlr4::tree::ParseTree* use, const std::string& name)
{
    LexicalBlockBinding binding;
    if (list == nullptr) return binding;
    for (auto* item : list->blockItem())
    {
        auto* decl = item->declaration();
        bool self = false;
        auto* visible = decl != nullptr
            ? LexicalVisibleDeclarator(decl, decl->initDeclaratorList(), name, use, &self) : nullptr;
        if (self)
        {
            binding.Kind = LexicalBlockBindingKind::Value;
            binding.Specifiers = nullptr;
            binding.Declarator = nullptr;
            binding.HasVisibleValue = true;
            return binding;
        }
        if (visible != nullptr)
        {
            binding.Kind = LexicalBlockBindingKind::Value;
            binding.Specifiers = decl->declarationSpecifiers();
            binding.Declarator = visible;
            binding.HasVisibleValue = true;
        }
        if (item == use) break;
        if (decl != nullptr && LexicalDeclaresTypeNamed(decl, name))
        {
            binding.Kind = LexicalBlockBindingKind::Type;
            binding.Specifiers = nullptr;
            binding.Declarator = nullptr;
        }
        if (auto* destructure = item->destructuringDeclaration())
            for (auto* entry : destructure->destructuringEntry())
                if (entry->Identifier() != nullptr && entry->Identifier()->getText() == name)
                {
                    binding.Kind = LexicalBlockBindingKind::Value;
                    binding.Specifiers = nullptr;
                    binding.Declarator = nullptr;
                    binding.HasVisibleValue = true;
                }
        if (auto* alias = item->usingDeclaration(); alias != nullptr && alias->Identifier() != nullptr
            && alias->Identifier()->getText() == name)
        {
            binding.Kind = LexicalBlockBindingKind::Type;
            binding.Specifiers = nullptr;
            binding.Declarator = nullptr;
        }
    }
    return binding;
}
bool LexicalFunctionHasParameter(CFlatParser::FunctionDefinitionContext* fn,
    const std::string& name)
{
    auto* types = fn != nullptr ? fn->parameterTypeList() : nullptr;
    auto* parameters = types != nullptr ? types->parameterList() : nullptr;
    if (parameters == nullptr) return false;
    for (auto* param : parameters->parameterDeclaration())
        if (param->declarator() != nullptr && param->declarator()->directDeclarator() != nullptr
            && getDirectDeclName(param->declarator()->directDeclarator()) == name)
            return true;
    return false;
}
bool LexicalLambdaHasParameter(CFlatParser::LambdaExpressionContext* lambda,
    const std::string& name)
{
    if (lambda == nullptr || lambda->lambdaParamList() == nullptr) return false;
    for (auto* param : lambda->lambdaParamList()->lambdaParam())
        if (param->Identifier() != nullptr && param->Identifier()->getText() == name)
            return true;
    return false;
}
bool LexicalBodyHasValueParameter(CFlatParser::BlockItemListContext* list,
    const std::string& name)
{
    auto* compound = list != nullptr
        ? RuleAs<CFlatParser::CompoundStatementContext>(list->parent) : nullptr;
    if (compound == nullptr) return false;
    if (auto* fn = RuleAs<CFlatParser::FunctionDefinitionContext>(compound->parent))
        return LexicalFunctionHasParameter(fn, name);
    auto* lambdaBody = RuleAs<CFlatParser::LambdaBodyContext>(compound->parent);
    return LexicalLambdaHasParameter(
        lambdaBody != nullptr
            ? RuleAs<CFlatParser::LambdaExpressionContext>(lambdaBody->parent) : nullptr,
        name);
}
bool LexicalLocalTypeShadowsValue(LLVMBackend* compiler, antlr4::tree::ParseTree* use,
    const std::string& name)
{
    if (compiler == nullptr || !compiler->HasLexicalLocalTypeName(name)) return false;
    bool shadows = false;
    WalkLexicalBindings(use, name, [&](const LexicalBindingEvent& event) {
        switch (event.Kind)
        {
        case LexicalBindingEventKind::Block:
            if (event.BlockBinding.Kind == LexicalBlockBindingKind::Type)
            {
                shadows = !event.BlockBinding.HasVisibleValue && !event.HasSameScopeParameter;
                return true;
            }
            if (event.BlockBinding.Kind == LexicalBlockBindingKind::Value)
            {
                shadows = false;
                return true;
            }
            return false;
        case LexicalBindingEventKind::FunctionParameter:
        case LexicalBindingEventKind::LambdaParameter:
        case LexicalBindingEventKind::CaseBinding:
        case LexicalBindingEventKind::RangeBinding:
        case LexicalBindingEventKind::ForDeclaration:
            shadows = false;
            return true;
        case LexicalBindingEventKind::GenericParameter:
            shadows = false;
            return true;
        }
        return false;
    });
    return shadows;
}
bool LexicalHasFunctionScope(antlr4::tree::ParseTree* node)
{
    for (; node != nullptr; node = node->parent)
        if (RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr
            || RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr
            || RuleAs<CFlatParser::DestructorDefinitionContext>(node) != nullptr)
            return true;
    return false;
}
void RegisterLexicalLocalTypeName(LLVMBackend* compiler,
    antlr4::tree::ParseTree* declaration, const std::string& name)
{
    if (compiler != nullptr && !name.empty() && LexicalHasFunctionScope(declaration))
        compiler->RegisterLexicalLocalTypeName(name);
}
void RegisterLexicalStructNamesInDeclaration(LLVMBackend* compiler,
    CFlatParser::DeclarationContext* declaration)
{
    if (compiler == nullptr || declaration == nullptr || !LexicalHasFunctionScope(declaration)) return;
    std::vector<antlr4::tree::ParseTree*> pending;
    if (declaration->declarationSpecifiers() != nullptr)
        pending.push_back(declaration->declarationSpecifiers());
    while (!pending.empty())
    {
        auto* tree = pending.back();
        pending.pop_back();
        if (auto* su = RuleAs<CFlatParser::StructOrUnionSpecifierContext>(tree);
            su != nullptr && su->LeftBrace() != nullptr && su->genericIdentifier() != nullptr
            && su->genericIdentifier()->Identifier() != nullptr)
            compiler->RegisterLexicalLocalTypeName(su->genericIdentifier()->Identifier()->getText());
        for (auto* child : tree->children) pending.push_back(child);
    }
}
// A generic value parameter bound with its declared type ("value:<type>", see GenericValueMacroScope::Bind).
// Wide mode reads it as that C type (a u32 wraps at 32 bits); the int32-capped mode reads the mathematical
// value and undecides one outside int32, as a typed global does.
static std::optional<int64_t> FoldTypedValueMacro(LLVMBackend* compiler, const std::string& tag,
    const llvm::ConstantInt* ci)
{
    if (ci != nullptr && ci->getBitWidth() > 64) gFoldSaw128 = true;
    const std::string declared = tag.substr(6);
    const bool unsignedType = declared == "bool"
        || LLVMBackend::TypeAndValue{ .TypeName = declared }.IsUnsignedInteger() != -1;
    const auto type = ScannerFoldTypeOf(compiler, declared);
    // A wider declared type folds only a value int64 holds exactly.
    if (ci->getBitWidth() > 64
        && (unsignedType ? ci->getValue().getActiveBits() > 63 : ci->getValue().getSignificantBits() > 64))
        return FoldTyped(std::nullopt);
    if (unsignedType)
    {
        const uint64_t magnitude = ci->getValue().zextOrTrunc(64).getZExtValue();
        if (!gWideFoldMode) return FoldTyped(magnitude <= (uint64_t)INT32_MAX
            ? std::optional<int64_t>((int64_t)magnitude) : std::nullopt);
        const ScannerFoldType wide = type.value_or(ScannerFoldType{});
        return FoldTyped(WideConvert((int64_t)magnitude, wide), wide);
    }
    const int64_t value = ci->getValue().sextOrTrunc(64).getSExtValue();
    if (!gWideFoldMode) return FoldTyped(InScannerInt32Range(value) ? std::optional<int64_t>(value) : std::nullopt);
    const ScannerFoldType wide = type.value_or(ScannerFoldType{});
    return FoldTyped(WideConvert(value, wide), wide);
}

std::optional<int64_t> FoldLexicalConstLocal(LLVMBackend* compiler, antlr4::tree::ParseTree* use,
    const std::string& name, const LexicalConstTypeParser& parseType, bool* found,
    ScannerFoldType* foldedType);

// The integer type an `auto` const local takes from its initializer, for the pre-pass, which types no
// expression: a literal, sizeof, arithmetic, a comparison, an integer cast or another folding const local.
// Empty for any other shape. `value` and `folded` are the initializer's fold.
static std::string AutoInitializerIntegerType(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
    const LexicalConstTypeParser& parseType, int64_t value, ScannerFoldType folded)
{
    // A sizeof stored in a variable is a plain i64.
    const std::string wide = folded.FromSizeof ? "i64"
        : std::string(folded.Unsigned ? "u" : "i") + std::to_string(folded.Bits);
    // A sign or `~` promotes a bool and a cast's narrow type; a literal keeps the type of the literal rule.
    bool promoted = false;
    for (;;)
    {
        while (node != nullptr && node->children.size() == 1) node = node->children[0];
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
            primary != nullptr && primary->expression() != nullptr && primary->children.size() == 3)
            node = primary->expression();
        else if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
            unary != nullptr && unary->Sizeof().empty() && unary->unaryOperator() != nullptr
            && unary->unaryOperator()->getStart()->getType() != CFlatParser::Not)
        {
            promoted = true;
            node = unary->castExpression();
        }
        else break;
    }
    if (node == nullptr) return "";
    if (auto* token = TreeAs<antlr4::tree::TerminalNode>(node))
    {
        const std::string text = token->getText();
        if (token->getSymbol()->getType() == CFlatParser::Constant)
        {
            if (text == "true" || text == "false") return promoted ? wide : "bool";
            // The literal rule: the smallest type that holds the value, kept under a sign.
            const bool narrow = folded.Bits == 32 && !folded.Unsigned && !ScannerCharLiteralLeaf(text);
            return narrow && value == static_cast<int8_t>(value) ? "i8"
                : narrow && value == static_cast<int16_t>(value) ? "i16" : wide;
        }
        bool found = false;
        return token->getSymbol()->getType() == CFlatParser::Identifier
            && FoldLexicalConstLocal(compiler, token, text, parseType, &found, nullptr) && found ? wide : "";
    }
    if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node); cast != nullptr && cast->castTypeName() != nullptr)
    {
        LLVMBackend::TypeAndValue target;
        target.TypeName = ResolveCastTypeNameForScanner(compiler, cast->castTypeName());
        if (target.TypeName != "bool" && target.IsInteger() == -1 && target.IsUnsignedInteger() == -1) return "";
        return promoted ? wide : target.TypeName;
    }
    if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
        return unary->unaryOperator() == nullptr || !unary->Sizeof().empty() || promoted ? wide : "bool";   // `!`
    if (RuleAs<CFlatParser::RelationalExpressionContext>(node) != nullptr
        || RuleAs<CFlatParser::EqualityExpressionContext>(node) != nullptr
        || RuleAs<CFlatParser::LogicalAndExpressionContext>(node) != nullptr
        || RuleAs<CFlatParser::LogicalOrExpressionContext>(node) != nullptr)
        return promoted ? wide : "bool";
    return RuleAs<CFlatParser::AdditiveExpressionContext>(node) != nullptr
        || RuleAs<CFlatParser::MultiplicativeExpressionContext>(node) != nullptr
        || RuleAs<CFlatParser::ShiftExpressionContext>(node) != nullptr
        || RuleAs<CFlatParser::AndExpressionContext>(node) != nullptr
        || RuleAs<CFlatParser::ExclusiveOrExpressionContext>(node) != nullptr
        || RuleAs<CFlatParser::InclusiveOrExpressionContext>(node) != nullptr ? wide : "";
}

std::optional<int64_t> FoldLexicalConstLocal(LLVMBackend* compiler, antlr4::tree::ParseTree* use,
    const std::string& name, const LexicalConstTypeParser& parseType, bool* found,
    ScannerFoldType* foldedType)
{
    if (found != nullptr) *found = false;
    if (foldedType != nullptr) *foldedType = {};
    auto shadow = [&]() -> std::optional<int64_t> {
        if (found != nullptr) *found = true;
        return std::nullopt;
    };
    auto fold = [&](CFlatParser::DeclarationSpecifiersContext* specs,
                    CFlatParser::InitDeclaratorContext* match) -> std::optional<int64_t> {
        if (found != nullptr) *found = true;
        auto* initializer = match->initializer();
        if (specs == nullptr || initializer == nullptr || initializer->assignmentExpression() == nullptr)
            return std::nullopt;
        auto type = parseType(specs);
        if (type.Pointer || type.ConstArraySize != 0 || !compiler->IsNativeConstObject(type))
            return std::nullopt;
        if (type.TypeName == "auto")
        {
            LexicalConstParserScope parserScope(&parseType);
            ScannerFoldType deduced;
            auto value = FoldWideTyped(compiler, initializer->assignmentExpression(), deduced);
            type.TypeName = value ? AutoInitializerIntegerType(compiler, initializer->assignmentExpression(),
                parseType, *value, deduced) : "";
            if (type.TypeName.empty()) return std::nullopt;
        }
        auto* intTy = llvm::dyn_cast_or_null<llvm::IntegerType>(compiler->GetType(type));
        const auto foldType = ScannerFoldTypeOf(compiler, type.TypeName);
        LexicalConstParserScope parserScope(&parseType);
        bool unsigned64 = false;
        auto folded = FoldCompileTimeIntWide(compiler, initializer->assignmentExpression(), &unsigned64);
        auto value = folded ? ConstLocalFoldValue(intTy, *folded, type.IsUnsignedInteger() != -1, unsigned64)
                            : std::nullopt;
        if (!value) return std::nullopt;
        if (foldedType != nullptr && foldType) *foldedType = *foldType;
        return value;
    };
    std::optional<int64_t> result;
    WalkLexicalBindings(use, name, [&](const LexicalBindingEvent& event) {
        switch (event.Kind)
        {
        case LexicalBindingEventKind::Block:
            if (event.BlockBinding.Kind == LexicalBlockBindingKind::Type)
            {
                result = shadow();
                return true;
            }
            if (event.BlockBinding.Kind == LexicalBlockBindingKind::Value)
            {
                result = event.BlockBinding.Declarator != nullptr
                    ? fold(event.BlockBinding.Specifiers, event.BlockBinding.Declarator)
                    : shadow();
                return true;
            }
            return false;
        case LexicalBindingEventKind::ForDeclaration:
            result = event.Self ? shadow() : fold(event.Specifiers, event.Declarator);
            return true;
        case LexicalBindingEventKind::GenericParameter:
            // Stops the walk with no binding claimed: the caller then reads the bound macro.
            if (InstantiationBindsValueParam(compiler, name)) return true;
            result = shadow();
            return true;
        case LexicalBindingEventKind::FunctionParameter:
        case LexicalBindingEventKind::LambdaParameter:
        case LexicalBindingEventKind::CaseBinding:
        case LexicalBindingEventKind::RangeBinding:
            result = shadow();
            return true;
        }
        return false;
    });
    return result;
}
// True when the innermost binder of `name` at `use` is a for-loop declaration (`for (const int z = 2; ...)`).
static bool LexicalBindingIsForDeclaration(antlr4::tree::ParseTree* use, const std::string& name)
{
    bool forDeclaration = false;
    WalkLexicalBindings(use, name, [&](const LexicalBindingEvent& event) {
        if (event.Kind == LexicalBindingEventKind::Block
            && event.BlockBinding.Kind == LexicalBlockBindingKind::None)
            return false;
        forDeclaration = event.Kind == LexicalBindingEventKind::ForDeclaration;
        return true;
    });
    return forDeclaration;
}
std::optional<int64_t> FoldCaseLabelConstant(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    const bool previous = gCaseLabelConstFold;
    gCaseLabelConstFold = true;
    auto folded = FoldCompileTimeIntWide(compiler, node);
    gCaseLabelConstFold = previous;
    return folded;
}
std::optional<int64_t> FoldCompileTimeIdentifier(LLVMBackend* compiler,
                                                        CFlatParser::GenericIdentifierContext* gid)
{
    gFoldType = {};
    if (compiler == nullptr || gid == nullptr) return std::nullopt;
    if (gid->genericTypeParameters() != nullptr || gid->Identifier() == nullptr) return std::nullopt;
    const std::string name = gid->Identifier()->getText();
    auto local = compiler->GetScopedLocalOrArgument(name);
    if (local.Storage != nullptr && local.ConstFoldInt)
    {
        // A case label takes a plain const object only: no alias (a reference) and no for-loop variable.
        if (gCaseLabelConstFold && (local.TypeAndValue.IsAlias || LexicalBindingIsForDeclaration(gid, name)))
            return std::nullopt;
        if (auto type = ScannerFoldTypeOf(compiler, local.TypeAndValue.TypeName))
            return FoldTyped(WideConvert(*local.ConstFoldInt, *type), *type);
        return FoldTyped(local.ConstFoldInt);
    }
    if (local.Storage != nullptr && activeLexicalConstTypeParser == nullptr) return std::nullopt;
    // Inside a lexical const initializer a name resolves in that declaration's own scope first.
    if (activeLexicalConstTypeParser != nullptr)
    {
        bool lexicalBinding = false;
        ScannerFoldType lexicalType{};
        auto lexical = FoldLexicalConstLocal(compiler, gid, name, *activeLexicalConstTypeParser,
                                             &lexicalBinding, &lexicalType);
        if (lexicalBinding) return FoldTyped(lexical, gWideFoldMode ? lexicalType : ScannerFoldType{});
    }
    // An implicit-this field or a shared static shadows a global constant of the same name.
    if (compiler->FindImplicitThisField(name, nullptr, nullptr) != nullptr
        || !FindSharedStaticAt(compiler, gid, name).empty()) return std::nullopt;
    auto macro = compiler->GetCompileTimeMacro(name);
    if (llvm::isa_and_nonnull<llvm::ConstantInt>(macro.value) && macro.type.starts_with("value:"))
        return FoldTypedValueMacro(compiler, macro.type, llvm::cast<llvm::ConstantInt>(macro.value));
    if (auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(macro.value); ci != nullptr && macro.type == "int")
    {
        int64_t mv = (int64_t)ci->getSExtValue();
        return InScannerInt32Range(mv) ? std::optional<int64_t>(mv) : std::nullopt;
    }
    // A wide integer -D define folds as the literal its text spells (a negative one as unary minus on it).
    if (auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(macro.value);
        ci != nullptr && macro.type.starts_with("define:"))
    {
        const std::string text = macro.type.substr(7);
        if (text.empty() || text[0] != '-') return ScannerIntegerLiteralLeaf(text);
        // A negative define: unary minus on the magnitude's fold, wrapped at the magnitude's type.
        auto magnitude = ScannerIntegerLiteralLeaf(text.substr(1));
        if (!magnitude) return std::nullopt;
        const ScannerFoldType type = gFoldType;
        uint64_t negated = 0 - static_cast<uint64_t>(*magnitude);
        if (type.Unsigned && type.Bits == 32) negated &= 0xFFFFFFFFull;
        return FoldTyped(static_cast<int64_t>(negated), type);
    }
    // A generic value argument outside int32 is bound as an "i64" macro (GenericValueMacroScope::Bind).
    if (auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(macro.value);
        ci != nullptr && macro.type == "i64" && ci->getBitWidth() == 64)
        return gWideFoldMode ? FoldTyped(ci->getSExtValue(), ScannerFoldType{ 64u, false }) : std::nullopt;
    // Innermost enclosing namespace first (C++ lookup): a seeded "N.name" const folds to its own value,
    // while a non-const global or function of that qualified name hides the file-scope const.
    for (std::string scope = compiler->GetCurrentNamespace(); !scope.empty();)
    {
        const std::string key = scope + "." + name;
        int64_t nsValue = 0;
        if (compiler->TryGetConstGlobalInt(key, nsValue))
            return FoldConstGlobalValue(compiler, key, nsValue);
        if (compiler->GlobalVariableStorage(key) != nullptr || compiler->GetFunction(key)
            || compiler->NamespaceGlobalHidesAt(key, gid))
            return std::nullopt;
        const size_t dot = scope.rfind('.');
        scope = dot == std::string::npos ? std::string{} : scope.substr(0, dot);
    }
    int64_t cv = 0;
    if (!compiler->TryGetConstGlobalInt(name, cv))
    {
        // Inside an array dimension only, a C macro or an unscoped imported enumerator (`enum { HE = 2 }`)
        // folds like a constant, so `(DIMQ > 2) && (HE == 2) ? 2 : 1` is a constant size. Elsewhere it
        // stays undecided, which keeps C++ null-pointer-constant classification unchanged.
        if (!compiler->IsFoldingArrayDim() && !gValueArgFoldMode && !gEnumeratorFoldMode) return std::nullopt;
        // A CFlat global this name resolves to from the current or an enclosing namespace (`N.Q` in
        // `namespace N`) is the binding the macro would shadow; the emission path folds a const one.
        if (compiler->ResolveQualifiedName(name) != name) return std::nullopt;
        auto global = compiler->GetGlobalVariableNV(name);
        auto* gv = llvm::dyn_cast_or_null<llvm::GlobalVariable>(global.Storage);
        auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(LLVMBackend::GlobalConstantValue(gv));
        if (ci == nullptr || ci->getBitWidth() > 64)
            return std::nullopt;
        const std::string gvName(gv->getName());
        // A value argument also takes an enum-typed const global (`const Col K = Col.G;`).
        const bool enumConst = gValueArgFoldMode && global.TypeAndValue.IsConstObject()
            && !global.TypeAndValue.Rare.get().EnumBacking.empty();
        if (!compiler->IsCMacroGlobal(gvName) && compiler->ImportedEnumeratorGlobals().count(gvName) == 0
            && !enumConst)
            return std::nullopt;
        const bool enumerator = compiler->ImportedEnumeratorGlobals().count(gvName) != 0;
        if (gEnumeratorFoldMode && !compiler->IsFoldingArrayDim() && !gValueArgFoldMode && !enumerator)
            return std::nullopt;
        if (enumerator && gWideFoldMode && !gIfConstFoldMode && global.TypeAndValue.Rare.engaged()
            && !global.TypeAndValue.Rare.get().EnumBacking.empty())
            return FoldEnumeratorConstant(compiler, ci, global.TypeAndValue);
        // An unsigned macro keeps its zero-extended value (0xFFFFFFFFu is 4294967295, not -1).
        // Returned unclamped so TryFoldArrayDim reports an oversized value as "exceeds the maximum".
        // An enumerator reads its enum's backing sign (an unsigned char enumerator 200 is 200, not -56).
        bool unsignedValue = global.TypeAndValue.IsUnsignedInteger() != -1;
        if (global.TypeAndValue.Rare.engaged() && !global.TypeAndValue.Rare.get().EnumBacking.empty())
        {
            int backingBits = 0;
            bool backingUnsigned = false;
            if (compiler->TryGetConstIntegerType(global.TypeAndValue.Rare.get().EnumBacking, backingBits, backingUnsigned))
                unsignedValue = backingUnsigned;
        }
        if (unsignedValue)
        {
            const uint64_t z = ci->getZExtValue();
            // A value argument takes the raw u64 bits (typed u64, spelled unsigned); the clamp is array-size only.
            if (gValueArgFoldMode && z > (uint64_t)INT64_MAX) return FoldTyped((int64_t)z, ScannerFoldType{ 64u, true });
            return z > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)z;
        }
        return ci->getSExtValue();
    }
    return FoldConstGlobalValue(compiler, name, cv);
}
bool InScannerInt32Range(int64_t v) {
        return v >= (int64_t)INT32_MIN && v <= (int64_t)INT32_MAX;
    }
bool ScannerAddOverflow(int64_t a, int64_t b, int64_t* out) {
        *out = (int64_t)((uint64_t)a + (uint64_t)b);
        return ((a ^ *out) & (b ^ *out)) < 0;
    }
bool ScannerSubOverflow(int64_t a, int64_t b, int64_t* out) {
        *out = (int64_t)((uint64_t)a - (uint64_t)b);
        return ((a ^ b) & (a ^ *out)) < 0;
    }
bool ScannerMulOverflow(int64_t a, int64_t b, int64_t* out) {
        *out = (int64_t)((uint64_t)a * (uint64_t)b);
        if (a == 0) return false;
        if (a == -1 && b == INT64_MIN) return true;
        return *out / a != b;
    }
std::optional<int64_t> ParseScannerIntegerLiteralCapped(const std::string& textIn, int64_t cap) {
        if (textIn == "true") return (int64_t)1;
        if (textIn == "false") return (int64_t)0;
        std::string text = textIn;
        if (!text.empty() && (text.back() == 'u' || text.back() == 'U'
                           || text.back() == 'l' || text.back() == 'L'))
            return std::nullopt;   // suffixed literal - codegen's type differs from ours
        bool neg = false;
        size_t pos = 0;
        if (!text.empty() && text[0] == '-') { neg = true; pos = 1; }
        if (pos >= text.size()) return std::nullopt;
        int base = 10;
        if (text.size() > pos + 1 && text[pos] == '0')
        {
            char c = text[pos + 1];
            if (c == 'x' || c == 'X')      { base = 16; pos += 2; }
            else if (c == 'b' || c == 'B') { base = 2;  pos += 2; }
            else return std::nullopt;      // C octal (leading 0) - not folded here
        }
        if (pos >= text.size()) return std::nullopt;
        uint64_t v = 0;
        auto res = std::from_chars(text.data() + pos, text.data() + text.size(), v, base);
        if (res.ec != std::errc() || res.ptr != text.data() + text.size()) return std::nullopt;
        if (v > (uint64_t)cap) return std::nullopt;
        int64_t out = neg ? -(int64_t)v : (int64_t)v;
        return (out >= -cap && out <= cap) ? std::optional<int64_t>(out) : std::nullopt;
    }
std::optional<int64_t> ParseScannerIntegerLiteral(const std::string& textIn) {
        return ParseScannerIntegerLiteralCapped(textIn, INT32_MAX);
    }
std::string getDirectDeclName(CFlatParser::DirectDeclaratorContext* d)
{
    if (!d) return "";
    // C-style array form: (Identifier | Move) '[' assignmentExpression ']'
    if (d->assignmentExpression())
        return d->Identifier() ? d->Identifier()->getText() : "move";
    return d->getText();
}
bool HasParameterArrayDeclarator(CFlatParser::DeclarationSpecifiersContext* specs)
{
    auto* param = specs != nullptr
        ? RuleAs<CFlatParser::ParameterDeclarationContext>(specs->parent) : nullptr;
    if (param == nullptr || param->declarator() == nullptr) return false;
    auto* direct = param->declarator()->directDeclarator();
    return direct != nullptr && direct->assignmentExpression() != nullptr;
}
bool TypeArgHasUnique(CFlatParser::TypeParameterEntryContext* entry)
{
    return entry != nullptr && entry->Identifier() != nullptr
        && entry->Identifier()->getText() == "unique";
}
std::string LegacyUniqueSubstitutionSpelling(const LLVMBackend* compiler,
                                                    const std::string& resolved)
{
    if (compiler == nullptr || !compiler->IsCoreUniqueType(resolved)) return resolved;
    std::string pointee = MangledGenericArgument(*compiler, resolved);
    if (compiler->IsInterfaceType(pointee))
        return pointee;
    return pointee + "*";
}
uint64_t CoreUniqueDeclaredAllocAlign(const LLVMBackend* compiler,
                                             const std::string& typeName)
{
    if (compiler == nullptr || !compiler->IsCoreUniqueType(typeName)) return 0;
    std::string alignArg = MangledGenericArgument(*compiler, typeName, 1);
    if (!alignArg.empty() && alignArg.front() == '.') alignArg.erase(0, 1);
    if (alignArg.empty()) return 0;
    for (char c : alignArg)
        if (c < '0' || c > '9') return 0;
    return std::strtoull(alignArg.c_str(), nullptr, 10);
}
void ShapeCoreUniqueCtorArg(const LLVMBackend* compiler,
                                   LLVMBackend::NamedVariable& ctorArg,
                                   const std::string& uniqueTypeName, llvm::Value* value)
{
    const std::string pointee = MangledGenericArgument(*compiler, uniqueTypeName);
    if (compiler != nullptr && compiler->IsInterfaceType(pointee))
    {
        bool fat = value != nullptr && value->getType()->isStructTy();
        std::string argType = fat ? pointee : ctorArg.TypeAndValue.TypeName;
        if (argType.empty()) argType = pointee;
        ctorArg.TypeAndValue.TypeName = argType;
        ctorArg.TypeAndValue.Pointer = !fat;
        ctorArg.TypeAndValue.IsInterface = compiler->IsInterfaceType(argType);
        ctorArg.TypeAndValue.IsInterfacePointer = false;
    }
    else
    {
        ctorArg.TypeAndValue.TypeName = pointee;
        ctorArg.TypeAndValue.Pointer = true;
    }
    ctorArg.TypeAndValue.ElemPointer = false;
    ctorArg.TypeAndValue.PointerDepth = 0;
}
void CanonicalizeUniqueSigComponent(LLVMBackend* compiler, std::string& typeName,
                                           bool& pointer, int& pointerDepth,
                                           std::string* cxxUniqueError)
{
    if (compiler == nullptr || pointer || !compiler->IsCoreUniqueType(typeName)) return;
    std::string pointee = MangledGenericArgument(*compiler, typeName);
    if (compiler->IsInterfaceType(pointee)) return;
    if (compiler->IsCxxUniquePtrPointee(pointee))
    {
        std::string localError;
        std::string& error = cxxUniqueError != nullptr ? *cxxUniqueError : localError;
        std::string cxxUniqueType = compiler->CxxUniquePtrForUniqueKeyword(pointee, error);
        if (!cxxUniqueType.empty())
        {
            typeName = std::move(cxxUniqueType);
            return;
        }
    }
    typeName = pointee;
    pointer = true;
    pointerDepth = 1;
}
bool CanDesugarUniqueTypeArg(const LLVMBackend* compiler, const std::string& base,
                                    bool hasPointer, int pointerDepth, bool hasArrayView,
                                    bool baseIsGenericInstantiation)
{
    if (compiler == nullptr || hasArrayView || base.empty() || base == "void") return false;
    if (base.find('*') != std::string::npos || base.find('[') != std::string::npos) return false;
    // The interface answer must be the SAME in both passes: interfaceTable is still empty during
    // the forward scan, so the scan's own interface-definition set stands in for it there.
    if (compiler->IsInterfaceTypeArgKey(base)) return !hasPointer;
    if (!hasPointer || pointerDepth != 1) return false;
    // IsTypeArgTypeKey also answers for a name the FORWARD SCAN has only seen, so the scanner's
    // opaque shell is named the same as the instantiation the codegen pass builds. An unbound
    // template parameter is in neither set and keeps the qualifier prefix.
    // baseIsGenericInstantiation: the caller MANGLED this base itself from a nested generic spec,
    // so no registry holds it yet - the other pass registers it before it asks. Without it the two
    // passes disagreed on `unique dictionary<string, double>*`.
    return compiler->IsKnownTypeName(base) || compiler->IsTypeArgTypeKey(base)
        || baseIsGenericInstantiation;
}
bool NamesEnclosingTypeParameter(antlr4::tree::ParseTree* node, const std::string& name)
{
    for (auto* cur = node; cur != nullptr; cur = cur->parent)
    {
        CFlatParser::GenericTypeParametersContext* generic = nullptr;
        if (auto* fn = RuleAs<CFlatParser::FunctionDefinitionContext>(cur))
            generic = fn->genericTypeParameters();
        else if (auto* sd = RuleAs<CFlatParser::StructDefinitionContext>(cur))
            generic = sd->genericTypeParameters();
        else if (auto* cd = RuleAs<CFlatParser::ClassDefinitionContext>(cur))
            generic = cd->genericTypeParameters();
        if (generic == nullptr || generic->typeParameterList() == nullptr) continue;
        for (auto* entry : generic->typeParameterList()->typeParameterEntry())
        {
            if (entry->valueParameterDeclaration() != nullptr || entry->typeSpecifier() == nullptr)
                continue;
            auto* gid = entry->typeSpecifier()->genericIdentifier();
            if (gid != nullptr && gid->Identifier() != nullptr
                && gid->genericTypeParameters() == nullptr
                && gid->Identifier()->getText() == name)
                return true;
        }
    }
    return false;
}
bool UniqueDeclPointeeIsUnbound(const LLVMBackend* compiler, antlr4::tree::ParseTree* node,
                                       const std::string& name)
{
    if (compiler == nullptr || name.empty()) return false;
    if (compiler->IsKnownTypeName(name) || compiler->IsTypeArgTypeKey(name)) return false;
    return NamesEnclosingTypeParameter(node, name);
}
bool TypeArgHasAlias(CFlatParser::TypeParameterEntryContext* entry)
{
    return entry != nullptr && entry->Identifier() != nullptr
        && entry->Identifier()->getText() == "alias";
}
bool IsValueParameterDeclaration(CFlatParser::TypeParameterEntryContext* entry)
{
    return entry != nullptr && entry->valueParameterDeclaration() != nullptr;
}
std::string ValueParameterTypeSpelling(CFlatParser::TypeParameterEntryContext* entry)
{
    auto* decl = entry != nullptr ? entry->valueParameterDeclaration() : nullptr;
    return decl != nullptr && decl->valueParameterType() != nullptr
        ? decl->valueParameterType()->getText() : std::string{};
}
bool IsDecimalIntegerSpelling(const std::string& text)
{
    if (text.empty()) return false;
    size_t start = text[0] == '-' ? 1 : 0;
    if (start == text.size()) return false;
    for (size_t i = start; i < text.size(); i++)
        if (text[i] < '0' || text[i] > '9') return false;
    return true;
}
int64_t ParseValueArg(const std::string& text)
{
    uint64_t out = 0;
    size_t start = (!text.empty() && text[0] == '-') ? 1 : 0;
    auto res = std::from_chars(text.data() + start, text.data() + text.size(), out);
    if (res.ec != std::errc() || res.ptr != text.data() + text.size()) return 0;
    // Negated in uint64 so INT64_MIN's magnitude, which int64 cannot hold, still round-trips.
    if (start == 1) return out <= (uint64_t)INT64_MAX + 1 ? (int64_t)(0 - out) : 0;
    // A positive value above INT64_MAX is a u64 bit pattern (FoldCompileTimeValueArgSpelling).
    return (int64_t)out;
}
CFlatParser::NewExpressionContext* RawNewArrayValueOf(antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return nullptr;
    if (auto* newExpr = RuleAs<CFlatParser::NewExpressionContext>(node))
        return newExpr->assignmentExpression() != nullptr ? newExpr : nullptr;
    if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
    {
        if (conditional->Question() != nullptr)
        {
            if (auto* v = RawNewArrayValueOf(conditional->expression())) return v;
            return RawNewArrayValueOf(conditional->conditionalExpression());
        }
        if (conditional->QuestionQuestion() != nullptr)
        {
            if (auto* v = RawNewArrayValueOf(operatorlevel::FirstOperand(conditional))) return v;
            return RawNewArrayValueOf(conditional->conditionalExpression());
        }
        return RawNewArrayValueOf(operatorlevel::FirstOperand(conditional));
    }
    if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
        return RawNewArrayValueOf(assignment->conditionalExpression());
    if (auto* ctx = TreeAs<antlr4::ParserRuleContext>(node))
    {
        // A single-child pass-through link in the expression chain (or a parenthesized
        // expression) carries the same value; anything wider is not the value side.
        if (ctx->children.size() == 1)
            return RawNewArrayValueOf(ctx->children[0]);
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(ctx);
            primary != nullptr && primary->expression() != nullptr)
            return RawNewArrayValueOf(primary->expression());
    }
    return nullptr;
}
std::string MainListener::NewExpressionElementTypeName(CFlatParser::NewExpressionContext* ctx,
    uint32_t* aliasConstMask)
{
    if (ctx == nullptr) return {};
    std::string typeName;
    uint32_t mask = 0;
    if (auto* typeSpec = ctx->typeSpecifier(); typeSpec != nullptr && typeSpec->typeName() != nullptr)
    {
        // Inline `(const T)` / `const(T)`: the same whole-word resolution as a cast or declaration.
        auto nested = ParseTypeName(typeSpec->typeName(), false, ctx);
        nested.ApplyWholeWordConst();
        typeName = nested.TypeName + std::string(nested.ValuePointerDepth(), '*');
        mask = nested.ConstMask;
    }
    else
    {
        typeName = ParseTypeSpecifierName(ctx->typeSpecifier(), ctx->multiWordTypeSuffix());
        mask = Compiler(ctx)->ResolveTypeAliasConstMask(typeName)
            | LLVMBackend::TypeAndValue::ConstBitsBelow(
                SubstitutedConstDepth(ctx->typeSpecifier(), ctx->multiWordTypeSuffix()));
        typeName = Compiler(ctx)->ResolveTypeAlias(typeName);
    }
    // Leading `const` in `new const T*`: the innermost pointee, as `(const T)` spells it.
    if (ctx->typeQualifier() != nullptr) mask |= 1u;
    if (aliasConstMask != nullptr) *aliasConstMask = mask;
    if (ctx->pointer() != nullptr)
        typeName.append(ctx->pointer()->Star().size(), '*');
    if (aliasConstMask == nullptr)
        return JoinConstTypeArgument(typeName, ContiguousLowConstLevels(mask));
    return typeName;
}
bool IsChainedAssignmentShape(antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return false;
    if (auto* assign = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
        assign != nullptr)
    {
        if (HasAssignmentOperator(assign)) return true;
        if (assign->assignmentExpression() != nullptr)
            return IsChainedAssignmentShape(assign->assignmentExpression());
    }
    if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
        primary != nullptr)
        return primary->expression() != nullptr && primary->children.size() == 3
            && IsChainedAssignmentShape(primary->expression());
    if (auto* ctxRule = TreeAs<antlr4::ParserRuleContext>(node);
        ctxRule != nullptr && ctxRule->children.size() == 1)
        return IsChainedAssignmentShape(ctxRule->children[0]);
    return false;
}
// True when node is inside a selected arm of '?:' or '??' in this expression (not its condition or left side).
bool IsInConditionalArm(antlr4::tree::ParseTree* node)
{
    for (antlr4::tree::ParseTree* child = node, *up = node != nullptr ? node->parent : nullptr; up != nullptr;
         child = up, up = up->parent)
    {
        if (RuleAs<CFlatParser::CompoundStatementContext>(up) != nullptr
            || RuleAs<CFlatParser::LambdaExpressionContext>(up) != nullptr)
            return false;
        if (RuleAs<CFlatParser::ConditionalExpressionContext>(up) != nullptr
            && up->children.size() > 1 && child != up->children[0])
            return true;
    }
    return false;
}
bool FillGenericValueDefaults(const LLVMBackend& compiler, const std::string& templateName,
                                     size_t paramCount, std::vector<std::string>& typeArgs)
{
    const auto* defaults = GenericValueDefaultsFor(compiler, templateName);
    if (defaults == nullptr) return typeArgs.size() >= paramCount;
    while (typeArgs.size() < paramCount && typeArgs.size() < defaults->size()
           && !(*defaults)[typeArgs.size()].empty())
        typeArgs.push_back((*defaults)[typeArgs.size()]);
    return typeArgs.size() >= paramCount;
}
bool TemplateHasGenericDefaults(const LLVMBackend& compiler, const std::string& templateName)
{
    const auto* defaults = GenericValueDefaultsFor(compiler, templateName);
    if (defaults == nullptr) return false;
    for (const auto& d : *defaults)
        if (!d.empty()) return true;
    return false;
}
bool StripAliasQualifier(std::string& name)
{
    if (name.compare(0, kAliasQualifierPrefixLen, kAliasQualifierPrefix) == 0)
    {
        name.erase(0, kAliasQualifierPrefixLen);
        return true;
    }
    return false;
}
void StripOwnershipQualifiers(std::string& name)
{
    StripAliasQualifier(name);
}
std::string MangleTypeArg(const LLVMBackend* compiler, const std::string& typeName)
{
    if (compiler == nullptr) return typeName;
    LLVMBackend::TypeAndValue type;
    type.TypeName = typeName;
    return MangleType(*compiler, type);
}
std::string SpellFunctionParameterValueType(
    const LLVMBackend& compiler, const LLVMBackend::TypeAndValue& type)
{
    std::string spelling = SpellType(compiler, type);
    const int depth = type.ValuePointerDepth();
    const uint32_t pointeeConst = static_cast<uint32_t>(type.PointeeConstMask());
    int constDepth = 0;
    while (constDepth < depth && (pointeeConst & (1u << constDepth)) != 0)
        ++constDepth;
    return JoinConstTypeArgument(spelling, constDepth);
}
uint32_t UsingWholeWordConstMask(LLVMBackend* compiler, const std::string& target, size_t suffixStars)
{
    const std::string resolved = compiler->ResolveTypeAlias(target);
    size_t depth = suffixStars;
    for (auto it = resolved.rbegin(); it != resolved.rend() && *it == '*'; ++it) ++depth;
    return LLVMBackend::TypeAndValue::ConstBitsThrough(static_cast<int>(depth));
}
void RegisterPureRenameAlias(LLVMBackend* compiler, CFlatParser::UsingDeclarationContext* ctx)
{
    if (compiler == nullptr || ctx == nullptr) return;
    if (ctx->Identifier() == nullptr) return;  // `using "name" = T;` keys on a string literal
    // A pointer/array suffix means the alias is not a pure rename.
    if (ctx->pointer() != nullptr || ctx->arrayTypeSuffix() != nullptr) return;
    auto* typeSpec = ctx->typeSpecifier();
    if (typeSpec == nullptr) return;
    PrimitiveTypeError targetError;
    std::string targetSpelling = CanonicalTypeSpecifierText(
        typeSpec, ctx->multiWordTypeSuffix(), false, &targetError);
    if (HasPrimitiveTypeError(targetError)) return;
    std::string target = compiler->ResolveQualifiedName(targetSpelling);
    if (IsUnparameterizedNamedTypeSpecifier(typeSpec))
    {
        const std::string contextual = ResolveContextualTypeName(compiler,
            typeSpec->getText(), target, typeSpec,
            EnclosingAggregateNamesFromContext(compiler, typeSpec),
            NamespaceNameFromContext(compiler, typeSpec));
        if (!contextual.empty()) target = contextual;
    }
    std::string alias = ctx->Identifier()->getText();
    if (alias == target || !IsBareTypeName(target)) return;
    compiler->RegisterManglingAlias(alias, target);
}
std::string ResolveTypeArgSpelling(const LLVMBackend* compiler, const std::string& arg)
{
    if (compiler == nullptr || arg.empty()) return arg;
    bool isView = arg.ends_with("[]");
    size_t end = isView ? arg.size() - 2 : arg.size();
    int stars = 0;
    while (end > 0 && arg[end - 1] == '*') { end--; stars++; }
    if (end == 0) return arg;
    std::string core = arg.substr(0, end);
    std::string resolved = compiler->ResolveTypeArgBaseName(core);
    if (FoldPointerAliasArg(compiler, resolved, stars))
        return resolved + std::string(stars, '*') + (isView ? "[]" : "");
    if (resolved == core) return arg;
    return resolved + arg.substr(end);
}
CFlatParser::GenericTypeParametersContext* GenericSpecOf(
    CFlatParser::TypeSpecifierContext* ts, std::string& base)
{
    base.clear();
    if (ts == nullptr) return nullptr;
    if (auto* q = ts->qualifiedGenericIdentifier())
    {
        // The lexer token for a soft-keyword component such as `std.function` is Function,
        // not Identifier, so reconstruct the qualified base from the text rather than dropping
        // that component from the C++ template identity.
        std::string text = q->getText();
        size_t lt = text.find('<');
        base = text.substr(0, lt == std::string::npos ? text.size() : lt);
        return q->genericTypeParameters();
    }
    if (auto* g = ts->genericIdentifier())
    {
        if (g->Identifier() == nullptr) return nullptr;
        base = g->Identifier()->getText();
        return g->genericTypeParameters();
    }
    return nullptr;
}
std::string ResolveAliasedNestedGenericBase(
    LLVMBackend* compiler, CFlatParser::TypeSpecifierContext* typeSpec, const std::string& spelledBase)
{
    if (compiler == nullptr || typeSpec == nullptr) return spelledBase;
    auto* qualified = typeSpec->qualifiedGenericIdentifier();
    if (qualified == nullptr || qualified->genericTypeParameters() == nullptr
        || qualified->Identifier() == nullptr)
        return spelledBase;
    std::vector<std::string> parts{ qualified->Identifier()->getText() };
    for (auto* component : qualified->memberNameToken())
        parts.push_back(component->getText());
    if (parts.size() < 2) return spelledBase;
    std::string ownerSpelling;
    for (size_t i = 0; i + 1 < parts.size(); ++i)
        ownerSpelling += (ownerSpelling.empty() ? "" : ".") + parts[i];
    const std::string qualifiedOwner = compiler->ResolveQualifiedName(ownerSpelling);
    const std::string owner = compiler->ResolveTypeAlias(qualifiedOwner);
    if (owner == qualifiedOwner && !compiler->IsDataStructure(owner))
        return spelledBase;
    return owner + "." + parts.back();
}
std::string NamespaceNameFromContext(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    std::vector<CFlatParser::NamespaceDefinitionContext*> namespaces;
    for (auto* parent = node; parent != nullptr; parent = parent->parent)
        if (auto* ns = RuleAs<CFlatParser::NamespaceDefinitionContext>(parent))
            namespaces.push_back(ns);
    std::string name;
    for (auto it = namespaces.rbegin(); it != namespaces.rend(); ++it)
        for (auto* id : (*it)->Identifier())
            name += (name.empty() ? "" : ".") + id->getText();
    return name.empty() && compiler != nullptr ? compiler->GetCurrentNamespace() : name;
}
bool IsUnparameterizedNamedTypeSpecifier(CFlatParser::TypeSpecifierContext* typeSpec)
{
    if (typeSpec == nullptr) return false;
    if (typeSpec->rootQualifiedTypeName() != nullptr) return true;
    if (auto* qualified = typeSpec->qualifiedGenericIdentifier(); qualified != nullptr)
        return qualified->genericTypeParameters() == nullptr;
    if (auto* generic = typeSpec->genericIdentifier(); generic != nullptr)
        return generic->genericTypeParameters() == nullptr;
    return false;
}
std::vector<std::string> NamedTypePathFromContext(CFlatParser::TypeSpecifierContext* typeSpec)
{
    std::vector<std::string> path;
    if (!IsUnparameterizedNamedTypeSpecifier(typeSpec)) return path;
    if (auto* qualified = typeSpec->qualifiedGenericIdentifier())
    {
        path.push_back(qualified->Identifier()->getText());
        for (auto* member : qualified->memberNameToken()) path.push_back(member->getText());
    }
    else if (auto* generic = typeSpec->genericIdentifier())
        path.push_back(generic->Identifier()->getText());
    else if (typeSpec->rootQualifiedTypeName() != nullptr)
    {
        std::string name = RootQualifiedTypeSpelling(typeSpec);
        size_t start = 0;
        while (start <= name.size())
        {
            const size_t dot = name.find('.', start);
            path.push_back(name.substr(start, dot == std::string::npos ? dot : dot - start));
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
    }
    return path;
}
namespace
{
std::vector<antlr4::ParserRuleContext*> EnclosingAggregateDefinitionsFromContext(
    antlr4::tree::ParseTree* node)
{
    std::vector<antlr4::ParserRuleContext*> definitions;
    for (auto* parent = node != nullptr ? node->parent : nullptr;
         parent != nullptr; parent = parent->parent)
    {
        if (RuleAs<CFlatParser::NestedAggregateFieldContext>(parent) != nullptr
            || RuleAs<CFlatParser::StructDefinitionContext>(parent) != nullptr
            || RuleAs<CFlatParser::ClassDefinitionContext>(parent) != nullptr
            || RuleAs<CFlatParser::ProgramDefinitionContext>(parent) != nullptr)
            definitions.push_back(TreeAs<antlr4::ParserRuleContext>(parent));
    }
    return definitions;
}

std::vector<CFlatParser::AggregateMemberContext*> AggregateMembersFromDefinition(
    antlr4::ParserRuleContext* definition)
{
    if (auto* nested = RuleAs<CFlatParser::NestedAggregateFieldContext>(definition))
        return nested->aggregateMember();
    if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(definition))
        return structure->aggregateMember();
    if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(definition))
        return classDefinition->aggregateMember();
    return {};
}
}

bool HasNestedAggregatePathInContext(antlr4::tree::ParseTree* useSite,
    size_t aggregateIndex, const std::vector<std::string>& path)
{
    if (path.empty()) return false;
    const auto definitions = EnclosingAggregateDefinitionsFromContext(useSite);
    if (aggregateIndex >= definitions.size()) return false;
    auto* owner = definitions[aggregateIndex];
    auto hasPath = [&](auto&& self, antlr4::tree::ParseTree* aggregate, size_t part) -> bool
    {
        auto* definition = TreeAs<antlr4::ParserRuleContext>(aggregate);
        for (auto* member : AggregateMembersFromDefinition(definition))
        {
            if (part + 1 == path.size())
                if (auto* alias = member->usingDeclaration(); alias != nullptr
                    && alias->Identifier() != nullptr
                    && alias->Identifier()->getText() == path[part])
                    return true;
            antlr4::tree::ParseTree* nested = member->nestedAggregateField();
            if (nested == nullptr) nested = member->structDefinition();
            if (nested == nullptr) nested = member->classDefinition();
            if (nested == nullptr) continue;
            auto* nestedDefinition = TreeAs<antlr4::ParserRuleContext>(nested);
            const std::string nestedName = AggregateDefinitionName(nestedDefinition);
            if (nestedName != path[part]) continue;
            if (part + 1 == path.size() || self(self, nested, part + 1)) return true;
        }
        return false;
    };
    return hasPath(hasPath, owner, 0);
}
std::vector<EnclosingAggregateLookupScope> EnclosingAggregateScopesFromContext(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    if (compiler == nullptr) return {};
    auto scopes = EnclosingAggregateTypeScopesFromContext(compiler, node);
    if (!compiler->GetCurrentNamespace().empty())
        scopes.push_back({ compiler->GetCurrentNamespace(), nullptr });
    return scopes;
}
std::vector<EnclosingAggregateLookupScope> EnclosingAggregateTypeScopesFromContext(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    if (compiler == nullptr) return {};
    const auto definitions = EnclosingAggregateDefinitionsFromContext(node);
    // The namespace only prefixes entries built from the definitions.
    if (definitions.empty()) return {};
    std::string scope = NamespaceNameFromContext(compiler, node);
    std::vector<EnclosingAggregateLookupScope> scopes;
    for (auto it = definitions.rbegin(); it != definitions.rend(); ++it)
    {
        const std::string name = AggregateDefinitionName(*it);
        if (name.empty()) continue;
        scope += (scope.empty() ? "" : ".") + name;
        scopes.push_back({ scope, *it });
    }
    std::reverse(scopes.begin(), scopes.end());
    return scopes;
}
std::vector<std::string> EnclosingAggregateNamesFromContext(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    if (compiler == nullptr) return {};
    const auto scopes = EnclosingAggregateTypeScopesFromContext(compiler, node);
    std::vector<std::string> aggregateNames;
    aggregateNames.reserve(scopes.size());
    for (const auto& scope : scopes) aggregateNames.push_back(scope.Name);
    return aggregateNames;
}
std::string AggregateDefinitionName(antlr4::ParserRuleContext* definition)
{
    if (auto* nested = RuleAs<CFlatParser::NestedAggregateFieldContext>(definition))
    {
        const auto names = nested->directDeclarator();
        if (!names.empty()) return names[0]->getText();
    }
    if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(definition))
        return structure->directDeclarator()->getText();
    if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(definition))
        return classDefinition->directDeclarator()->getText();
    if (auto* program = RuleAs<CFlatParser::ProgramDefinitionContext>(definition))
        return program->directDeclarator()->getText();
    return {};
}
std::string ResolveContextualTypeName(LLVMBackend* compiler,
    const std::string& spelled, const std::string& resolvedName,
    CFlatParser::TypeSpecifierContext* typeSpec,
    const std::vector<std::string>& aggregateScopes, const std::string& namespaceName)
{
    if (compiler == nullptr || spelled.empty()) return {};
    auto isKnownType = [compiler](const std::string& candidate)
    {
        return compiler->IsKnownTypeName(candidate) || compiler->IsTypeArgTypeKey(candidate);
    };
    const auto typePath = NamedTypePathFromContext(typeSpec);
    const auto contextScopes = EnclosingAggregateTypeScopesFromContext(compiler, typeSpec);
    for (size_t i = 0; i < contextScopes.size(); i++)
    {
        if (i >= aggregateScopes.size()) break;
        const std::string& candidateScope = aggregateScopes[i];
        if (!candidateScope.empty())
        {
            const bool declaredInAggregate =
                HasNestedAggregatePathInContext(typeSpec, i, typePath);
            if (AggregateDefinitionName(contextScopes[i].Definition) == spelled)
                return candidateScope;
            const std::string candidate = candidateScope + "." + spelled;
            const bool ambiguousScope = compiler->IsNamespace(candidateScope);
            if ((!ambiguousScope || declaredInAggregate)
                && (isKnownType(candidate) || declaredInAggregate))
                return candidate;
        }
    }
    const size_t memberDot = spelled.find('.');
    if (memberDot != std::string::npos)
    {
        const std::string owner = spelled.substr(0, memberDot);
        for (std::string scope = namespaceName; !scope.empty(); )
        {
            const std::string ownerCandidate = scope + "." + owner;
            if (isKnownType(ownerCandidate))
            {
                const std::string candidate = scope + "." + spelled;
                if (isKnownType(candidate)) return candidate;
            }
            const size_t dot = scope.rfind('.');
            if (dot == std::string::npos) break;
            scope.resize(dot);
        }
    }
    if (isKnownType(resolvedName)) return {};
    return {};
}
// A struct nested in a generic instance's body names the instance's own nested type ("B<int>.I"),
// not the template's ("B.I"). Empty when no enclosing aggregate is being parsed for an instance.
static std::string NestedInstanceOwner(LLVMBackend* compiler, antlr4::tree::ParseTree* definition)
{
    std::string path;
    for (auto* up = definition; up != nullptr; up = up->parent)
    {
        if (auto instance = compiler->ActiveAggregateInstance(TreeAs<antlr4::ParserRuleContext>(up));
            !instance.empty())
            return path.empty() ? instance : instance + "." + path;
        std::string name;
        if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(up))
            name = structure->directDeclarator()->getText();
        else if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(up))
            name = classDefinition->directDeclarator()->getText();
        if (!name.empty()) path = path.empty() ? name : name + "." + path;
    }
    return {};
}
std::string SharedStaticOwnerAt(LLVMBackend* compiler, antlr4::tree::ParseTree* use)
{
    if (compiler == nullptr || !compiler->hasSharedStatics_) return {};
    // An interpolation segment is parsed on its own: continue the walk from its host.
    for (auto* start : { use, compiler->interpolationHost_ })
    {
        for (auto* node = start; node != nullptr; node = node->parent)
        {
            if (RuleAs<CFlatParser::StructDefinitionContext>(node) != nullptr
                || RuleAs<CFlatParser::ClassDefinitionContext>(node) != nullptr)
            {
                // A generic template's body being parsed for an instance names that instance.
                if (auto instance = compiler->ActiveAggregateInstance(TreeAs<antlr4::ParserRuleContext>(node));
                    !instance.empty())
                    return instance;
                if (auto nested = NestedInstanceOwner(compiler, node); !nested.empty())
                    return nested;
                return EnclosingAggregateScopeFromContext(compiler, start);
            }
            // Outside every aggregate: only an implicit 'this' can name a member.
            if (RuleAs<CFlatParser::CompilationUnitContext>(node) != nullptr)
                return compiler->FrameMemberOwner();
        }
    }
    return compiler->FrameMemberOwner();
}
std::string FindSharedStaticAt(LLVMBackend* compiler, antlr4::tree::ParseTree* use, const std::string& name)
{
    const std::string owner = SharedStaticOwnerAt(compiler, use);
    if (compiler == nullptr) return {};
    const std::string found = compiler->LexicalSharedStaticOwner(owner, name);
    return found.empty() ? std::string() : found + "." + name;
}
std::vector<EnclosingAggregateLookupScope> EnclosingAggregateScopesForCall(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    return EnclosingAggregateScopesFromContext(compiler, node);
}
std::vector<EnclosingAggregateLookupScope> EnclosingAggregateScopesFromName(
    const std::string& scopeName)
{
    std::vector<EnclosingAggregateLookupScope> scopes;
    std::string prefix;
    size_t begin = 0;
    while (begin < scopeName.size())
    {
        const size_t end = scopeName.find('.', begin);
        const std::string part = scopeName.substr(begin,
            end == std::string::npos ? std::string::npos : end - begin);
        prefix += (prefix.empty() ? "" : ".") + part;
        scopes.push_back({ prefix, nullptr });
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    std::reverse(scopes.begin(), scopes.end());
    return scopes;
}
std::string EnclosingAggregateScopeFromContext(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    const auto scopes = EnclosingAggregateScopesFromContext(compiler, node);
    return scopes.empty() ? std::string{} : scopes.front().Name;
}
bool IsCompleteClassBodyUse(antlr4::tree::ParseTree* node)
{
    for (auto* parent = node != nullptr ? node->parent : nullptr; parent != nullptr; parent = parent->parent)
    {
        if (RuleAs<CFlatParser::CompoundStatementContext>(parent) != nullptr) return true;
        if (RuleAs<CFlatParser::AggregateMemberContext>(parent) != nullptr) return false;
    }
    return false;
}
bool HasVisibleNonGenericAggregateName(
    const EnclosingAggregateLookupScope& scope, const std::string& name,
    antlr4::tree::ParseTree* useSite)
{
    auto* use = TreeAs<antlr4::ParserRuleContext>(useSite);
    if (scope.Definition == nullptr || use == nullptr || use->getStart() == nullptr) return false;
    const size_t useToken = use->getStart()->getTokenIndex();
    const bool completeClass = IsCompleteClassBodyUse(useSite);
    auto matches = [&](antlr4::ParserRuleContext* definition,
                       CFlatParser::DirectDeclaratorContext* declarator,
                       bool isGeneric)
    {
        return definition != nullptr && definition->getStart() != nullptr && declarator != nullptr
            && !isGeneric && declarator->getText() == name
            && (completeClass || definition->getStart()->getTokenIndex() < useToken);
    };
    if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(scope.Definition))
    {
        for (auto* member : structure->aggregateMember())
        {
            if (auto* nested = member->structDefinition(); nested != nullptr
                && matches(nested, nested->directDeclarator(), nested->genericTypeParameters() != nullptr))
                return true;
            if (auto* nested = member->classDefinition(); nested != nullptr
                && matches(nested, nested->directDeclarator(), nested->genericTypeParameters() != nullptr))
                return true;
        }
    }
    else if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(scope.Definition))
    {
        for (auto* member : classDefinition->aggregateMember())
        {
            if (auto* nested = member->structDefinition(); nested != nullptr
                && matches(nested, nested->directDeclarator(), nested->genericTypeParameters() != nullptr))
                return true;
            if (auto* nested = member->classDefinition(); nested != nullptr
                && matches(nested, nested->directDeclarator(), nested->genericTypeParameters() != nullptr))
                return true;
        }
    }
    return false;
}
// Namespace-scope analogue of HasVisibleNonGenericAggregateName. A non-template type `name` declared
// directly in the use's namespace or an enclosing one hides a generic template of that name further
// out, wherever it is declared in the file (CFlat namespace lookup is order-independent, as QUALORDER).
// Walks the namespace chain innermost first.
bool NonGenericNamespaceTypeHides(LLVMBackend* compiler, antlr4::tree::ParseTree* useSite,
    const std::string& name)
{
    if (compiler == nullptr || name.empty() || name.find('.') != std::string::npos) return false;
    std::string ns = NamespaceNameFromContext(compiler, useSite);
    while (!ns.empty())
    {
        const std::string key = ns + "." + name;
        if (compiler->IsGenericTemplateKey(key)) return false;
        if (compiler->IsNonGenericNamespaceTypeKey(key)) return true;
        const size_t dot = ns.rfind('.');
        ns = dot == std::string::npos ? std::string{} : ns.substr(0, dot);
    }
    return false;
}
bool HasEnclosingAggregateContext(antlr4::tree::ParseTree* node)
{
    for (auto* parent = node != nullptr ? node->parent : nullptr;
         parent != nullptr; parent = parent->parent)
        if (RuleAs<CFlatParser::StructDefinitionContext>(parent) != nullptr
            || RuleAs<CFlatParser::ClassDefinitionContext>(parent) != nullptr)
            return true;
    return false;
}
bool IsAggregateMemberDeclarationTypeUse(antlr4::tree::ParseTree* node)
{
    for (auto* parent = node != nullptr ? node->parent : nullptr;
         parent != nullptr; parent = parent->parent)
    {
        if (RuleAs<CFlatParser::FunctionDefinitionContext>(parent) != nullptr)
            return false;
        if (auto* member = RuleAs<CFlatParser::AggregateMemberContext>(parent))
            return member->declaration() != nullptr;
    }
    return false;
}
bool GenericTemplateDeclaredBeforeUse(
    LLVMBackend* compiler, const std::string& base, antlr4::tree::ParseTree* useSite)
{
    auto* useContext = TreeAs<antlr4::ParserRuleContext>(useSite);
    if (compiler == nullptr || useContext == nullptr || useContext->getStart() == nullptr) return true;
    auto* definition = compiler->GetGenericTemplateDefinitionContext(base);
    return definition == nullptr || definition->getStart() == nullptr
        || definition->getStart()->getTokenIndex() < useContext->getStart()->getTokenIndex();
}
bool GenericTemplateKeyNestedInScope(const std::string& key, const std::string& scope)
{
    return !scope.empty() && key.size() > scope.size()
        && key.compare(0, scope.size(), scope) == 0 && key[scope.size()] == '.';
}
bool GenericTemplateKeyNestedInAnyScope(
    const std::string& key, const std::vector<EnclosingAggregateLookupScope>& scopes)
{
    for (const auto& scope : scopes)
        if (GenericTemplateKeyNestedInScope(key, scope.Name)) return true;
    return false;
}
std::string ResolveGenericTemplateBaseAtScope(
    LLVMBackend* compiler, const std::string& spelledBase,
    const std::vector<EnclosingAggregateLookupScope>& enclosingScopes,
    antlr4::tree::ParseTree* useSite, const std::string& lookupName,
    NonGenericRefusal* nonGenericRefusal)
{
    if (compiler == nullptr || spelledBase.empty()) return spelledBase;
    const std::string& lexicalName = lookupName.empty() ? spelledBase : lookupName;
    const bool lexicalBareName = lexicalName.find('.') == std::string::npos;
    const bool hasExactKey = compiler->IsGenericTemplateKey(spelledBase);
    if (lexicalBareName)
    {
        for (const auto& scope : enclosingScopes)
        {
            std::string nested = scope.Name + "." + lexicalName;
            if (compiler->IsGenericTemplateKey(nested))
            {
                if (IsAggregateMemberDeclarationTypeUse(useSite)
                    && !GenericTemplateDeclaredBeforeUse(compiler, nested, useSite))
                {
                    std::string fallback = hasExactKey ? spelledBase
                        : compiler->ResolveGenericBaseAlias(spelledBase);
                    if (!compiler->IsGenericTemplateKey(fallback)
                        || GenericTemplateKeyNestedInAnyScope(fallback, enclosingScopes)) return {};
                    return fallback;
                }
                return nested;
            }
            if (HasVisibleNonGenericAggregateName(scope, lexicalName, useSite))
            {
                if (nonGenericRefusal != nullptr) *nonGenericRefusal = NonGenericRefusal::EnclosingAggregate;
                return {};
            }
            // Namespace entry: the check walks the whole chain, so it runs HERE, before an outer
            // namespace's template is returned by a later loop entry.
            if (scope.Definition == nullptr && lexicalBareName
                && NonGenericNamespaceTypeHides(compiler, useSite, lexicalName))
            {
                if (nonGenericRefusal != nullptr) *nonGenericRefusal = NonGenericRefusal::EnclosingNamespace;
                return {};
            }
        }
    }
    if (lexicalBareName && NonGenericNamespaceTypeHides(compiler, useSite, lexicalName))
    {
        if (nonGenericRefusal != nullptr) *nonGenericRefusal = NonGenericRefusal::EnclosingNamespace;
        return {};
    }
    const std::string qualifiedSpelling = compiler->ResolveQualifiedName(spelledBase);
    if (!compiler->HasCxxAliasTemplate(qualifiedSpelling)
        && compiler->IsGenericBaseAlias(qualifiedSpelling))
        return compiler->ResolveGenericBaseAlias(qualifiedSpelling);
    if (compiler->HasCxxAliasTemplate(lexicalName)) return spelledBase;
    if (compiler->IsGenericBaseAlias(lexicalName))
        return compiler->ResolveGenericBaseAlias(lexicalName);
    if (hasExactKey)
    {
        if (IsAggregateMemberDeclarationTypeUse(useSite)
            && GenericTemplateKeyNestedInAnyScope(spelledBase, enclosingScopes)
            && !GenericTemplateDeclaredBeforeUse(compiler, spelledBase, useSite)) return {};
        return spelledBase;
    }
    std::string base = compiler->ResolveGenericBaseAlias(spelledBase);
    if (compiler->IsGenericTemplateKey(base))
    {
        if (IsAggregateMemberDeclarationTypeUse(useSite)
            && GenericTemplateKeyNestedInAnyScope(base, enclosingScopes)
            && !GenericTemplateDeclaredBeforeUse(compiler, base, useSite)) return {};
        return base;
    }
    for (const auto& scope : enclosingScopes)
    {
        std::string nested = scope.Name + "." + base;
        if (compiler->IsGenericTemplateKey(nested))
        {
            if (IsAggregateMemberDeclarationTypeUse(useSite)
                && !GenericTemplateDeclaredBeforeUse(compiler, nested, useSite))
            {
                std::string fallback = compiler->ResolveGenericTemplateBase(base);
                if (!compiler->IsGenericTemplateKey(fallback)
                    || (GenericTemplateKeyNestedInAnyScope(fallback, enclosingScopes)
                        && !GenericTemplateDeclaredBeforeUse(compiler, fallback, useSite))) return {};
                return fallback;
            }
            return nested;
        }
        if (HasVisibleNonGenericAggregateName(scope, base, useSite))
        {
            if (nonGenericRefusal != nullptr) *nonGenericRefusal = NonGenericRefusal::EnclosingAggregate;
            return {};
        }
    }
    return compiler->ResolveGenericTemplateBase(base);
}
std::string ResolveGenericTemplateSpellingAtScope(
    LLVMBackend* compiler, const std::string& spelledBase, std::vector<std::string>& args,
    const std::vector<EnclosingAggregateLookupScope>& enclosingScopes,
    antlr4::tree::ParseTree* useSite,
    const std::string& lookupName, bool report, NonGenericRefusal* nonGenericRefusal)
{
    if (compiler == nullptr || spelledBase.empty()) return spelledBase;
    // A unique<X> over a C++ class with no suitable delete is refused at the spelling, located.
    if (report)
        if (std::string msg = compiler->UnusableUniqueSpellingError(spelledBase, args); !msg.empty())
            // The declaration's own rule context (a use site is always inside one).
            for (auto* node = useSite; node != nullptr; node = node->parent)
                if (auto* site = TreeAs<antlr4::ParserRuleContext>(node))
                { MainListener::LogErrorContext(compiler, site, msg); break; }
    std::string base = ResolveGenericTemplateBaseAtScope(
        compiler, spelledBase, enclosingScopes, useSite, lookupName, nonGenericRefusal);
    if (base.empty() || base == spelledBase)
    {
        base = spelledBase;
        compiler->ResolveGenericAliasSpelling(base, args, report);
        base = ResolveGenericTemplateBaseAtScope(
            compiler, base, enclosingScopes, useSite, lookupName, nonGenericRefusal);
    }
    else if (compiler->HasCxxAliasTemplate(base))
        compiler->ResolveGenericAliasSpelling(base, args, report);
    else if (base == "unique" && compiler->IsGenericBaseAlias(spelledBase))
        compiler->ResolveGenericAliasSpelling(base, args, report);
    return base;
}
std::vector<EnclosingAggregateLookupScope> EnclosingScopesForLegacyScope(
    LLVMBackend* compiler, const std::string& scopeName, antlr4::tree::ParseTree* useSite)
{
    auto scopes = EnclosingAggregateScopesFromContext(compiler, useSite);
    if (scopeName.empty()) return scopes;
    // The legacy string names the scope being lowered (an instantiation may spell it differently
    // from the template's parse tree); the parse tree only supplies each level's definition.
    auto named = EnclosingAggregateScopesFromName(scopeName);
    for (auto& scope : named)
        for (const auto& candidate : scopes)
            if (candidate.Name == scope.Name) { scope.Definition = candidate.Definition; break; }
    return named;
}
std::string ResolveGenericTemplateBaseAtScope(
    LLVMBackend* compiler, const std::string& spelledBase, const std::string& enclosingScope,
    antlr4::tree::ParseTree* useSite, const std::string& lookupName,
    NonGenericRefusal* nonGenericRefusal)
{
    return ResolveGenericTemplateBaseAtScope(compiler, spelledBase,
        EnclosingScopesForLegacyScope(compiler, enclosingScope, useSite), useSite, lookupName,
        nonGenericRefusal);
}
std::string ResolveGenericTemplateSpellingAtScope(
    LLVMBackend* compiler, const std::string& spelledBase, std::vector<std::string>& args,
    const std::string& enclosingScope, antlr4::tree::ParseTree* useSite,
    const std::string& lookupName, bool report, NonGenericRefusal* nonGenericRefusal)
{
    return ResolveGenericTemplateSpellingAtScope(compiler, spelledBase, args,
        EnclosingScopesForLegacyScope(compiler, enclosingScope, useSite), useSite, lookupName, report,
        nonGenericRefusal);
}
LLVM_ATTRIBUTE_NOINLINE static bool ResolveDefaultedCxxAliasTypeName(
    LLVMBackend* compiler, std::string& typeName, antlr4::ParserRuleContext* useSite,
    CxxTypeErrorReporter reportCxxTypeError, void* reportContext)
{
    if (compiler == nullptr || !compiler->IsGenericBaseAlias(typeName)) return false;
    std::string resolvedType;
    std::string error;
    if (compiler->TryResolveDefaultedCxxGenericBaseAlias(typeName, resolvedType, error))
    {
        typeName = std::move(resolvedType);
        return true;
    }
    if (!error.empty() && useSite != nullptr && reportCxxTypeError != nullptr)
        reportCxxTypeError(reportContext, useSite, error);
    return false;
}

bool ResolveCanonicalTypeSpecifier(
    LLVMBackend* compiler, const std::vector<CFlatParser::TypeSpecifierContext*>& specs,
    const std::unordered_map<std::string, std::string>* substitutions,
    const TypeNameArgumentResolver& resolveTypeArg,
    const TypeNameMemberResolver& resolveMemberType,
    bool reportGenericAlias, CanonicalTypeSpecifier& out,
    PrimitiveTypeError* errorOut,
    const TypeNameTupleResolver& resolveTupleType,
    CxxTypeErrorReporter reportCxxTypeError, void* reportContext)
{
    if (compiler == nullptr || specs.empty()) return false;
    PrimitiveTypeError typeError;
    if (specs.size() > 1)
    {
        std::vector<std::string> words;
        words.reserve(words.size() + specs.size());
        for (auto* spec : specs) words.push_back(spec->getText());
        if (!CanonicalizePrimitiveTypeWords(words, out.TypeName, typeError))
        {
            if (errorOut != nullptr) *errorOut = typeError;
            return false;
        }
    }
    else
    {
        auto* typeSpec = specs.front();
        if (typeSpec == nullptr || typeSpec->typeName() != nullptr
            || typeSpec->functionPointerSpecifier() != nullptr)
            return false;

        if (typeSpec->rootQualifiedTypeName() != nullptr)
            out.TypeName = RootQualifiedTypeSpelling(typeSpec);
        else if (auto* tuple = typeSpec->tupleTypeSpecifier())
        {
            if (!resolveTupleType) return false;
            out.TypeName = resolveTupleType(tuple);
        }
        else if (auto* generic = GenericSpecOf(typeSpec, out.GenericBase))
        {
            out.IsGeneric = true;
            for (auto* entry : generic->typeParameterList()->typeParameterEntry())
                out.GenericArgs.push_back(resolveTypeArg
                    ? resolveTypeArg(entry) : entry->getText());
            for (auto& arg : out.GenericArgs)
                ResolveEnumTypeArgumentBase(arg, [compiler](const std::string& base) {
                    return compiler->ResolveEnumTypeName(base);
                });
            const std::string spelledBase = out.GenericBase;
            out.GenericBase = ResolveGenericTemplateSpellingAtScope(
                compiler, spelledBase, out.GenericArgs,
                EnclosingAggregateScopesFromContext(compiler, typeSpec), typeSpec,
                spelledBase, reportGenericAlias);
            compiler->CompleteCxxTemplateTypeArgs(out.GenericBase, out.GenericArgs);
            out.TypeName = MangleGenericInstance(*compiler, out.GenericBase, out.GenericArgs);
        }
        else if (auto* memberType = typeSpec->memberTypeSpecifier())
            out.TypeName = resolveMemberType ? resolveMemberType(memberType) : memberType->getText();
        else
        {
            if (!CanonicalizePrimitiveTypeWords({ typeSpec->getText() }, out.TypeName, typeError))
            {
                if (errorOut != nullptr) *errorOut = typeError;
                return false;
            }
        }
    }

    if (substitutions != nullptr)
        if (auto it = substitutions->find(out.TypeName); it != substitutions->end())
            out.TypeName = it->second;
    out.TypeName = ResolveQualifiedTypeSpecifierName(compiler,
        specs.size() == 1 ? specs.front() : nullptr, out.TypeName);
    out.ConstMask |= compiler->ResolveTypeAliasConstMask(out.TypeName);
    out.TypeName = compiler->ResolveTypeAlias(out.TypeName);
    ResolveDefaultedCxxAliasTypeName(compiler, out.TypeName,
        specs.size() == 1 ? specs.front() : nullptr, reportCxxTypeError, reportContext);
    out.PointerDepth = PeelAliasPointerStars(out.TypeName);
    return true;
}
void ApplyConstMaskThroughDepth(uint32_t& mask, int depth)
{
    depth = std::clamp(depth, 0, 32);
    mask = LLVMBackend::TypeAndValue::ConstBitsThrough(depth);
}
bool ResolveConstTypeSyntax(
    LLVMBackend* compiler, CFlatParser::TypeNameContext* ctx, ConstTypeSyntax& out,
    const std::unordered_map<std::string, std::string>* substitutions,
    const TypeNameArgumentResolver& resolveTypeArg,
    const TypeNameMemberResolver& resolveMemberType,
    const TypeNameTupleResolver& resolveTupleType,
    CxxTypeErrorReporter reportCxxTypeError, void* reportContext)
{
    if (compiler == nullptr || ctx == nullptr) return false;
    auto* spec = ctx->specifierQualifierList();
    if (spec == nullptr || spec->typeSpecifier().empty()) return false;
    auto specs = spec->typeSpecifier();
    auto* typeSpec = specs.front();
    if (auto* nested = typeSpec->typeName())
    {
        if (specs.size() != 1) return false;
        if (!ResolveConstTypeSyntax(compiler, nested, out, substitutions,
                resolveTypeArg, resolveMemberType, resolveTupleType,
                reportCxxTypeError, reportContext)) return false;
        ApplyConstMaskThroughDepth(out.ConstMask, out.PointerDepth);
    }
    else
    {
        CanonicalTypeSpecifier resolved;
        if (!ResolveCanonicalTypeSpecifier(compiler, specs, substitutions, resolveTypeArg,
                resolveMemberType, false, resolved, nullptr, resolveTupleType,
                reportCxxTypeError, reportContext))
            return false;
        out.TypeName = resolved.TypeName;
        out.ConstMask = resolved.ConstMask;
        out.PointerDepth = resolved.PointerDepth;
    }

    if (auto* abstractDecl = ctx->abstractDeclarator())
    {
        if (abstractDecl->pointer() != nullptr)
            out.PointerDepth += PointerDepthOf(abstractDecl->pointer());
        if (auto* dims = ArrayDimsOf(abstractDecl); dims != nullptr
            && dims->assignmentExpression().empty())
            out.IsArrayView = true;
    }
    if (spec->typeQualifier() != nullptr && spec->typeQualifier()->getText() == "const")
        ApplyConstMaskThroughDepth(out.ConstMask, out.PointerDepth);
    return true;
}
bool ResolveConstTypeSpecifierSyntax(
    LLVMBackend* compiler, CFlatParser::TypeSpecifierContext* typeSpec, ConstTypeSyntax& out,
    const std::unordered_map<std::string, std::string>* substitutions,
    const TypeNameArgumentResolver& resolveTypeArg,
    const TypeNameMemberResolver& resolveMemberType,
    const TypeNameTupleResolver& resolveTupleType,
    CxxTypeErrorReporter reportCxxTypeError, void* reportContext)
{
    if (typeSpec == nullptr || typeSpec->typeName() == nullptr) return false;
    if (!ResolveConstTypeSyntax(compiler, typeSpec->typeName(), out, substitutions,
            resolveTypeArg, resolveMemberType, resolveTupleType,
            reportCxxTypeError, reportContext)) return false;
    ApplyConstMaskThroughDepth(out.ConstMask, out.PointerDepth);
    return true;
}
bool ResolveConstCastTypeSyntax(
    LLVMBackend* compiler, CFlatParser::CastTypeNameContext* ctx, ConstTypeSyntax& out,
    const std::unordered_map<std::string, std::string>* substitutions,
    const TypeNameArgumentResolver& resolveTypeArg,
    const TypeNameMemberResolver& resolveMemberType,
    const TypeNameTupleResolver& resolveTupleType,
    CxxTypeErrorReporter reportCxxTypeError, void* reportContext)
{
    if (compiler == nullptr || ctx == nullptr || ctx->typeSpecifier().empty()) return false;
    auto specs = ctx->typeSpecifier();
    if (specs.size() == 1 && specs.front()->typeName() != nullptr)
    {
        if (!ResolveConstTypeSpecifierSyntax(compiler, specs.front(), out, substitutions,
                resolveTypeArg, resolveMemberType, resolveTupleType,
                reportCxxTypeError, reportContext)) return false;
    }
    else
    {
        CanonicalTypeSpecifier resolved;
        if (!ResolveCanonicalTypeSpecifier(compiler, specs, substitutions, resolveTypeArg,
                resolveMemberType, false, resolved, nullptr, resolveTupleType,
                reportCxxTypeError, reportContext))
            return false;
        out.ConstMask = resolved.ConstMask;
        out.PointerDepth = resolved.PointerDepth;
        out.TypeName = resolved.TypeName;
    }
    if (ctx->abstractDeclarator() != nullptr)
    {
        out.PointerDepth += PointerDepthOf(ctx->abstractDeclarator()->pointer());
        if (auto* dims = ArrayDimsOf(ctx->abstractDeclarator()); dims != nullptr
            && dims->assignmentExpression().empty())
            out.IsArrayView = true;
    }
    if (ctx->typeQualifier() != nullptr && ctx->typeQualifier()->getText() == "const")
        ApplyConstMaskThroughDepth(out.ConstMask, out.PointerDepth);
    return true;
}
std::string ResolveCastTypeNameForScanner(
    LLVMBackend* compiler, CFlatParser::CastTypeNameContext* castTypeName)
{
    ConstTypeSyntax shape;
    return ResolveConstCastTypeSyntax(compiler, castTypeName, shape) ? shape.TypeName : std::string();
}
std::unordered_set<std::string> CollectFunctionLocalEnumNames(
    CFlatParser::FunctionDefinitionContext* function, antlr4::BufferedTokenStream* tokens)
{
    return CollectBodyLocalEnumNames(function != nullptr ? function->compoundStatement() : nullptr, tokens);
}
std::unordered_set<std::string> CollectBodyLocalEnumNames(
    CFlatParser::CompoundStatementContext* body, antlr4::BufferedTokenStream* tokens)
{
    std::unordered_set<std::string> names;
    if (body == nullptr) return names;
    // A body without an 'enum' token declares none: scan its tokens instead of walking the tree,
    // trusted only when the stream provably holds this body's own tokens.
    if (tokens != nullptr)
    {
        antlr4::Token* start = body->getStart();
        antlr4::Token* stop = body->getStop();
        if (start != nullptr && stop != nullptr && start->getTokenIndex() <= stop->getTokenIndex()
            && stop->getTokenIndex() < tokens->size()
            && tokens->get(start->getTokenIndex()) == start && tokens->get(stop->getTokenIndex()) == stop)
        {
            bool anyEnum = false;
            for (size_t i = start->getTokenIndex(); i <= stop->getTokenIndex() && !anyEnum; ++i)
                anyEnum = tokens->get(i)->getType() == CFlatLexer::Enum;
            if (!anyEnum) return names;
        }
    }
    auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void
    {
        if (auto* enumSpec = RuleAs<CFlatParser::EnumSpecifierContext>(node);
            enumSpec != nullptr && enumSpec->Identifier() != nullptr)
            names.insert(enumSpec->Identifier()->getText());
        for (auto* child : node->children) self(self, child);
    };
    visit(visit, body);
    return names;
}
std::string SimpleTypeSpecifierName(CFlatParser::TypeSpecifierContext* typeSpec)
{
    if (typeSpec == nullptr) return {};
    auto* generic = typeSpec->genericIdentifier();
    if (generic == nullptr || generic->genericTypeParameters() != nullptr
        || generic->Identifier() == nullptr)
        return {};
    return generic->Identifier()->getText();
}
bool TypeSpecifierNamesFunctionLocalEnum(
    CFlatParser::TypeSpecifierContext* typeSpec,
    const std::unordered_set<std::string>& localEnumNames)
{
    if (typeSpec == nullptr) return false;
    if (auto* typeName = typeSpec->typeName())
        if (auto* spec = typeName->specifierQualifierList())
            for (auto* nested : spec->typeSpecifier())
                if (TypeSpecifierNamesFunctionLocalEnum(nested, localEnumNames)) return true;
    if (auto* tuple = typeSpec->tupleTypeSpecifier())
        for (auto* entry : tuple->tupleTypeEntry())
            if (TypeSpecifierNamesFunctionLocalEnum(entry->typeSpecifier(), localEnumNames)) return true;
    std::string nestedBase;
    if (auto* nested = GenericSpecOf(typeSpec, nestedBase))
        for (auto* entry : nested->typeParameterList()->typeParameterEntry())
            if (TypeArgumentNamesFunctionLocalEnum(entry, localEnumNames)) return true;
    if (auto* memberType = typeSpec->memberTypeSpecifier())
    {
        if (auto* ownerParams = memberType->memberTypeOwner()->genericTypeParameters())
            for (auto* entry : ownerParams->typeParameterList()->typeParameterEntry())
                if (TypeArgumentNamesFunctionLocalEnum(entry, localEnumNames)) return true;
        for (auto* member : memberType->memberTypeMember())
            if (auto* params = member->genericTypeParameters())
                for (auto* entry : params->typeParameterList()->typeParameterEntry())
                    if (TypeArgumentNamesFunctionLocalEnum(entry, localEnumNames)) return true;
    }
    const std::string simpleName = SimpleTypeSpecifierName(typeSpec);
    return !simpleName.empty() && localEnumNames.count(simpleName) != 0;
}
bool TypeArgumentNamesFunctionLocalEnum(
    CFlatParser::TypeParameterEntryContext* entry,
    const std::unordered_set<std::string>& localEnumNames)
{
    return entry != nullptr
        && TypeSpecifierNamesFunctionLocalEnum(entry->typeSpecifier(), localEnumNames);
}
bool GenericArgumentsNameFunctionLocalEnum(
    CFlatParser::GenericTypeParametersContext* params,
    const std::unordered_set<std::string>* localEnumNames)
{
    if (params == nullptr || localEnumNames == nullptr || localEnumNames->empty()) return false;
    for (auto* entry : params->typeParameterList()->typeParameterEntry())
        if (TypeArgumentNamesFunctionLocalEnum(entry, *localEnumNames)) return true;
    return false;
}
bool TypeSpecifierNeedsFunctionLocalEnumDeferral(
    CFlatParser::TypeSpecifierContext* typeSpec,
    const std::unordered_set<std::string>& localEnumNames,
    LLVMBackend* compiler,
    const std::unordered_set<std::string>* scannedNonLocalEnumNames,
    const std::unordered_set<std::string>* scannedTypeNames)
{
    if (typeSpec == nullptr || compiler == nullptr) return false;
    if (auto* typeName = typeSpec->typeName())
        if (auto* spec = typeName->specifierQualifierList())
            for (auto* nested : spec->typeSpecifier())
                if (TypeSpecifierNeedsFunctionLocalEnumDeferral(nested, localEnumNames, compiler,
                        scannedNonLocalEnumNames, scannedTypeNames)) return true;
    if (auto* tuple = typeSpec->tupleTypeSpecifier())
        for (auto* tupleEntry : tuple->tupleTypeEntry())
            if (TypeSpecifierNeedsFunctionLocalEnumDeferral(tupleEntry->typeSpecifier(),
                    localEnumNames, compiler, scannedNonLocalEnumNames, scannedTypeNames)) return true;
    std::string nestedBase;
    if (auto* nested = GenericSpecOf(typeSpec, nestedBase))
        for (auto* nestedEntry : nested->typeParameterList()->typeParameterEntry())
            if (TypeArgumentNeedsFunctionLocalEnumDeferral(nestedEntry, localEnumNames, compiler,
                    scannedNonLocalEnumNames, scannedTypeNames))
                return true;
    if (auto* memberType = typeSpec->memberTypeSpecifier())
    {
        if (auto* ownerParams = memberType->memberTypeOwner()->genericTypeParameters())
            for (auto* nestedEntry : ownerParams->typeParameterList()->typeParameterEntry())
                if (TypeArgumentNeedsFunctionLocalEnumDeferral(
                        nestedEntry, localEnumNames, compiler,
                        scannedNonLocalEnumNames, scannedTypeNames))
                    return true;
        for (auto* member : memberType->memberTypeMember())
            if (auto* params = member->genericTypeParameters())
                for (auto* nestedEntry : params->typeParameterList()->typeParameterEntry())
                    if (TypeArgumentNeedsFunctionLocalEnumDeferral(
                            nestedEntry, localEnumNames, compiler,
                            scannedNonLocalEnumNames, scannedTypeNames))
                        return true;
    }

    const std::string spelling = SimpleTypeSpecifierName(typeSpec);
    if (spelling.empty() || localEnumNames.count(spelling) == 0) return false;
    const std::string resolved = compiler->ResolveTypeArgBaseName(spelling);
    const std::string enumKey = compiler->ResolveEnumTypeName(spelling);
    if (!enumKey.empty())
        return enumKey.find('@') != std::string::npos || compiler->IsGenericLocalEnumKey(enumKey);
    const std::string alias = compiler->ResolveTypeAlias(spelling);
    if (alias.find('@') != std::string::npos || compiler->IsGenericLocalEnumKey(alias)) return true;
    if (compiler->IsDataStructure(spelling) || compiler->IsDataStructure(resolved)
        || compiler->HasInterface(spelling) || compiler->HasInterface(resolved)
        || (!alias.empty() && alias != spelling && compiler->IsKnownTypeName(alias)))
        return false;
    const auto isScannedNonLocalType = [scannedNonLocalEnumNames, scannedTypeNames](
        const std::string& candidate) {
        return (scannedNonLocalEnumNames != nullptr
                && scannedNonLocalEnumNames->count(candidate) != 0)
            || (scannedTypeNames != nullptr && scannedTypeNames->count(candidate) != 0);
    };
    return compiler->FirstVisibleScopedKey(resolved.empty() ? spelling : resolved,
        isScannedNonLocalType, ScopedLookupOptions{ .ResolveFirstComponentAlias = false }).empty();
}
bool TypeArgumentNeedsFunctionLocalEnumDeferral(
    CFlatParser::TypeParameterEntryContext* entry,
    const std::unordered_set<std::string>& localEnumNames,
    LLVMBackend* compiler,
    const std::unordered_set<std::string>* scannedNonLocalEnumNames,
    const std::unordered_set<std::string>* scannedTypeNames)
{
    return entry != nullptr
        && TypeSpecifierNeedsFunctionLocalEnumDeferral(entry->typeSpecifier(), localEnumNames,
            compiler, scannedNonLocalEnumNames, scannedTypeNames);
}
bool GenericArgumentsNeedFunctionLocalEnumDeferral(
    CFlatParser::GenericTypeParametersContext* params,
    const std::unordered_set<std::string>* localEnumNames,
    LLVMBackend* compiler,
    const std::unordered_set<std::string>* scannedNonLocalEnumNames,
    const std::unordered_set<std::string>* scannedTypeNames)
{
    if (params == nullptr || localEnumNames == nullptr || localEnumNames->empty()) return false;
    for (auto* entry : params->typeParameterList()->typeParameterEntry())
        if (TypeArgumentNeedsFunctionLocalEnumDeferral(entry, *localEnumNames, compiler,
                scannedNonLocalEnumNames, scannedTypeNames))
            return true;
    return false;
}
bool TypeSpecifierUsesRegisteredLocalEnum(
    CFlatParser::TypeSpecifierContext* typeSpec,
    LLVMBackend* compiler,
    const std::unordered_map<std::string, std::string>* substitutions)
{
    if (typeSpec == nullptr || compiler == nullptr) return false;
    if (auto* typeName = typeSpec->typeName())
        if (auto* spec = typeName->specifierQualifierList())
            for (auto* nested : spec->typeSpecifier())
                if (TypeSpecifierUsesRegisteredLocalEnum(nested, compiler, substitutions)) return true;
    if (auto* tuple = typeSpec->tupleTypeSpecifier())
        for (auto* tupleEntry : tuple->tupleTypeEntry())
            if (TypeSpecifierUsesRegisteredLocalEnum(tupleEntry->typeSpecifier(), compiler,
                    substitutions)) return true;
    std::string nestedBase;
    if (auto* nested = GenericSpecOf(typeSpec, nestedBase))
        for (auto* nestedEntry : nested->typeParameterList()->typeParameterEntry())
            if (TypeArgumentUsesRegisteredLocalEnum(nestedEntry, compiler, substitutions)) return true;
    if (auto* memberType = typeSpec->memberTypeSpecifier())
    {
        if (auto* ownerParams = memberType->memberTypeOwner()->genericTypeParameters())
            for (auto* nestedEntry : ownerParams->typeParameterList()->typeParameterEntry())
                if (TypeArgumentUsesRegisteredLocalEnum(nestedEntry, compiler, substitutions))
                    return true;
        for (auto* member : memberType->memberTypeMember())
            if (auto* params = member->genericTypeParameters())
                for (auto* nestedEntry : params->typeParameterList()->typeParameterEntry())
                    if (TypeArgumentUsesRegisteredLocalEnum(nestedEntry, compiler, substitutions))
                        return true;
    }

    std::string spelling = SimpleTypeSpecifierName(typeSpec);
    if (spelling.empty()) return false;
    if (substitutions != nullptr)
        if (auto it = substitutions->find(spelling); it != substitutions->end()) spelling = it->second;
    const std::string enumKey = compiler->ResolveEnumTypeName(spelling);
    return !enumKey.empty() && compiler->IsGenericLocalEnumKey(enumKey);
}
bool TypeArgumentUsesRegisteredLocalEnum(
    CFlatParser::TypeParameterEntryContext* entry,
    LLVMBackend* compiler,
    const std::unordered_map<std::string, std::string>* substitutions)
{
    if (entry == nullptr || entry->typeSpecifier() == nullptr || compiler == nullptr) return false;
    auto* typeSpec = entry->typeSpecifier();
    std::string genericBase;
    if (typeSpec->tupleTypeSpecifier() != nullptr || typeSpec->typeName() != nullptr
        || GenericSpecOf(typeSpec, genericBase) != nullptr
        || typeSpec->memberTypeSpecifier() != nullptr)
        return TypeSpecifierUsesRegisteredLocalEnum(typeSpec, compiler, substitutions);
    std::string spelling = CanonicalTemplateTypeArgument(entry);
    if (substitutions != nullptr)
        if (auto it = substitutions->find(spelling); it != substitutions->end()) spelling = it->second;
    const std::string enumKey = compiler->ResolveEnumTypeName(spelling);
    return !enumKey.empty() && compiler->IsGenericLocalEnumKey(enumKey);
}
bool GenericArgumentsUseRegisteredLocalEnum(
    CFlatParser::GenericTypeParametersContext* params,
    LLVMBackend* compiler,
    const std::unordered_map<std::string, std::string>* substitutions)
{
    if (params == nullptr) return false;
    for (auto* entry : params->typeParameterList()->typeParameterEntry())
        if (TypeArgumentUsesRegisteredLocalEnum(entry, compiler, substitutions)) return true;
    return false;
}
void MainListener::ValidateDeclaratorPointerDepth(antlr4::ParserRuleContext* site, int depth)
{
    if (depth > MaxDeclaratorPointerDepth)
        LogErrorContext(site, std::format("pointer depth {} exceeds the supported {} levels",
            depth, MaxDeclaratorPointerDepth));
}
int ReconcilePointerDepth(bool pointer, int stars)
{
    if (!pointer) return 0;
    return stars > 0 ? stars : 1;
}
uint32_t PointeeConstOfComponent(uint32_t mask, int depth, bool preserveAliasReferentConst)
{
    if (mask == 0) return 0;
    if (preserveAliasReferentConst && depth <= 0) return mask & 1;
    return mask & LLVMBackend::TypeAndValue::ConstBitsBelow(depth);
}
std::string BuildEncodedClosureName(const LLVMBackend* compiler, bool isThin,
    const std::string& ret, int retDepth,
    const std::vector<std::pair<std::string, int>>& params,
    int64_t retConstMask, const std::vector<int64_t>* paramConstMasks,
    const std::vector<bool>* paramArrayViews,
    const std::vector<bool>* paramAliases, bool retAlias)
{
    if (compiler == nullptr) return ret;
    return MangleClosureType(*compiler, isThin, ret, retDepth, params, retConstMask,
        paramConstMasks, paramArrayViews, paramAliases, retAlias);
}
void PeelTypeArgSuffix(std::string& name, int& pointerDepth, bool& arrayView,
    bool* aliasOut, int* elemPointerDepth)
{
    // The `alias` qualifier is a leading prefix; peel it before the suffix loop so the underlying
    // type remains available to the resolver. It is re-added by callers that mangle alias args.
    bool hadAlias = StripAliasQualifier(name);
    if (aliasOut != nullptr) *aliasOut = hadAlias;
    int stars = 0;
    bool view = false;
    for (;;)
    {
        if (name.size() >= 2 && name.compare(name.size() - 2, 2, "[]") == 0)
        {
            view = true;
            name.erase(name.size() - 2);
        }
        else if (!name.empty() && name.back() == '*')
        {
            stars++;
            name.pop_back();
        }
        else
            break;
    }
    // "[]*" is rejected upstream, so every star sits LEFT of the brackets and decorates the
    // ELEMENT: `int*[]` is a view of `int*`, not a deeper pointer.
    // A view written by the CALLER (`T[]` with T bound to "int*") owns the peeled stars too.
    if (view || arrayView)
    {
        arrayView = true;
        if (pointerDepth < 1) pointerDepth = 1;
        if (elemPointerDepth != nullptr) *elemPointerDepth += stars;
    }
    else
        pointerDepth += stars;
}
bool PeelAliasArrayDims(std::string& name, std::vector<uint64_t>& dims)
{
    std::vector<uint64_t> rev;  // collected inner-to-outer (rightmost bracket first)
    while (!name.empty() && name.back() == ']')
    {
        size_t open = name.rfind('[');
        if (open == std::string::npos) break;
        std::string num = name.substr(open + 1, name.size() - open - 2);
        if (num.empty() || num.find_first_not_of("0123456789") != std::string::npos) break;
        rev.push_back(std::strtoull(num.c_str(), nullptr, 10));
        name.erase(open);
    }
    for (auto it = rev.rbegin(); it != rev.rend(); ++it) dims.push_back(*it);
    return !dims.empty();
}
std::vector<CFlatParser::BaseSpecifierContext*> BaseClauseIdentifiers(CFlatParser::ClassDefinitionContext* ctx) { return ctx->baseSpecifier(); }
std::vector<CFlatParser::BaseSpecifierContext*> BaseClauseIdentifiers(CFlatParser::StructDefinitionContext* ctx) { return ctx->baseSpecifier(); }
std::string BaseSpecifierName(CFlatParser::BaseSpecifierContext* spec)
{
    if (spec == nullptr) return {};
    std::string name;
    for (auto* id : spec->Identifier())
        name += (name.empty() ? "" : ".") + id->getText();
    return name;
}
void AppendInterfaceNameCandidates(LLVMBackend* compiler, const std::string& namespaceName,
                                          const std::string& spelled, std::vector<std::string>& out)
{
    if (spelled.empty()) return;
    std::string resolved = compiler->ResolveInterfaceName(spelled);
    out.push_back(resolved);
    if (spelled.find('.') != std::string::npos || namespaceName.empty()) return;
    // Every enclosing-namespace spelling, not just the first visible one - the bare spelling is
    // deliberately left out, it is not a name the interface could be registered under here.
    for (const auto& candidate : compiler->ScopedNameCandidatesIn(namespaceName, spelled))
        if (candidate != resolved && candidate != spelled) out.push_back(candidate);
}
std::string DefinitionSiteText(LLVMBackend* compiler, antlr4::ParserRuleContext* ctx)
{
    if (compiler == nullptr || ctx == nullptr || ctx->getStart() == nullptr) return {};
    return std::format("{}({},{})", compiler->DefinitionSitePath(),
                       (int)ctx->getStart()->getLine(), (int)ctx->getStart()->getCharPositionInLine());
}
std::string CollapsedSourceText(antlr4::ParserRuleContext* ctx)
{
    if (ctx == nullptr) return {};
    auto* startTok = ctx->getStart();
    auto* stopTok = ctx->getStop();
    if (startTok == nullptr || stopTok == nullptr) return {};
    auto* input = startTok->getInputStream();
    if (input == nullptr) return ctx->getText();
    std::string raw = input->getText(
        antlr4::misc::Interval(startTok->getStartIndex(), stopTok->getStopIndex()));
    std::string out;
    bool pendingSpace = false;
    for (char c : raw)
    {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { pendingSpace = true; continue; }
        if (pendingSpace && !out.empty()) out += ' ';
        pendingSpace = false;
        out += c;
    }
    if (out.empty()) return ctx->getText();
    return TruncateDiagnosticText(std::move(out), kIfConstConditionTextLimit);
}
std::string IfConstConditionText(antlr4::tree::ParseTree* node)
{
    if (auto* d = RuleAs<CFlatParser::IfConstDeclarationContext>(node))
        return CollapsedSourceText(d->expression());
    if (auto* m = RuleAs<CFlatParser::IfConstMemberContext>(node))
        return CollapsedSourceText(m->expression());
    if (auto* i = RuleAs<CFlatParser::IfConstInterfaceMemberContext>(node))
        return CollapsedSourceText(i->expression());
    return {};
}
bool IsIfConstArmBlock(antlr4::tree::ParseTree* node)
{
    return RuleAs<CFlatParser::IfConstBlockContext>(node) != nullptr
        || RuleAs<CFlatParser::IfConstMemberBlockContext>(node) != nullptr
        || RuleAs<CFlatParser::IfConstInterfaceBlockContext>(node) != nullptr;
}
std::string NamespaceDefinitionName(CFlatParser::NamespaceDefinitionContext* ctx)
{
    std::string name;
    for (auto* id : ctx->Identifier())
        name += (name.empty() ? "" : ".") + id->getText();
    return name;
}
std::string JoinQualified(const std::string& outer, const std::string& inner)
{
    if (inner.empty()) return outer;
    return outer.empty() ? inner : outer + "." + inner;
}
void MarkIfConstClassImplsUncertain(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
                                           const std::string& namespaceName,
                                           const std::vector<std::string>& guardChain,
                                           const std::string& qualifier,
                                           bool inGenericTemplate)
{
    if (compiler == nullptr || node == nullptr) return;
    std::string scope = qualifier;
    std::string nsScope = namespaceName;
    if (auto* ns = RuleAs<CFlatParser::NamespaceDefinitionContext>(node))
    {
        scope = JoinQualified(scope, NamespaceDefinitionName(ns));
        nsScope = JoinQualified(nsScope, NamespaceDefinitionName(ns));
    }
    bool childGeneric = inGenericTemplate;
    if (auto* cls = RuleAs<CFlatParser::ClassDefinitionContext>(node))
    {
        // Suppression takes EVERY candidate (a surplus one only weakens a proof), while blame keeps
        // them grouped per base entry so the blame site can pick the one name each entry resolves to.
        std::vector<std::vector<std::string>> named;
        for (auto* spec : BaseClauseIdentifiers(cls))
        {
            std::string spelled = BaseSpecifierName(spec);
            if (spelled.empty()) continue;
            // Candidates come from the NAMESPACE-only scope: the resolver never walks class-name
            // prefixes, so a class-rung candidate is a name the class could never register against.
            std::vector<std::string> candidates;
            AppendInterfaceNameCandidates(compiler, nsScope, spelled, candidates);
            for (const auto& c : candidates)
                compiler->RecordUncertainInterfaceImpl(c);
            // Last component of a qualified spelling: SUPPRESSION only - resolving blame through
            // it fabricates an implements-claim against an unrelated same-named interface.
            if (auto dot = spelled.rfind('.'); dot != std::string::npos)
                compiler->RecordUncertainInterfaceImpl(spelled.substr(dot + 1));
            named.push_back(std::move(candidates));
        }
        // A class inside a generic TEMPLATE body is reconciled once per instantiation - zero times
        // when the template is never used - and the peel below is not idempotent, so never blame it.
        if (auto* dd = cls->directDeclarator())
        {
            scope = JoinQualified(scope, dd->getText());
            if (!inGenericTemplate)
                compiler->RecordIfConstGuardedInterfaceImpl(scope, guardChain, (const void*)cls,
                                                            std::move(named));
        }
        if (cls->genericTypeParameters() != nullptr) childGeneric = true;
    }
    else if (auto* st = RuleAs<CFlatParser::StructDefinitionContext>(node))
    {
        if (auto* dd = st->directDeclarator()) scope = JoinQualified(scope, dd->getText());
        if (st->genericTypeParameters() != nullptr) childGeneric = true;
    }

    std::string cond = IfConstConditionText(node);
    size_t armIndex = 0;
    for (auto* child : node->children)
    {
        // APPEND, never replace: a class under `if const (A) { if const (B) { ... } }` sits under
        // both arms, and dropping A would leave the message blaming a guard that may well hold.
        std::vector<std::string> childChain = guardChain;
        if (!cond.empty() && IsIfConstArmBlock(child))
            childChain.push_back(armIndex++ == 0
                ? std::format("an 'if const ({})' branch", cond)
                : std::format("the else arm of an 'if const ({})'", cond));
        // A chained `else if const` is a nested node, not an arm block, but it is still a LEVEL:
        // reaching it means this node's own arm was rejected, and that fact must stay visible.
        else if (!cond.empty() && !IfConstConditionText(child).empty())
            childChain.push_back(std::format("the else path of an 'if const ({})'", cond));
        MarkIfConstClassImplsUncertain(compiler, child, nsScope, childChain, scope, childGeneric);
    }
}
void RetractIfConstArmGuardedImpls(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
                                          bool nested)
{
    if (compiler == nullptr || node == nullptr) return;
    if (auto* cls = RuleAs<CFlatParser::ClassDefinitionContext>(node))
    {
        if (nested) compiler->PeelIfConstGuardedInterfaceImpl((const void*)cls);
        else        compiler->RetractIfConstGuardedInterfaceImpl((const void*)cls);
    }
    for (auto* child : node->children)
        RetractIfConstArmGuardedImpls(compiler, child,
                                      nested || !IfConstConditionText(child).empty());
}
void ForgetIfConstGuardedImpls(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    if (compiler == nullptr || node == nullptr) return;
    if (auto* cls = RuleAs<CFlatParser::ClassDefinitionContext>(node))
        compiler->RetractIfConstGuardedInterfaceImpl((const void*)cls);
    for (auto* child : node->children)
        ForgetIfConstGuardedImpls(compiler, child);
}
bool TryParseSimdLaneCount(LLVMBackend* compiler,
                                  CFlatParser::AssignmentExpressionContext* expr,
                                  uint64_t& lanesOut, std::string& errorOut)
{
    auto folded = FoldCompileTimeInt(compiler, expr);
    if (!folded)
    {
        const std::string text = expr != nullptr ? expr->getText() : "";
        errorOut = std::format("simd lane count must be an integer literal (got '{}')", text);
        return false;
    }
    // A value that FOLDED is a lane count, however unusable - 0 and negatives belong in the
    // range diagnostic below, not in the "not an integer literal" one. Signed throughout so a
    // negative cannot wrap into a huge unsigned and skip the hint.
    int64_t v = *folded;
    if (v < 2 || v > 64 || (v & (v - 1)) != 0)
    {
        int64_t up = 2; while (up < v && up < 64) up <<= 1;
        int64_t down = (up > 2) ? (up >> 1) : 2;
        if (down == up)
            errorOut = std::format("simd lane count must be a power of 2 in [2,64] (got {}); did you mean simd<...,{}>?", v, up);
        else
            errorOut = std::format("simd lane count must be a power of 2 in [2,64] (got {}); did you mean simd<...,{}> or simd<...,{}>?", v, down, up);
        return false;
    }
    lanesOut = v;
    return true;
}
void RecordSimdPointerAndDims(LLVMBackend::DeclTypeAndValue& declType,
                                     CFlatParser::DeclarationSpecifierContext* declSpec)
{
    declType.Pointer = declSpec->pointer() != nullptr;
    if (declType.Pointer && declSpec->pointer()->Star().size() >= 2)
        declType.ElemPointer = true;
    // An empty '[]' on a simd type is left alone: simd array views are unimplemented, and
    // deducing one here would change a shape that currently compiles.
    if (auto* dimSpec = ArrayDimsOf(declSpec))
    {
        auto dims = dimSpec->assignmentExpression();
        if (!dims.empty())
        {
            declType.ArraySize = dims[0];
            for (size_t di = 1; di < dims.size(); di++)
                declType.ExtraArrayDims.push_back(dims[di]);
        }
    }
}
std::string getFunctionName(CFlatParser::FunctionDefinitionContext* ctx)
{
    if (auto* opId = ctx->operatorFunctionId())
        return ::getOperatorName(opId);
    auto directDecl = ctx->directDeclarator();
    return directDecl->getText();
}
std::string getFunctionName(CFlatParser::FunctionDefinitionContext* ctx,
                                   const LLVMBackend* compiler)
{
    if (auto* opId = ctx->operatorFunctionId())
        return ::getOperatorName(opId, compiler);
    return getFunctionName(ctx);
}
std::string getFunctionSignatureText(CFlatParser::FunctionDefinitionContext* ctx)
{
    auto* body = ctx->compoundStatement();
    auto* startTok = ctx->getStart();
    if (!body || !startTok) return getFunctionName(ctx);
    auto* input = startTok->getInputStream();
    size_t a = startTok->getStartIndex();
    auto* initializers = ctx->constructorInitializerList();
    size_t b = initializers != nullptr ? initializers->getStart()->getStartIndex()
                                       : body->getStart()->getStartIndex();
    if (!input || b <= a) return getFunctionName(ctx);

    std::string raw = input->getText(antlr4::misc::Interval(a, b - 1));
    std::string out;
    bool pendingSpace = false;
    for (char c : raw)
    {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { pendingSpace = true; continue; }
        if (pendingSpace && !out.empty()) out += ' ';
        pendingSpace = false;
        out += c;
    }
    return out.empty() ? getFunctionName(ctx) : out;
}
std::string ExtractLeadingDoc(antlr4::BufferedTokenStream* tokens, antlr4::Token* declStart)
{
    if (!tokens || !declStart) return "";
    size_t idx = declStart->getTokenIndex();
    // A generic instantiated from another file keeps its own file's tokens: no doc to read here.
    if (idx >= tokens->size() || tokens->get(idx) != declStart) return "";
    auto hidden = tokens->getHiddenTokensToLeft(idx);
    if (hidden.empty()) return "";

    struct Item { antlr4::Token* tok; int startLine; int endLine; bool isDoc; bool isLine; };
    auto countNewlines = [](const std::string& s) {
        int n = 0;
        for (char c : s) if (c == '\n') ++n;
        return n;
    };
    auto classify = [&](antlr4::Token* t) -> std::optional<Item> {
        const std::string& text = t->getText();
        if (text.size() < 2) return std::nullopt;
        Item it{};
        it.tok = t;
        it.startLine = (int)t->getLine();
        it.endLine = it.startLine + countNewlines(text);
        if (text.starts_with("//"))
        {
            it.isLine = true;
            // /// is a doc comment; //// or longer slash run is not.
            it.isDoc = text.size() >= 3 && text[2] == '/' && (text.size() < 4 || text[3] != '/');
            return it;
        }
        if (text.starts_with("/*"))
        {
            it.isLine = false;
            // /** ... */ is a doc comment; bare /**/ is not.
            it.isDoc = text.size() >= 3 && text[2] == '*' && text != "/**/";
            return it;
        }
        return std::nullopt;
    };

    // Walk hidden tokens right-to-left and collect comments that chain up to the
    // declaration with no blank line gap.
    std::vector<Item> chain;
    int nextExpectedEnd = (int)declStart->getLine() - 1;
    for (auto it = hidden.rbegin(); it != hidden.rend(); ++it)
    {
        auto opt = classify(*it);
        if (!opt) continue;
        Item item = *opt;
        if (item.endLine < nextExpectedEnd) break;     // blank-line gap broke the chain
        if (item.endLine > nextExpectedEnd) continue;  // comment trailing other code on this line; skip
        chain.push_back(item);
        nextExpectedEnd = item.startLine - 1;
    }
    if (chain.empty()) return "";
    std::reverse(chain.begin(), chain.end());

    // Tier 1: keep only the trailing contiguous run of doc comments (closest to decl).
    // Tier 2 (fallback): if no doc comments at all, keep the whole chain as plain.
    bool anyDoc = false;
    for (const auto& it : chain) if (it.isDoc) { anyDoc = true; break; }

    std::vector<Item> selected;
    if (anyDoc)
    {
        size_t first = chain.size();
        for (size_t i = chain.size(); i-- > 0; )
        {
            if (!chain[i].isDoc) break;
            first = i;
        }
        selected.assign(chain.begin() + first, chain.end());
    }
    else
    {
        selected = std::move(chain);
    }

    auto trimRight = [](std::string& s) {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    };

    std::vector<std::string> outLines;
    for (const auto& it : selected)
    {
        const std::string& text = it.tok->getText();
        if (it.isLine)
        {
            size_t off = it.isDoc ? 3 : 2;  // strip /// or //
            std::string ln = (text.size() > off) ? text.substr(off) : std::string();
            if (!ln.empty() && ln.front() == ' ') ln.erase(0, 1);
            trimRight(ln);
            outLines.push_back(ln);
        }
        else
        {
            // Strip leading /* or /** and trailing */.
            size_t startOff = it.isDoc ? 3 : 2;
            size_t endOff = (text.size() >= 2 && text.compare(text.size() - 2, 2, "*/") == 0) ? 2 : 0;
            if (text.size() <= startOff + endOff) continue;
            std::string body = text.substr(startOff, text.size() - startOff - endOff);
            std::vector<std::string> lines;
            std::string cur;
            for (char c : body)
            {
                if (c == '\n') { lines.push_back(cur); cur.clear(); }
                else cur.push_back(c);
            }
            lines.push_back(cur);
            for (auto& ln : lines)
            {
                size_t j = 0;
                while (j < ln.size() && (ln[j] == ' ' || ln[j] == '\t')) ++j;
                if (j < ln.size() && ln[j] == '*')
                {
                    ++j;
                    if (j < ln.size() && ln[j] == ' ') ++j;
                }
                std::string clean = (j < ln.size()) ? ln.substr(j) : std::string();
                trimRight(clean);
                outLines.push_back(clean);
            }
        }
    }

    // Drop decorative divider lines (e.g. "-----", "=====", box-drawing rules) so a
    // description framed by dividers does not render as an oversized, contentless hover.
    auto isSeparatorLine = [](const std::string& s) {
        int visible = 0, sep = 0;
        for (unsigned char c : s)
        {
            if (c == ' ' || c == '\t') continue;
            ++visible;
            if (std::isalnum(c)) return false;  // any real text -> keep the line
            if (c == '-' || c == '=' || c == '_' || c == '~' || c == '*' || c == '#' || c >= 0x80) ++sep;
        }
        return visible >= 3 && sep >= 3;
    };
    std::erase_if(outLines, [&](const std::string& ln) { return isSeparatorLine(ln); });

    while (!outLines.empty() && outLines.front().empty()) outLines.erase(outLines.begin());
    while (!outLines.empty() && outLines.back().empty()) outLines.pop_back();
    if (outLines.empty()) return "";

    std::string result;
    for (size_t i = 0; i < outLines.size(); ++i)
    {
        if (i > 0) result += '\n';
        result += outLines[i];
    }
    return result;
}
bool isFunctionStatic(CFlatParser::FunctionDefinitionContext* func)
{
    if (!func->declarationSpecifiers()) return false;
    for (auto* ds : func->declarationSpecifiers()->declarationSpecifier())
        if (ds->storageClassSpecifier() && ds->storageClassSpecifier()->Static() != nullptr)
            return true;
    return false;
}
bool AllParametersDefaulted(CFlatParser::ParameterTypeListContext* paramTypeList)
{
    if (paramTypeList == nullptr) return false;
    if (paramTypeList->Ellipsis() != nullptr) return false;
    auto* list = paramTypeList->parameterList();
    if (list == nullptr) return false;
    auto decls = list->parameterDeclaration();
    if (decls.empty()) return false;
    for (auto* d : decls)
        if (d->initializer() == nullptr)
            return false;
    return true;
}
// The node the bare descent stops at (see BareSourceText). Callers that classify by shape
// (a single identifier token) must look at this node, not at its concatenated text.
antlr4::tree::ParseTree* BareSourceLeaf(antlr4::tree::ParseTree* node,
                                        std::vector<std::string>* outWrapperTypes)
{
    while (node != nullptr)
    {
        if (node->children.size() == 1)
        {
            node = node->children[0];
            continue;
        }
        auto* prim = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
        // 3 children with a leading '(' is exactly `'(' expression ')'` - nameof/typeof/sizeof
        // spell 4, and a tuple `(a, b)` is its own context reached as a single child.
        if (prim != nullptr && prim->children.size() == 3 && prim->expression() != nullptr
            && prim->children[0]->getText() == "(")
        {
            node = prim->expression();
            continue;
        }
        if (outWrapperTypes != nullptr)
        {
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node))
                if (cast->castTypeName() != nullptr && cast->castExpression() != nullptr)
                {
                    outWrapperTypes->push_back(cast->castTypeName()->getText());
                    node = cast->castExpression();
                    continue;
                }
            // `x as T` - a single trailing operator, and it must be 'as' (an `is` yields a bool).
            if (auto* tc = RuleAs<CFlatParser::TypeCheckExpressionContext>(node))
                if (tc->typeSpecifier().size() == 1 && tc->children.size() == 3
                    && tc->children[1]->getText() == "as" && tc->relationalExpression() != nullptr)
                {
                    outWrapperTypes->push_back(tc->typeSpecifier(0)->getText());
                    node = tc->relationalExpression();
                    continue;
                }
        }
        break;
    }
    return node;
}
std::string BareSourceText(antlr4::tree::ParseTree* node,
                           std::vector<std::string>* outWrapperTypes)
{
    antlr4::tree::ParseTree* leaf = BareSourceLeaf(node, outWrapperTypes);
    return leaf == nullptr ? std::string() : leaf->getText();
}
std::vector<std::string> SplitTopLevelTypeArgs(const std::string& args)
{
    std::vector<std::string> out;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < args.size(); i++)
    {
        if (args[i] == '<') depth++;
        else if (args[i] == '>') depth--;
        else if (args[i] == ',' && depth == 0)
        {
            out.push_back(args.substr(start, i - start));
            start = i + 1;
        }
    }
    out.push_back(args.substr(start));
    return out;
}
std::string CanonicalWrapperTypeName(const LLVMBackend* compiler, const std::string& spelled)
{
    if (compiler == nullptr || spelled.empty()) return spelled;
    if (size_t lt = spelled.find('<');
        lt != std::string::npos && lt > 0 && spelled.back() == '>')
    {
        std::string base = compiler->ResolveTypeAlias(
            compiler->ResolveQualifiedName(spelled.substr(0, lt)));
        std::vector<std::string> args;
        for (const auto& arg : SplitTopLevelTypeArgs(spelled.substr(lt + 1, spelled.size() - lt - 2)))
        {
            if (!arg.empty() && arg.back() == '>' && arg.find('<') != std::string::npos)
                args.push_back(CanonicalWrapperTypeName(compiler, arg));
            else
                args.push_back(MangleTypeArg(compiler, ResolveTypeArgSpelling(compiler, arg)));
        }
        compiler->ResolveGenericAliasSpelling(base, args);
        return MangleGenericInstance(*compiler, base, args);
    }
    return compiler->ResolveManglingAlias(
        compiler->ResolveTypeAlias(compiler->ResolveQualifiedName(spelled)));
}
bool AllWrapperTypesName(const LLVMBackend* compiler,
                                const std::vector<std::string>& wrapperTypes,
                                const std::string& typeName)
{
    if (wrapperTypes.empty() || typeName.empty()) return false;
    const std::string want = CanonicalWrapperTypeName(compiler, typeName);
    for (const auto& t : wrapperTypes)
        if (t != typeName && CanonicalWrapperTypeName(compiler, t) != want) return false;
    return true;
}
void RecordConsumeSourceName(antlr4::tree::ParseTree* node,
                                    std::unordered_set<std::string>& out,
                                    WrappedSourceNames* wrapped)
{
    if (wrapped == nullptr)
    {
        out.insert(BareSourceText(node));
        return;
    }
    std::vector<std::string> wrapperTypes;
    std::string name = BareSourceText(node, &wrapperTypes);
    if (wrapperTypes.empty())
        out.insert(name);
    else
    {
        auto& slot = (*wrapped)[name];
        slot.insert(slot.end(), wrapperTypes.begin(), wrapperTypes.end());
    }
}
bool ComputeReturnsOwned(const LLVMBackend::DeclTypeAndValue& returnType,
                                CFlatParser::FunctionDefinitionContext* func,
                                const std::vector<LLVMBackend::TypeAndValue>& allParams)
{
    if (returnType.TypeName == "string")
    {
        auto* opId = func != nullptr ? func->operatorFunctionId() : nullptr;
        const bool isPlusOperator = opId != nullptr && opId->Plus() != nullptr;
        const bool isStringConversion = opId != nullptr && opId->String() != nullptr;
        const auto isStringValue = [](const LLVMBackend::TypeAndValue& p) {
            return p.TypeName == "string" && !p.Pointer && !p.ElemPointer;
        };
        const auto isCString = [](const LLVMBackend::TypeAndValue& p) {
            return p.TypeName == "char" && p.Pointer && !p.ElemPointer;
        };
        const auto isStringOperand = [&](const LLVMBackend::TypeAndValue& p) {
            return isStringValue(p) || isCString(p);
        };
        const bool coreStringConcat = isPlusOperator && allParams.size() == 2
            && ((isStringValue(allParams[0])
                    && (isStringOperand(allParams[1])
                        || (allParams[1].TypeName == "IString" && !allParams[1].Pointer)))
                || (isCString(allParams[0]) && isStringOperand(allParams[1])));
        if (coreStringConcat)
            return true;
        if (isStringConversion && allParams.size() == 1 && allParams[0].TypeName == "i32")
            return true;
        if (returnType.IsMove)
            return true;
        return false;
    }
    // 'move <interface>' transfers ownership of the boxed heap object to the caller (the
    // caller is then responsible for 'delete'). An interface return type is not Pointer
    // (its LLVM type is a { vtable, data } fat pointer), so it needs its own case.
    if (returnType.IsMove && (returnType.Pointer || returnType.IsInterface))
        return true;
    // NOTE: a 'move S' struct-VALUE return is deliberately NOT returns-owned. The returned
    // aggregate already carries its owning fields' bits, so the receiving local frees them;
    // also registering it as an owned temp at the call site double-frees (e.g. list<T>.copy()).
    return false;
}
bool IsLastUseOfForeignCxxParam(
    LLVMBackend* compiler, antlr4::ParserRuleContext* useCtx,
    const LLVMBackend::NamedVariable& source, bool allowMoveOnlyReturn)
{
    if (compiler == nullptr || useCtx == nullptr || source.FieldName.size() != 0
        || source.TypeAndValue.Pointer || source.TypeAndValue.IsAlias
        || compiler->IsCoreUniqueType(source.TypeAndValue.TypeName)
        || !(compiler->IsForeignNontrivialCxxClass(source.TypeAndValue.TypeName)
             || compiler->HasForeignNontrivialCxxFieldForAnalysis(source.TypeAndValue.TypeName)))
        return false;
    if (compiler->IsForeignNontrivialCxxClass(source.TypeAndValue.TypeName))
    {
        if (const auto* info = compiler->GetCxxClassInfo(source.TypeAndValue.TypeName);
            info == nullptr
            || ((!info->hasCopyCtor || info->hasDeletedCopyCtor)
                && !(allowMoveOnlyReturn
                     && compiler->FindCxxMoveCtor(source.TypeAndValue.TypeName) != nullptr)))
            return false;
    }
    else if (!compiler->IsCopyableTypeForAnalysis(source.TypeAndValue.TypeName)) return false;
    const std::string name = source.CallerName.empty()
        ? source.TypeAndValue.VariableName : source.CallerName.get();
    if (name.empty() || !compiler->IsFunctionParameter(name) || useCtx->getText() != name)
        return false;
    const auto parameter = compiler->GetFunctionArgument(name);
    if (parameter.Storage == nullptr || source.Storage != parameter.Storage)
        return false;
    // A struct whose member-wise copy is deleted has no copy to fall back on: a use a `return`
    // ends the path after is its last (as IsLastUseOfUncopyableStruct counts it).
    return IsLastBareUseInScope(useCtx, name, nullptr,
                                compiler->HasCxxRecords()
                                    && compiler->HasUncopyableCxxField(source.TypeAndValue.TypeName));
}

// The function body enclosing `useCtx` (null outside a function, and inside a lambda unless
// `ownParam` names one of that lambda's own parameters - then the lambda body).
static antlr4::tree::ParseTree* EnclosingFunctionBody(antlr4::ParserRuleContext* useCtx,
                                                      const std::string& ownParam = {})
{
    for (antlr4::tree::ParseTree* node = useCtx; node != nullptr; node = node->parent)
    {
        if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(node))
        {
            if (!ownParam.empty() && lambda->lambdaParamList() != nullptr)
                for (auto* param : lambda->lambdaParamList()->lambdaParam())
                    if (param->Identifier() != nullptr && param->Identifier()->getText() == ownParam)
                        return lambda->lambdaBody();
            return nullptr;
        }
        if (auto* fn = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
            return fn->compoundStatement();
    }
    return nullptr;
}

bool IsLastUseOfUncopyableStruct(
    LLVMBackend* compiler, antlr4::ParserRuleContext* useCtx,
    const LLVMBackend::NamedVariable& source)
{
    if (compiler == nullptr || useCtx == nullptr || source.FieldName.size() != 0
        || source.TypeAndValue.Pointer || source.TypeAndValue.IsAlias || source.Storage == nullptr
        || source.IsElementAccess || !compiler->HasCxxRecords())
        return false;
    // A C++ class counts only as a forwarded by-value parameter (a local keeps clang's refusal).
    const bool cxxClass = compiler->CxxTrivialCopyCtorRefusal(source.TypeAndValue.TypeName, false, false)
        != LLVMBackend::CxxCopyCtorFault::None;
    std::string fieldPath, fieldType;
    LLVMBackend::CxxCopyCtorFault fault = LLVMBackend::CxxCopyCtorFault::None;
    if (!cxxClass && !compiler->FindUncopyableCxxField(source.TypeAndValue.TypeName, false, fieldPath,
                                                       fieldType, fault))
        return false;
    const std::string name = source.CallerName.empty()
        ? source.TypeAndValue.VariableName : source.CallerName.get();
    if (name.empty() || useCtx->getText() != name) return false;
    if (cxxClass && !compiler->IsFunctionParameter(name)) return false;
    if (compiler->IsFunctionParameter(name))
    {
        const auto parameter = compiler->GetFunctionArgument(name);
        if (parameter.Storage == nullptr || source.Storage != parameter.Storage) return false;
        return IsLastBareUseInScope(useCtx, name, nullptr, true);
    }
    // A local slot (never a global); the declaring block below is found lexically.
    if (!llvm::isa<llvm::AllocaInst>(source.Storage)) return false;
    // The local's scope: the innermost enclosing block declaring `name` before the use.
    antlr4::tree::ParseTree* body = EnclosingFunctionBody(useCtx);
    const size_t useToken = (size_t)useCtx->getStart()->getTokenIndex();
    for (antlr4::tree::ParseTree* node = useCtx->parent; node != nullptr; node = node->parent)
    {
        auto* block = RuleAs<CFlatParser::CompoundStatementContext>(node);
        if (block != nullptr && block->blockItemList() != nullptr)
            for (auto* item : block->blockItemList()->blockItem())
            {
                auto* declaration = item->declaration();
                if (item->getStart() == nullptr || (size_t)item->getStart()->getTokenIndex() >= useToken
                    || declaration == nullptr || declaration->initDeclaratorList() == nullptr)
                    continue;
                for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                {
                    auto* declarator = init->declarator();
                    auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
                    if (direct != nullptr && direct->Identifier() != nullptr
                        && direct->Identifier()->getText() == name)
                        return IsLastBareUseInScope(useCtx, name, block, true);
                }
            }
        if (node == body) break;
    }
    return false;
}

bool IsLastBareUseInScope(antlr4::ParserRuleContext* useCtx, const std::string& name,
                          antlr4::tree::ParseTree* scope, bool returnEndsPath)
{
    antlr4::tree::ParseTree* body = EnclosingFunctionBody(useCtx, scope == nullptr ? name : std::string());
    if (body == nullptr) return false;
    if (scope != nullptr) body = scope;

    struct Occurrence
    {
        size_t token = 0;
        bool inLoop = false;
        bool inNestedLambda = false;
        CFlatParser::LambdaExpressionContext* lambda = nullptr;   // outermost nested lambda
        int lambdaDepth = 0;
    };
    std::vector<Occurrence> occurrences;
    // Declaration contexts supply lexical slot identity for later uses not visited yet.
    auto isShadowedByLocal = [&](CFlatParser::PrimaryExpressionContext* primary) {
        const size_t token = (size_t)primary->getStart()->getTokenIndex();
        for (auto* parent = primary->parent; parent != nullptr && parent != body;
             parent = parent->parent)
        {
            auto* block = RuleAs<CFlatParser::CompoundStatementContext>(parent);
            if (block == nullptr || block->blockItemList() == nullptr) continue;
            for (auto* item : block->blockItemList()->blockItem())
            {
                if (item->getStart() == nullptr
                    || (size_t)item->getStart()->getTokenIndex() >= token)
                    continue;
                if (auto* declaration = item->declaration())
                {
                    if (declaration->initDeclaratorList() == nullptr) continue;
                    for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                    {
                        auto* declarator = init->declarator();
                        auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
                        if (direct != nullptr && direct->Identifier() != nullptr
                            && direct->Identifier()->getText() == name)
                            return true;
                    }
                }
                if (auto* destructuring = item->destructuringDeclaration())
                    for (auto* entry : destructuring->destructuringEntry())
                        if (entry->Identifier() != nullptr
                            && entry->Identifier()->getText() == name)
                            return true;
            }
        }
        return false;
    };
    auto collect = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        // A nested lambda's own parameter named `name` is a different binding.
        if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(node);
            lambda != nullptr && lambda->lambdaParamList() != nullptr)
            for (auto* param : lambda->lambdaParamList()->lambdaParam())
                if (param->Identifier() != nullptr && param->Identifier()->getText() == name)
                    return;
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
            primary != nullptr && primary->genericIdentifier() != nullptr)
        {
            if (primary->getText() == name)
            {
                if (isShadowedByLocal(primary)) return;
                bool inLoop = false;
                bool inNestedLambda = false;
                int lambdaDepth = 0;
                CFlatParser::LambdaExpressionContext* outerLambda = nullptr;
                for (auto* parent = primary->parent; parent != nullptr && parent != body;
                     parent = parent->parent)
                {
                    if (RuleAs<CFlatParser::IterationStatementContext>(parent) != nullptr)
                        inLoop = true;
                    if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(parent))
                    {
                        inNestedLambda = true;
                        outerLambda = lambda;
                        lambdaDepth++;
                    }
                }
                occurrences.push_back({ (size_t)primary->getStart()->getTokenIndex(),
                                        inLoop, inNestedLambda, outerLambda, lambdaDepth });
            }
            return;
        }
        for (auto* child : node->children) self(self, child);
    };
    collect(collect, body);
    // A constructor's list runs before its body, in field order rather than token order: a use in
    // the list is the last one only when the name occurs nowhere else in the list or the body.
    for (antlr4::tree::ParseTree* node = useCtx; node != nullptr && node != body; node = node->parent)
        if (auto* fn = RuleAs<CFlatParser::FunctionDefinitionContext>(node->parent))
        {
            if (node != fn->constructorInitializerList()) break;
            collect(collect, node);
            if (occurrences.size() > 1) return false;
            break;
        }

    const size_t useToken = (size_t)useCtx->getStart()->getTokenIndex();
    // Later at run time: lexically later, or in the destination of a right-first assignment.
    auto isLater = [&](size_t token) {
        return token > useToken || IsReadByOpenRightFirstDestination(useCtx, token);
    };
    auto occursIn = [&](antlr4::tree::ParseTree* node) {
        const auto interval = node->getSourceInterval();
        for (const auto& occurrence : occurrences)
            if (isLater(occurrence.token) && (ssize_t)occurrence.token >= interval.a
                && (ssize_t)occurrence.token <= interval.b)
                return true;
        return false;
    };
    // `returnEndsPath`: a `return` after the use (no use between) makes later uses unreachable.
    auto returnGuarded = [&]() {
        for (antlr4::tree::ParseTree* node = useCtx; node != nullptr && node != body->parent;
             node = node->parent)
        {
            auto* item = RuleAs<CFlatParser::BlockItemContext>(node);
            auto* block = item != nullptr && item->parent != nullptr
                ? RuleAs<CFlatParser::BlockItemListContext>(item->parent) : nullptr;
            if (block == nullptr) continue;
            auto items = block->blockItem();
            for (size_t i = std::find(items.begin(), items.end(), item) - items.begin(); i < items.size(); ++i)
            {
                auto* statement = items[i]->statement();
                auto* jump = statement != nullptr ? statement->jumpStatement() : nullptr;
                if (jump != nullptr && jump->Return() != nullptr) return !occursIn(items[i]);
                if (occursIn(items[i])) return false;
            }
        }
        return false;
    };
    // A capture before the use is harmless only when its lambda is the whole initializer of a
    // named local whose binding (lexically resolved) appears only as the callee of a direct call
    // `f(...)` before the use, never inside another lambda: the closure cannot run afterwards.
    // Does `list` declare `id` with an initDeclarator that ends before `token` (in scope there)?
    auto declaresBefore = [](CFlatParser::InitDeclaratorListContext* list, const std::string& id,
                             size_t token) {
        if (list == nullptr) return false;
        for (auto* init : list->initDeclarator())
        {
            auto* direct = init->declarator() != nullptr ? init->declarator()->directDeclarator() : nullptr;
            if (direct != nullptr && direct->Identifier() != nullptr && direct->Identifier()->getText() == id
                && init->getStop() != nullptr && (size_t)init->getStop()->getTokenIndex() < token)
                return true;
        }
        return false;
    };
    auto closureDeadAfterUse = [&](CFlatParser::LambdaExpressionContext* lambda) {
        if (lambda == nullptr) return false;
        CFlatParser::InitDeclaratorContext* init = nullptr;
        for (auto* parent = lambda->parent; parent != nullptr && parent != body; parent = parent->parent)
            if ((init = RuleAs<CFlatParser::InitDeclaratorContext>(parent)) != nullptr) break;
        if (init == nullptr || init->initializer() == nullptr
            || init->initializer()->getText() != lambda->getText())
            return false;
        auto* direct = init->declarator() != nullptr ? init->declarator()->directDeclarator() : nullptr;
        if (direct == nullptr || direct->Identifier() == nullptr) return false;
        const std::string closureName = direct->Identifier()->getText();
        CFlatParser::CompoundStatementContext* scope = nullptr;
        for (auto* parent = init->parent; parent != nullptr; parent = parent->parent)
            if ((scope = RuleAs<CFlatParser::CompoundStatementContext>(parent)) != nullptr) break;
        if (scope == nullptr) return false;
        const size_t declEnd = (size_t)init->getStop()->getTokenIndex();
        // Does `primary` resolve to the closure local (not a nested declaration or lambda param)?
        auto bindsClosure = [&](CFlatParser::PrimaryExpressionContext* primary) {
            const size_t token = (size_t)primary->getStart()->getTokenIndex();
            for (auto* parent = primary->parent; parent != nullptr && parent != scope; parent = parent->parent)
            {
                if (auto* inner = RuleAs<CFlatParser::LambdaExpressionContext>(parent);
                    inner != nullptr && inner->lambdaParamList() != nullptr)
                    for (auto* param : inner->lambdaParamList()->lambdaParam())
                        if (param->Identifier() != nullptr && param->Identifier()->getText() == closureName)
                            return false;
                if (auto* block = RuleAs<CFlatParser::CompoundStatementContext>(parent);
                    block != nullptr && block->blockItemList() != nullptr)
                    for (auto* item : block->blockItemList()->blockItem())
                        if (item->declaration() != nullptr
                            && declaresBefore(item->declaration()->initDeclaratorList(), closureName, token))
                            return false;
                if (auto* loop = RuleAs<CFlatParser::IterationStatementContext>(parent);
                    loop != nullptr && loop->forCondition() != nullptr
                    && loop->forCondition()->forDeclaration() != nullptr
                    && declaresBefore(loop->forCondition()->forDeclaration()->initDeclaratorList(),
                                      closureName, token))
                    return false;
            }
            return true;
        };
        bool safe = true;
        auto scan = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr || !safe) return;
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
                primary != nullptr && primary->genericIdentifier() != nullptr)
            {
                const size_t token = (size_t)primary->getStart()->getTokenIndex();
                if (primary->getText() != closureName || token <= declEnd || !bindsClosure(primary))
                    return;
                // `(inner)(...)`: the callee is the outermost parenthesized primary wrapping the name.
                antlr4::ParserRuleContext* callee = primary;
                for (auto* parent = primary->parent; parent != nullptr && parent != scope; parent = parent->parent)
                    if (auto* wrap = RuleAs<CFlatParser::PrimaryExpressionContext>(parent))
                    {
                        if (wrap->getText() != "(" + callee->getText() + ")") break;
                        callee = wrap;
                    }
                auto* call = RuleAs<CFlatParser::PostfixExpressionContext>(callee->parent);
                auto* open = call != nullptr && call->children.size() > 1 && call->children[0] == callee
                    ? TreeAs<antlr4::tree::TerminalNode>(call->children[1]) : nullptr;
                bool inLambda = false;
                for (auto* parent = primary->parent; parent != nullptr && parent != scope; parent = parent->parent)
                    if (RuleAs<CFlatParser::LambdaExpressionContext>(parent) != nullptr) inLambda = true;
                if (open == nullptr || open->getText() != "(" || inLambda || isLater(token)) safe = false;
                return;
            }
            for (auto* child : node->children) self(self, child);
        };
        scan(scan, scope);
        return safe;
    };
    bool found = false;
    bool later = false;
    for (const auto& occurrence : occurrences)
    {
        if (occurrence.token == useToken && !found)
        {
            found = true;
            if (occurrence.inLoop || occurrence.inNestedLambda) return false;
            continue;
        }
        if (occurrence.inNestedLambda)
        {
            if (isLater(occurrence.token) || occurrence.lambdaDepth != 1
                || !closureDeadAfterUse(occurrence.lambda))
                return false;
            continue;
        }
        if (isLater(occurrence.token)) later = true;
    }
    if (!found) return false;
    return !later || (returnEndsPath && returnGuarded());
}
void CollectOwnReturnExpressions(antlr4::tree::ParseTree* node,
                                        std::vector<CFlatParser::ExpressionContext*>& out,
                                        const IfConstEvaluator& evalIfConst)
{
    if (node == nullptr || HoldsNoOwnStatement(node)) return;
    if (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node) != nullptr) return;
    if (auto* sel = AsRuleCtx<CFlatParser::SelectionStatementContext>(node);
        sel != nullptr && sel->If() != nullptr && sel->Const() != nullptr && evalIfConst)
    {
        const int decision = evalIfConst(sel->expression());
        if (decision >= 0)
        {
            auto branches = sel->statement();
            const size_t index = decision == 1 ? 0 : 1;
            if (index < branches.size())
                CollectOwnReturnExpressions(branches[index], out, evalIfConst);
            return;
        }
    }
    if (auto* jump = AsRuleCtx<CFlatParser::JumpStatementContext>(node))
        if (jump->expression() != nullptr) out.push_back(jump->expression());
    for (auto* child : node->children)
        CollectOwnReturnExpressions(child, out, evalIfConst);
}
void CollectOwnReturnStatements(antlr4::tree::ParseTree* node,
                                       std::vector<CFlatParser::JumpStatementContext*>& out)
{
    if (node == nullptr || HoldsNoOwnStatement(node)) return;
    if (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node) != nullptr) return;
    if (auto* jump = AsRuleCtx<CFlatParser::JumpStatementContext>(node))
        if (jump->Return() != nullptr) out.push_back(jump);
    for (auto* child : node->children)
        CollectOwnReturnStatements(child, out);
}
bool HasNonAutomaticStorageClass(CFlatParser::DeclarationSpecifiersContext* declSpecs)
{
    if (declSpecs == nullptr) return false;
    for (auto* spec : declSpecs->declarationSpecifier())
        if (auto* storage = spec->storageClassSpecifier(); storage != nullptr)
            if (storage->Static() != nullptr || storage->ThreadLocal() != nullptr
                || storage->Extern() != nullptr)
                return true;
    return false;
}
bool IsBareReturnIdentifier(const std::string& text)
{
    if (text.empty()) return false;
    auto initial = [](unsigned char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
    auto subsequent = [&](unsigned char c) { return initial(c) || (c >= '0' && c <= '9'); };
    if (!initial(static_cast<unsigned char>(text.front()))) return false;
    return std::all_of(text.begin() + 1, text.end(), [&](char c) {
        return subsequent(static_cast<unsigned char>(c));
    });
}
void NamedLocalReturnVisit(antlr4::tree::ParseTree* node, NamedLocalReturnScan& scan)
{
    if (node == nullptr) return;
    if (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node) != nullptr) return;
    auto visitChildren = [&]() {
        for (auto* child : node->children) NamedLocalReturnVisit(child, scan);
    };
    if (RuleAs<CFlatParser::CompoundStatementContext>(node) != nullptr)
    {
        scan.scopes.emplace_back();
        visitChildren();
        scan.scopes.pop_back();
        return;
    }
    if (auto* loop = AsRuleCtx<CFlatParser::IterationStatementContext>(node))
    {
        scan.scopes.emplace_back();
        if (loop->In() != nullptr && loop->Identifier() != nullptr)
            scan.Bind(loop->Identifier()->getText(), nullptr);
        visitChildren();
        scan.scopes.pop_back();
        return;
    }
    if (auto* labeled = AsRuleCtx<CFlatParser::LabeledStatementContext>(node))
    {
        // A pattern arm binds its identifier; a plain label (starts with the identifier) does not.
        scan.scopes.emplace_back();
        if (labeled->Identifier() != nullptr
            && labeled->getStart()->getType() != CFlatParser::Identifier)
            scan.Bind(labeled->Identifier()->getText(), nullptr);
        visitChildren();
        scan.scopes.pop_back();
        return;
    }
    if (auto* destructuring = RuleAs<CFlatParser::DestructuringDeclarationContext>(node))
    {
        for (auto* entry : destructuring->destructuringEntry())
            if (entry->Identifier() != nullptr) scan.Bind(entry->Identifier()->getText(), nullptr);
        return;
    }
    if (auto* forDecl = RuleAs<CFlatParser::ForDeclarationContext>(node))
    {
        if (forDecl->initDeclaratorList() != nullptr)
            for (auto* init : forDecl->initDeclaratorList()->initDeclarator())
                if (init->declarator() != nullptr)
                    scan.Bind(getDirectDeclName(init->declarator()->directDeclarator()), nullptr);
        return;
    }
    if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
    {
        const bool automatic = !HasNonAutomaticStorageClass(declaration->declarationSpecifiers());
        if (declaration->initDeclaratorList() != nullptr)
            for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                if (init->declarator() != nullptr && init->declarator()->directDeclarator() != nullptr)
                    scan.Bind(getDirectDeclName(init->declarator()->directDeclarator()),
                              automatic ? init->declarator()->directDeclarator() : nullptr);
        return;
    }
    if (auto* jump = AsRuleCtx<CFlatParser::JumpStatementContext>(node))
    {
        if (jump->Return() == nullptr) { visitChildren(); return; }
        // Only a bare identifier token (no cast, wrapper, or `move`) names a local; the leaf node
        // is read because `return move a;` concatenates to the text "movea".
        size_t named = NamedLocalReturnScan::kNoCandidate;
        if (jump->expression() != nullptr && jump->compoundStatement() == nullptr)
        {
            std::vector<std::string> wrapperTypes;
            auto* leaf = TreeAs<antlr4::tree::TerminalNode>(
                BareSourceLeaf(jump->expression(), &wrapperTypes));
            if (wrapperTypes.empty() && leaf != nullptr
                && leaf->getSymbol()->getType() == CFlatParser::Identifier)
            {
                const std::string returned = leaf->getText();
                if (IsBareReturnIdentifier(returned))
                    named = scan.Resolve(returned);
            }
        }
        scan.Return(named);
        return;
    }
    visitChildren();
}
std::vector<CFlatParser::DirectDeclaratorContext*> ClassifyNamedLocalReturnCandidates(
    CFlatParser::FunctionDefinitionContext* func)
{
    std::vector<CFlatParser::DirectDeclaratorContext*> out;
    if (func == nullptr || func->compoundStatement() == nullptr
        || func->compoundStatement()->blockItemList() == nullptr)
        return out;

    NamedLocalReturnScan scan;
    scan.scopes.emplace_back();
    if (func->parameterTypeList() != nullptr && func->parameterTypeList()->parameterList() != nullptr)
        for (auto* param : func->parameterTypeList()->parameterList()->parameterDeclaration())
            if (param->declarator() != nullptr && param->declarator()->directDeclarator() != nullptr)
                scan.Bind(getDirectDeclName(param->declarator()->directDeclarator()), nullptr);
    NamedLocalReturnVisit(func->compoundStatement(), scan);
    for (const auto& candidate : scan.candidates)
        if (candidate.named && !candidate.killed) out.push_back(candidate.declarator);
    return out;
}
std::vector<CFlatParser::DirectDeclaratorContext*> ClassifyNamedLocalReturnCandidates(
    CFlatParser::LambdaExpressionContext* lambda)
{
    std::vector<CFlatParser::DirectDeclaratorContext*> out;
    if (lambda == nullptr || lambda->lambdaBody() == nullptr
        || lambda->lambdaBody()->compoundStatement() == nullptr)
        return out;

    NamedLocalReturnScan scan;
    scan.scopes.emplace_back();
    if (lambda->lambdaParamList() != nullptr)
        for (auto* param : lambda->lambdaParamList()->lambdaParam())
            if (param->Identifier() != nullptr)
                scan.Bind(param->Identifier()->getText(), nullptr);
    NamedLocalReturnVisit(lambda->lambdaBody()->compoundStatement(), scan);
    for (const auto& candidate : scan.candidates)
        if (candidate.named && !candidate.killed) out.push_back(candidate.declarator);
    return out;
}
// The values a returned expression can hand back: a `?:` gives its two arms (nested or
// parenthesized ones followed), as `if (c) return a; return b;` does; any other node is a leaf.
static void CollectReturnArmLeaves(antlr4::tree::ParseTree* node, std::vector<antlr4::tree::ParseTree*>& out)
{
    antlr4::tree::ParseTree* inner = node;
    while (inner != nullptr && inner->children.size() == 1) inner = inner->children[0];
    if (auto* cond = RuleAs<CFlatParser::ConditionalExpressionContext>(inner);
        cond != nullptr && cond->children.size() == 5)
    {
        CollectReturnArmLeaves(cond->children[2], out);
        CollectReturnArmLeaves(cond->children[4], out);
        return;
    }
    if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(inner);
        primary != nullptr && primary->LeftParen() != nullptr && primary->expression() != nullptr
        && primary->children.size() == 3)
    {
        CollectReturnArmLeaves(primary->expression(), out);
        return;
    }
    out.push_back(node);
}
ValueStructReturnKind ClassifyValueStructReturns(
    const LLVMBackend* compiler,
    CFlatParser::FunctionDefinitionContext* func,
    const LLVMBackend::DeclTypeAndValue& returnType,
    const std::vector<LLVMBackend::TypeAndValue>& allParams,
    std::string* outBorrowedParamName,
    bool declaredAlias)
{
    if (func == nullptr || func->compoundStatement() == nullptr) return ValueStructReturnKind::NotApplicable;
    if (returnType.TypeName.empty() || returnType.Pointer || returnType.ElemPointer) return ValueStructReturnKind::NotApplicable;
    if (returnType.IsMove || returnType.IsAlias) return ValueStructReturnKind::NotApplicable;

    std::vector<CFlatParser::ExpressionContext*> returns;
    CollectOwnReturnExpressions(func->compoundStatement(), returns);
    if (returns.empty()) return ValueStructReturnKind::NotApplicable;

    // One returned expression counts as a borrow only when EVERY `?:` arm it hands back is a borrowed
    // param; a partly owned `?:` stays 'other' so the join check names its arms, as before.
    auto borrowedArm = [&](antlr4::tree::ParseTree* node) -> bool {
        // `return (p);` / `return (T)p;` hand back the same borrow `return p;` does. Peel the
        // wrappers; a peeled CAST counts only when it names the return type itself (below).
        std::vector<std::string> wrapperTypes;
        const std::string text = BareSourceText(node, &wrapperTypes);
        if (!wrapperTypes.empty() && !AllWrapperTypesName(compiler, wrapperTypes, returnType.TypeName))
            return false;
        for (const auto& p : allParams)
        {
            if (p.VariableName != text) continue;
            if (p.TypeName != returnType.TypeName) continue;
            if (p.Pointer || p.ElemPointer || compiler->IsMoveOrCoreUniqueValue(p) || p.IsAlias) continue;
            // A param the body also consumes (`w += k; return w;`) is owned by the callee, so its
            // return hands out that value; only a return-only sink is still a borrow here.
            if (p.IsOwningSink && (!p.IsReturnInferredSink || p.IsWriteInferredSink)) continue;
            if (outBorrowedParamName && outBorrowedParamName->empty()) *outBorrowedParamName = p.VariableName;
            return true;
        }
        return false;
    };
    int borrowed = 0;
    int other = 0;
    for (auto* expr : returns)
    {
        // Only a declared 'alias' return reads the arms, as the sink inference does; without it an
        // owning `?:` keeps the join diagnostic.
        std::vector<antlr4::tree::ParseTree*> arms;
        if (declaredAlias) CollectReturnArmLeaves(expr, arms);
        else arms.push_back(expr);
        const bool allBorrowed = std::all_of(arms.begin(), arms.end(), borrowedArm);
        if (allBorrowed) ++borrowed; else ++other;
    }
    if (borrowed == 0) return ValueStructReturnKind::NotApplicable;
    return other == 0 ? ValueStructReturnKind::AllBorrowedParam : ValueStructReturnKind::Mixed;
}
bool ReturnsOnlyMovedByValueParam(
    const LLVMBackend* compiler,
    CFlatParser::FunctionDefinitionContext* func,
    const LLVMBackend::DeclTypeAndValue& returnType,
    const std::vector<LLVMBackend::TypeAndValue>& allParams)
{
    if (func == nullptr || func->compoundStatement() == nullptr) return false;
    if (returnType.TypeName.empty() || returnType.Pointer || returnType.ElemPointer) return false;
    if (returnType.IsMove || returnType.IsAlias) return false;
    std::vector<CFlatParser::ExpressionContext*> returns;
    CollectOwnReturnExpressions(func->compoundStatement(), returns);
    if (returns.empty()) return false;
    for (auto* expr : returns)
    {
        // Descend single-child links only: the move must be the whole returned expression.
        antlr4::tree::ParseTree* node = expr;
        while (node != nullptr && RuleAs<CFlatParser::MoveExpressionContext>(node) == nullptr
            && node->children.size() == 1)
            node = node->children[0];
        auto* move = RuleAs<CFlatParser::MoveExpressionContext>(node);
        if (move == nullptr || move->unaryExpression() == nullptr) return false;
        const std::string name = move->unaryExpression()->getText();
        if (!IsIdentifierText(name)) return false;
        bool movedParam = false;
        for (const auto& p : allParams)
        {
            if (p.VariableName != name || p.TypeName != returnType.TypeName) continue;
            if (p.Pointer || p.ElemPointer || compiler->IsMoveOrCoreUniqueValue(p) || p.IsAlias) continue;
            movedParam = true;
            break;
        }
        if (!movedParam) return false;
    }
    return true;
}
// The InitDeclarator that binds `lambda` as a local's whole initializer, or null when its value
// leaves the statement (assigned, returned, passed, or nested in a larger expression).
static CFlatParser::InitDeclaratorContext* LocalLambdaBinding(antlr4::tree::ParseTree* lambda)
{
    antlr4::tree::ParseTree* node = lambda;
    while (AsRuleCtx<CFlatParser::InitializerContext>(node) == nullptr
        && node->parent != nullptr && node->parent->children.size() == 1)
        node = node->parent;
    if (AsRuleCtx<CFlatParser::InitializerContext>(node) == nullptr || node->parent == nullptr)
        return nullptr;
    return AsRuleCtx<CFlatParser::InitDeclaratorContext>(node->parent);
}

static antlr4::tree::TerminalNode* NamedLambdaValueIdentifier(
    antlr4::tree::ParseTree* node, bool allowMove, bool& moved)
{
    if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
        return terminal->getSymbol()->getType() == CFlatParser::Identifier ? terminal : nullptr;
    if (auto* move = RuleAs<CFlatParser::MoveExpressionContext>(node))
    {
        if (!allowMove || move->unaryExpression() == nullptr) return nullptr;
        moved = true;
        return NamedLambdaValueIdentifier(move->unaryExpression(), false, moved);
    }
    if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
        primary != nullptr && primary->expression() != nullptr
        && primary->NameOf() == nullptr && primary->TypeOf() == nullptr)
        return NamedLambdaValueIdentifier(primary->expression(), allowMove, moved);
    if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
        primary != nullptr && primary->genericIdentifier() != nullptr
        && primary->genericIdentifier()->genericTypeParameters() == nullptr)
        return primary->genericIdentifier()->Identifier();
    if (node != nullptr && node->children.size() == 1)
        return NamedLambdaValueIdentifier(node->children.front(), allowMove, moved);
    return nullptr;
}

static bool NamedLambdaContainsToken(antlr4::tree::ParseTree* node, size_t tokenType)
{
    if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
        return terminal->getSymbol()->getType() == tokenType;
    return node != nullptr && std::ranges::any_of(node->children,
        [&](auto* child) { return NamedLambdaContainsToken(child, tokenType); });
}

static void NamedLambdaCollectIdentifiers(antlr4::tree::ParseTree* node,
    std::vector<antlr4::tree::TerminalNode*>& identifiers)
{
    if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
    {
        if (terminal->getSymbol()->getType() == CFlatParser::Identifier)
            identifiers.push_back(terminal);
        return;
    }
    if (node != nullptr)
        for (auto* child : node->children) NamedLambdaCollectIdentifiers(child, identifiers);
}

static CFlatParser::LambdaExpressionContext* DirectLambdaValue(
    antlr4::tree::ParseTree* node)
{
    if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(node)) return lambda;
    if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
        primary != nullptr && primary->expression() != nullptr
        && primary->NameOf() == nullptr && primary->TypeOf() == nullptr)
        return DirectLambdaValue(primary->expression());
    if (node != nullptr && node->children.size() == 1)
        return DirectLambdaValue(node->children.front());
    return nullptr;
}

static bool IsCallCalleeIdentifier(antlr4::tree::ParseTree* identifier);

struct NamedLambdaLeaveScanner
{
    using Declaration = CFlatParser::InitDeclaratorContext;
    struct Event { size_t token; bool uncertain; ClosureLeave leave = {}; };
    struct Reference
    {
        size_t token;
        const Declaration* declaration;
        const CFlatParser::LambdaExpressionContext* owner;
        antlr4::tree::TerminalNode* identifier;
        std::string location;
    };
    std::vector<std::unordered_map<std::string, Declaration*>> scopes;
    std::unordered_set<const Declaration*> staticDeclarations;
    std::unordered_map<const Declaration*, std::vector<Event>> leaves;
    std::unordered_map<const Declaration*, std::vector<Event>> rebinds;
    std::unordered_map<const Declaration*, std::vector<Event>> plainRebinds;
    std::unordered_map<const Declaration*, std::unordered_set<const Declaration*>> shadowedDeclarations;
    std::unordered_map<const CFlatParser::LambdaExpressionContext*, std::pair<Declaration*, size_t>> bindings;
    std::unordered_map<const CFlatParser::LambdaExpressionContext*, size_t> directLeaves;
    std::unordered_map<const CFlatParser::LambdaExpressionContext*, std::unordered_set<Declaration*>> captures;
    std::vector<Reference> references;
    int loopDepth = 0;

    static size_t Token(antlr4::tree::ParseTree* node)
    {
        if (auto* context = dynamic_cast<antlr4::ParserRuleContext*>(node); context != nullptr
            && context->getStart() != nullptr)
            return static_cast<size_t>(context->getStart()->getTokenIndex());
        return 0;
    }

    static std::string Location(const CFlatParser::LambdaExpressionContext* lambda)
    {
        if (lambda == nullptr || lambda->getStart() == nullptr) return {};
        auto* source = lambda->getStart()->getInputStream();
        return std::format("{}:{}:{}", source == nullptr ? "" : source->getSourceName(),
            lambda->getStart()->getLine(), lambda->getStart()->getCharPositionInLine());
    }

    static bool Uncertain(antlr4::tree::ParseTree* node)
    {
        for (auto* parent = node; parent != nullptr; parent = parent->parent)
        {
            if (RuleAs<CFlatParser::SelectionStatementContext>(parent)
                || RuleAs<CFlatParser::IterationStatementContext>(parent)) return true;
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(parent);
                conditional != nullptr && conditional->Question() != nullptr) return true;
            if (auto* logical = RuleAs<CFlatParser::LogicalAndExpressionContext>(parent);
                logical != nullptr && logical->children.size() > 1) return true;
            if (auto* logical = RuleAs<CFlatParser::LogicalOrExpressionContext>(parent);
                logical != nullptr && logical->children.size() > 1) return true;
        }
        return false;
    }

    void RecordReference(CFlatParser::PrimaryExpressionContext* primary,
        const CFlatParser::LambdaExpressionContext* owner)
    {
        if (primary == nullptr || primary->genericIdentifier() == nullptr
            || primary->genericIdentifier()->genericTypeParameters() != nullptr) return;
        auto* identifier = primary->genericIdentifier()->Identifier();
        if (identifier == nullptr) return;
        if (auto* declaration = Resolve(identifier->getText()); declaration != nullptr)
        {
            auto* start = primary->getStart();
            auto* source = start == nullptr ? nullptr : start->getInputStream();
            const std::string location = start == nullptr ? std::string() : std::format("{}:{}:{}",
                source == nullptr ? "" : source->getSourceName(), start->getLine(), start->getCharPositionInLine());
            references.push_back({ Token(primary), declaration, owner, identifier, location });
            if (owner != nullptr) captures[owner].insert(declaration);
        }
    }

    void VisitReferences(antlr4::tree::ParseTree* node,
        const CFlatParser::LambdaExpressionContext* owner = nullptr)
    {
        if (node == nullptr) return;
        if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(node))
        {
            scopes.emplace_back();
            if (lambda->lambdaParamList() != nullptr)
                for (auto* param : lambda->lambdaParamList()->lambdaParam())
                    Bind(param->Identifier()->getText(), nullptr);
            VisitReferences(lambda->lambdaBody(), lambda);
            scopes.pop_back();
            return;
        }
        if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(node))
        {
            scopes.emplace_back();
            for (auto* child : compound->children) VisitReferences(child, owner);
            scopes.pop_back();
            return;
        }
        if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
        {
            auto* list = declaration->initDeclaratorList();
            if (list != nullptr)
                for (auto* item : list->initDeclarator())
                {
                    if (item->declarator() != nullptr && item->declarator()->directDeclarator() != nullptr)
                        Bind(getDirectDeclName(item->declarator()->directDeclarator()), item);
                    VisitReferences(item->initializer(), owner);
                }
            return;
        }
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
            RecordReference(primary, owner);
        for (auto* child : node->children) VisitReferences(child, owner);
    }

    Declaration* Resolve(const std::string& name) const
    {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
            if (auto found = scope->find(name); found != scope->end()) return found->second;
        return nullptr;
    }

    bool IsLocal(const std::string& name) const
    {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
            if (scope->contains(name)) return true;
        return false;
    }

    static bool InScopeAt(const Declaration* declaration, size_t token)
    {
        for (auto* node = declaration == nullptr ? nullptr : declaration->parent;
             node != nullptr; node = node->parent)
            if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(node))
                return compound->getStop() == nullptr || compound->getStop()->getTokenIndex() >= token;
        return true;
    }

    static bool DefinitelyAbrupt(antlr4::tree::ParseTree* node)
    {
        if (auto* jump = RuleAs<CFlatParser::JumpStatementContext>(node))
            return jump->Return() != nullptr;
        if (auto* statement = RuleAs<CFlatParser::StatementContext>(node))
        {
            if (statement->jumpStatement() != nullptr) return DefinitelyAbrupt(statement->jumpStatement());
            if (statement->compoundStatement() != nullptr) return DefinitelyAbrupt(statement->compoundStatement());
            return false;
        }
        if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(node))
        {
            auto* items = compound->blockItemList();
            if (items == nullptr) return false;
            for (auto it = items->blockItem().rbegin(); it != items->blockItem().rend(); ++it)
                if ((*it)->statement() != nullptr) return DefinitelyAbrupt((*it)->statement());
        }
        return false;
    }

    bool UnreachableFrom(const CFlatParser::LambdaExpressionContext* lambda,
        const Reference& reference) const
    {
        const size_t leaveToken = Token(const_cast<CFlatParser::LambdaExpressionContext*>(lambda));
        for (antlr4::tree::ParseTree* node = const_cast<CFlatParser::LambdaExpressionContext*>(lambda);
             node != nullptr; node = node->parent)
        {
            auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(node);
            if (compound == nullptr || compound->blockItemList() == nullptr) continue;
            auto items = compound->blockItemList()->blockItem();
            size_t leaveStatement = items.size();
            for (size_t i = 0; i < items.size(); ++i)
            {
                auto* statement = items[i]->statement();
                if (statement == nullptr || Token(statement) > leaveToken) continue;
                auto* stop = statement->getStop();
                if (stop != nullptr && static_cast<size_t>(stop->getTokenIndex()) >= leaveToken)
                {
                    leaveStatement = i;
                    break;
                }
            }
            if (leaveStatement == items.size()) continue;
            for (size_t i = leaveStatement + 1; i < items.size(); ++i)
            {
                auto* statement = items[i]->statement();
                if (statement == nullptr || !DefinitelyAbrupt(statement)) continue;
                auto* start = statement->getStart();
                if (start != nullptr && reference.token > static_cast<size_t>(start->getTokenIndex()))
                    return true;
                break;
            }
        }
        return false;
    }

    void Bind(const std::string& name, Declaration* declaration)
    {
        if (name.empty() || scopes.empty()) return;
        if (declaration != nullptr)
            if (auto* previous = Resolve(name); previous != nullptr && previous != declaration)
                shadowedDeclarations[previous].insert(declaration);
        scopes.back()[name] = declaration;
    }

    void MarkValue(antlr4::tree::ParseTree* value, bool allowMove)
    {
        if (loopDepth != 0) return;
        bool moved = false;
        auto* identifier = NamedLambdaValueIdentifier(value, allowMove, moved);
        if (identifier == nullptr) return;
        if (Declaration* declaration = Resolve(identifier->getText()))
        {
            leaves[declaration].push_back({ Token(value), Uncertain(value), { value } });
        }
    }

    // The by-value local whose method is called with `argument` (`l.add(move f)`, `w.l.add(move f)`).
    Declaration* ReceiverOf(antlr4::tree::ParseTree* argument) const
    {
        auto* call = argument->parent == nullptr ? nullptr
            : RuleAs<CFlatParser::PostfixExpressionContext>(argument->parent->parent);
        if (call == nullptr || call->children.size() < 3) return nullptr;
        for (auto* part : call->children)
        {
            if (part == argument->parent) break;
            if (NamedLambdaContainsToken(part, CFlatParser::Arrow)) return nullptr;
        }
        bool moved = false;
        auto* root = NamedLambdaValueIdentifier(call->children.front(), false, moved);
        // A plain call has the callee's name there, not a receiver.
        if (root == nullptr || NamedLambdaContainsToken(call->children[1], CFlatParser::LeftParen)) return nullptr;
        Declaration* declaration = Resolve(root->getText());
        auto* list = declaration == nullptr ? nullptr
            : RuleAs<CFlatParser::InitDeclaratorListContext>(declaration->parent);
        auto* statement = list == nullptr ? nullptr : RuleAs<CFlatParser::DeclarationContext>(list->parent);
        if (statement == nullptr || staticDeclarations.contains(declaration)) return nullptr;
        for (auto* specifier : statement->declarationSpecifiers()->declarationSpecifier())
            if (specifier->pointer() != nullptr) return nullptr;
        return declaration;
    }

    void MarkIdentifier(antlr4::tree::TerminalNode* identifier, antlr4::tree::ParseTree* argument)
    {
        if (loopDepth == 0 && identifier != nullptr)
            if (Declaration* declaration = Resolve(identifier->getText()))
                leaves[declaration].push_back({ Token(identifier->parent), Uncertain(identifier),
                    { identifier, ReceiverOf(argument) } });
    }

    static bool IsPlainRebindTarget(const Reference& reference)
    {
        CFlatParser::AssignmentExpressionContext* assignment = nullptr;
        for (antlr4::tree::ParseTree* node = reference.identifier; node != nullptr; node = node->parent)
            if ((assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node)) != nullptr)
                break;
        if (assignment == nullptr || assignment->assignmentOperator() == nullptr
            || assignment->assignmentOperator()->getStart()->getType() != CFlatParser::Assign)
            return false;
        bool ignoredMove = false;
        return NamedLambdaValueIdentifier(assignment->unaryExpression(), false, ignoredMove)
            == reference.identifier;
    }

    void Visit(antlr4::tree::ParseTree* node)
    {
        if (node == nullptr) return;
        if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(node))
        {
            VisitReferences(lambda);
            return;
        }
        if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(node))
        {
            scopes.emplace_back();
            for (auto* child : compound->children) Visit(child);
            scopes.pop_back();
            return;
        }
        if (RuleAs<CFlatParser::IterationStatementContext>(node) != nullptr)
        {
            scopes.emplace_back();
            ++loopDepth;
            for (auto* child : node->children) Visit(child);
            --loopDepth;
            scopes.pop_back();
            return;
        }
        if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
        {
            const bool isStatic = NamedLambdaContainsToken(
                declaration->declarationSpecifiers(), CFlatParser::Static);
            auto* list = declaration->initDeclaratorList();
            if (list == nullptr) return;
            for (auto* item : list->initDeclarator())
            {
                if (item->declarator() != nullptr && item->declarator()->directDeclarator() != nullptr)
                {
                    Bind(getDirectDeclName(item->declarator()->directDeclarator()), item);
                    if (isStatic) staticDeclarations.insert(item);
                    if (item->initializer() != nullptr)
                        if (auto* lambda = DirectLambdaValue(item->initializer()))
                            bindings[lambda] = { item, Token(lambda) };
                }
                if (item->initializer() != nullptr) Visit(item->initializer());
            }
            return;
        }
        if (auto* forDeclaration = RuleAs<CFlatParser::ForDeclarationContext>(node))
        {
            auto* list = forDeclaration->initDeclaratorList();
            if (list != nullptr)
                for (auto* item : list->initDeclarator())
                    if (item->declarator() != nullptr && item->declarator()->directDeclarator() != nullptr)
                        Bind(getDirectDeclName(item->declarator()->directDeclarator()), item);
            return;
        }
        if (auto* jump = RuleAs<CFlatParser::JumpStatementContext>(node);
            jump != nullptr && jump->Return() != nullptr)
        {
            if (jump->expression() != nullptr)
                if (auto* lambda = DirectLambdaValue(jump->expression()); lambda != nullptr)
                {
                    directLeaves[lambda] = Token(lambda);
                    VisitReferences(lambda);
                }
            if (jump->expression() != nullptr) MarkValue(jump->expression(), true);
            return;
        }
        if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
            assignment != nullptr && assignment->assignmentOperator() != nullptr
            && assignment->assignmentExpression() != nullptr)
        {
            auto* target = assignment->unaryExpression();
            bool ignoredMove = false;
            auto* targetIdentifier = NamedLambdaValueIdentifier(target, false, ignoredMove);
            if (auto* lambda = DirectLambdaValue(assignment->assignmentExpression()); lambda != nullptr
                && targetIdentifier != nullptr)
                if (Declaration* targetDeclaration = Resolve(targetIdentifier->getText()))
                    bindings[lambda] = { targetDeclaration, Token(lambda) };

            if (targetIdentifier != nullptr)
                if (Declaration* targetDeclaration = Resolve(targetIdentifier->getText()))
                {
                    rebinds[targetDeclaration].push_back({ Token(assignment), Uncertain(assignment) });
                    if (assignment->assignmentOperator()->getStart()->getType() == CFlatParser::Assign)
                        plainRebinds[targetDeclaration].push_back({ Token(assignment), Uncertain(assignment) });
                }

            bool sourceMove = false;
            auto* source = NamedLambdaValueIdentifier(assignment->assignmentExpression(), true, sourceMove);
            const std::string targetName = targetIdentifier == nullptr ? "" : targetIdentifier->getText();
            const bool targetIsStatic = targetIdentifier != nullptr
                && staticDeclarations.contains(Resolve(targetName));
            if (auto* lambda = DirectLambdaValue(assignment->assignmentExpression()); lambda != nullptr
                && (targetIsStatic || (targetIdentifier != nullptr && !IsLocal(targetName))
                    || (targetIdentifier == nullptr && NamedLambdaContainsToken(target, CFlatParser::Arrow))))
                directLeaves[lambda] = Token(lambda);
            if (source != nullptr && (targetIsStatic
                || (targetIdentifier != nullptr && !IsLocal(targetName))
                || (targetIdentifier == nullptr && NamedLambdaContainsToken(target, CFlatParser::Arrow))))
                MarkValue(assignment->assignmentExpression(), true);
        }
        if (auto* argument = RuleAs<CFlatParser::ArgumentNamedExpressionContext>(node))
        {
            auto* value = argument->assignmentExpression();
            bool moved = false;
            auto* identifier = NamedLambdaValueIdentifier(value, true, moved);
            if (moved && identifier != nullptr) MarkIdentifier(identifier, argument);
            else if (NamedLambdaContainsToken(value, CFlatParser::Move))
            {
                std::vector<antlr4::tree::TerminalNode*> identifiers;
                NamedLambdaCollectIdentifiers(value, identifiers);
                if (identifiers.size() == 1) MarkIdentifier(identifiers.front(), argument);
            }
        }
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
            RecordReference(primary, nullptr);
        for (auto* child : node->children) Visit(child);
    }
};

void MainListener::ScanNamedLambdaLeaves(CFlatParser::FunctionDefinitionContext* func)
{
    NamedLambdaLeaveScanner scan;
    scan.scopes.emplace_back();
    if (func != nullptr && func->parameterTypeList() != nullptr
        && func->parameterTypeList()->parameterList() != nullptr)
        for (auto* parameter : func->parameterTypeList()->parameterList()->parameterDeclaration())
            if (parameter->declarator() != nullptr && parameter->declarator()->directDeclarator() != nullptr)
                scan.Bind(getDirectDeclName(parameter->declarator()->directDeclarator()), nullptr);
    if (func != nullptr && func->compoundStatement() != nullptr) scan.Visit(func->compoundStatement());
    for (const auto& [lambda, _] : scan.captures)
    {
        const std::string location = NamedLambdaLeaveScanner::Location(lambda);
        namedLambdaLeaves_.erase(location);
        namedLambdaMoveBlocked_.erase(location);
        lambdaCaptureStorageByLocation_.erase(location);
    }
    for (const auto& reference : scan.references)
        namedLambdaInvalidUses_.erase(reference.location);
    struct LeavingLambda
    {
        const CFlatParser::LambdaExpressionContext* lambda;
        NamedLambdaLeaveScanner::Declaration* source;
        size_t token;
    };
    std::vector<LeavingLambda> leavingLambdas;
    for (const auto& [lambda, binding] : scan.bindings)
    {
        const auto [declaration, bindingToken] = binding;
        const auto leaves = scan.leaves.find(declaration);
        if (leaves == scan.leaves.end()) continue;
        std::vector<ClosureLeave> sites;
        size_t leaveToken = 0;
        const auto rebindEvents = scan.rebinds.find(declaration);
        const bool uncertainRebind = rebindEvents != scan.rebinds.end()
            && std::ranges::any_of(rebindEvents->second,
                [&](const auto& rebind) { return rebind.token > bindingToken && rebind.uncertain; });
        if (uncertainRebind) continue;
        for (const auto& leave : leaves->second)
        {
            if (leave.token <= bindingToken) continue;
            if (leave.uncertain && rebindEvents != scan.rebinds.end()
                && std::ranges::any_of(rebindEvents->second,
                    [&](const auto& rebind) { return rebind.token > bindingToken; })) continue;
            bool blocked = false;
            if (rebindEvents != scan.rebinds.end())
                for (const auto& rebind : rebindEvents->second)
                    if (rebind.token > bindingToken && rebind.token < leave.token)
                    { blocked = true; break; }
            if (blocked) continue;
            if (sites.empty()) leaveToken = leave.token;
            sites.push_back(leave.leave);
        }
        bool moves = !sites.empty();
        if (moves)
            for (auto* source : scan.captures[lambda])
                if (std::ranges::any_of(scan.references, [&](const auto& reference) {
                        return reference.declaration == source && reference.owner == nullptr
                            && reference.token > bindingToken && reference.token < leaveToken;
                    }))
                {
                    moves = false;
                    break;
                }
        const std::string location = NamedLambdaLeaveScanner::Location(lambda);
        if (moves) namedLambdaLeaves_[location] = std::move(sites);
        if (moves)
            for (auto* source : scan.captures[lambda])
                leavingLambdas.push_back({ lambda, source, bindingToken });
    }
    for (const auto& [lambda, token] : scan.directLeaves)
        for (auto* source : scan.captures[lambda])
            leavingLambdas.push_back({ lambda, source, token });

    // Would moving `leaving.source` into `leaving.lambda` strand an earlier closure? Collects its later uses.
    auto strandsEarlierClosure = [&](const LeavingLambda& leaving,
        std::vector<const NamedLambdaLeaveScanner::Reference*>& laterUses) -> bool
    {
        bool escapedBeforeMove = false;
        for (const auto& [otherLambda, otherBinding] : scan.bindings)
        {
            const auto [otherDeclaration, otherToken] = otherBinding;
            if (otherLambda == leaving.lambda || otherToken >= leaving.token
                || !NamedLambdaLeaveScanner::InScopeAt(otherDeclaration, leaving.token)
                || !scan.captures[otherLambda].contains(leaving.source))
                continue;
            bool usedBeforeMove = false;
            bool usedAfterMove = false;
            bool shadowedUseAfterMove = false;
            bool unreachableUseAfterMove = false;
            const auto plainRebinds = scan.plainRebinds.find(otherDeclaration);
            for (const auto& reference : scan.references)
                if (reference.declaration == otherDeclaration && reference.token > otherToken
                    && reference.token < leaving.token)
                {
                    usedBeforeMove = true;
                    if (reference.owner != nullptr || !IsCallCalleeIdentifier(reference.identifier))
                    {
                        escapedBeforeMove = true;
                        break;
                    }
                }
            if (escapedBeforeMove) break;
            for (const auto& reference : scan.references)
                if (reference.declaration == otherDeclaration && reference.token > leaving.token
                    && !NamedLambdaLeaveScanner::IsPlainRebindTarget(reference)
                    && !scan.UnreachableFrom(leaving.lambda, reference))
                {
                    if (plainRebinds != scan.plainRebinds.end()
                        && std::ranges::any_of(plainRebinds->second, [&](const auto& rebind) {
                            return rebind.token > leaving.token && rebind.token <= reference.token
                                && !rebind.uncertain;
                        })) continue;
                    usedAfterMove = true;
                    laterUses.push_back(&reference);
                }
            if (const auto shadows = scan.shadowedDeclarations.find(otherDeclaration);
                shadows != scan.shadowedDeclarations.end())
                shadowedUseAfterMove = std::ranges::any_of(scan.references, [&](const auto& reference) {
                    return shadows->second.contains(reference.declaration)
                        && reference.token > leaving.token
                        && !scan.UnreachableFrom(leaving.lambda, reference);
                });
            unreachableUseAfterMove = std::ranges::any_of(scan.references, [&](const auto& reference) {
                return reference.declaration == otherDeclaration && reference.token > leaving.token
                    && scan.UnreachableFrom(leaving.lambda, reference);
            });
            const bool reassignedAfterMove = plainRebinds != scan.plainRebinds.end()
                && std::ranges::any_of(plainRebinds->second, [&](const auto& rebind) {
                    if (rebind.token <= leaving.token || rebind.uncertain) return false;
                    return std::ranges::any_of(scan.references, [&](const auto& reference) {
                        return reference.declaration == otherDeclaration && reference.token == rebind.token
                            && !scan.UnreachableFrom(leaving.lambda, reference);
                    });
                });
            if (!usedBeforeMove && !usedAfterMove && !shadowedUseAfterMove
                && !unreachableUseAfterMove && !reassignedAfterMove)
            {
                escapedBeforeMove = true;
                break;
            }
        }
        return escapedBeforeMove;
    };
    for (const auto& leaving : leavingLambdas)
    {
        std::vector<const NamedLambdaLeaveScanner::Reference*> laterUses;
        const std::string location = NamedLambdaLeaveScanner::Location(leaving.lambda);
        if (strandsEarlierClosure(leaving, laterUses))
        {
            namedLambdaMoveBlocked_.insert(location);
            continue;
        }
        const std::string sourceName = getDirectDeclName(leaving.source->declarator()->directDeclarator());
        for (const auto* reference : laterUses)
            namedLambdaInvalidUses_.try_emplace(reference->location, sourceName);
    }
    // The same answer for every literal, kept for a leave only codegen can see.
    for (const auto& [lambda, sources] : scan.captures)
    {
        const std::string location = NamedLambdaLeaveScanner::Location(lambda);
        namedLambdaCandidateBlocked_.erase(location);
        namedLambdaCandidateUses_.erase(location);
        for (auto* source : sources)
        {
            std::vector<const NamedLambdaLeaveScanner::Reference*> laterUses;
            const size_t token = NamedLambdaLeaveScanner::Token(
                const_cast<CFlatParser::LambdaExpressionContext*>(lambda));
            if (strandsEarlierClosure({ lambda, source, token }, laterUses))
            {
                namedLambdaCandidateBlocked_.insert(location);
                continue;
            }
            const std::string sourceName = getDirectDeclName(source->declarator()->directDeclarator());
            for (const auto* reference : laterUses)
                namedLambdaCandidateUses_[location].emplace_back(reference->location, sourceName);
        }
    }
}

// True when the identifier is the callee of a postfix call: `name(...)`.
static bool IsCallCalleeIdentifier(antlr4::tree::ParseTree* identifier)
{
    antlr4::tree::ParseTree* node = identifier;
    while (node->parent != nullptr && node->parent->children.size() == 1) node = node->parent;
    auto* postfix = node->parent != nullptr
        ? AsRuleCtx<CFlatParser::PostfixExpressionContext>(node->parent) : nullptr;
    if (postfix == nullptr || postfix->children.size() < 2 || postfix->children[0] != node) return false;
    auto* open = TreeAs<antlr4::tree::TerminalNode>(postfix->children[1]);
    return open != nullptr && open->getSymbol()->getType() == CFlatParser::LeftParen;
}
// A lambda escapes unless it binds a local whose name in `body` is only ever called. Name
// identity is spelling-based (as the parameter match is): a same-spelled use only adds escapes.
static bool LambdaEscapes(antlr4::tree::ParseTree* lambda, antlr4::tree::ParseTree* body)
{
    auto* binding = LocalLambdaBinding(lambda);
    if (binding == nullptr || binding->declarator() == nullptr
        || binding->declarator()->directDeclarator() == nullptr)
        return true;
    const std::string name = getDirectDeclName(binding->declarator()->directDeclarator());
    std::vector<antlr4::tree::ParseTree*> stack{ body };
    while (!stack.empty())
    {
        antlr4::tree::ParseTree* node = stack.back();
        stack.pop_back();
        if (node == binding) continue;
        if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
        {
            if (terminal->getSymbol()->getType() == CFlatParser::Identifier
                && terminal->getText() == name && !IsCallCalleeIdentifier(terminal))
                return true;
            continue;
        }
        for (antlr4::tree::ParseTree* child : node->children) stack.push_back(child);
    }
    return false;
}
bool LambdaNamesReturnTypeParam(CFlatParser::FunctionDefinitionContext* func,
    const LLVMBackend::DeclTypeAndValue& returnType,
    const std::vector<LLVMBackend::TypeAndValue>& allParams)
{
    if (func == nullptr || func->compoundStatement() == nullptr) return false;
    if (returnType.TypeName.empty() || returnType.Pointer || returnType.ElemPointer) return false;
    std::vector<std::string> names;
    for (const auto& p : allParams)
        if (!p.Pointer && !p.ElemPointer && !p.VariableName.empty()
            && p.TypeName == returnType.TypeName)
            names.push_back(p.VariableName);
    if (names.empty()) return false;
    antlr4::tree::ParseTree* body = func->compoundStatement();
    std::vector<std::pair<antlr4::tree::ParseTree*, bool>> pending{ { body, false } };
    while (!pending.empty())
    {
        auto [node, inLambda] = pending.back();
        pending.pop_back();
        inLambda = inLambda || (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node) != nullptr
            && LambdaEscapes(node, body));
        if (inLambda)
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
                terminal != nullptr && terminal->getSymbol()->getType() == CFlatParser::Identifier
                && std::find(names.begin(), names.end(), terminal->getText()) != names.end())
                return true;
        for (antlr4::tree::ParseTree* child : node->children) pending.push_back({ child, inLambda });
    }
    return false;
}
bool IsDeclScopeNode(antlr4::tree::ParseTree* node)
{
    return AsRuleCtx<CFlatParser::CompoundStatementContext>(node) != nullptr
        || AsRuleCtx<CFlatParser::IterationStatementContext>(node) != nullptr
        || AsRuleCtx<CFlatParser::SelectionStatementContext>(node) != nullptr
        || AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node) != nullptr
        || AsRuleCtx<CFlatParser::LambdaExpressionContext>(node) != nullptr
        || AsRuleCtx<CFlatParser::ParameterDeclarationContext>(node) != nullptr
        || AsRuleCtx<CFlatParser::StructDefinitionContext>(node) != nullptr
        || AsRuleCtx<CFlatParser::ClassDefinitionContext>(node) != nullptr;
}
void CollectFieldNames(antlr4::tree::ParseTree* node, std::unordered_set<std::string>& out)
{
    if (node == nullptr) return;
    if (auto* d = RuleAs<CFlatParser::DirectDeclaratorContext>(node))
        out.insert(getDirectDeclName(d));
    for (auto* child : node->children)
        if (!IsDeclScopeNode(child)) CollectFieldNames(child, out);
}
void CollectVisibleLocals(antlr4::tree::ParseTree* node,
                                 const std::unordered_set<antlr4::tree::ParseTree*>& enclosing,
                                 size_t usePos, std::unordered_set<std::string>& out)
{
    if (node == nullptr) return;
    if (auto* d = RuleAs<CFlatParser::DirectDeclaratorContext>(node))
    {
        bool visible = d->getStart()->getTokenIndex() < usePos;
        for (auto* p = d->parent; visible && p != nullptr; p = p->parent)
            if (IsDeclScopeNode(p) && enclosing.count(p) == 0) visible = false;
        if (visible) out.insert(getDirectDeclName(d));
    }
    if (auto* loop = AsRuleCtx<CFlatParser::IterationStatementContext>(node))
        if (loop->Identifier() != nullptr && enclosing.count(loop) != 0)
            out.insert(loop->Identifier()->getText());
    for (auto* child : node->children)
        CollectVisibleLocals(child, enclosing, usePos, out);
}
bool IsIdentifierText(const std::string& s)
{
    return !s.empty() && (std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')
        && std::all_of(s.begin(), s.end(), [](char ch) {
            return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; });
}
std::string DottedPathHead(const std::string& text)
{
    std::string head;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i)
    {
        if (i < text.size() && text[i] != '.') continue;
        const std::string segment = text.substr(start, i - start);
        if (!IsIdentifierText(segment)) return {};
        if (start == 0) head = segment;
        start = i + 1;
    }
    return head;
}
bool ReturnsOnlyModuleGlobals(CFlatParser::FunctionDefinitionContext* func,
                                     const std::vector<LLVMBackend::TypeAndValue>& allParams,
                                     const IfConstEvaluator& evalIfConst)
{
    if (func == nullptr || func->compoundStatement() == nullptr) return false;
    std::vector<CFlatParser::ExpressionContext*> returns;
    CollectOwnReturnExpressions(func->compoundStatement(), returns, evalIfConst);
    if (returns.empty()) return false;

    antlr4::tree::ParseTree* structNode = nullptr;
    for (antlr4::tree::ParseTree* p = func->parent; p != nullptr; p = p->parent)
    {
        if (auto* s = RuleAs<CFlatParser::StructDefinitionContext>(p))
        {
            if (!s->baseSpecifier().empty()) return false;
            structNode = s;
            break;
        }
        if (auto* c = RuleAs<CFlatParser::ClassDefinitionContext>(p))
        {
            if (!c->baseSpecifier().empty()) return false;
            structNode = c;
            break;
        }
    }
    std::unordered_set<std::string> bound;
    if (structNode != nullptr) CollectFieldNames(structNode, bound);
    for (const auto& p : allParams)
        bound.insert(p.VariableName);
    for (auto* expr : returns)
    {
        const std::string head = DottedPathHead(BareSourceText(expr));
        if (head.empty() || head == "nullptr" || bound.count(head) != 0) return false;
        std::unordered_set<antlr4::tree::ParseTree*> enclosing;
        for (antlr4::tree::ParseTree* p = expr; p != nullptr; p = p->parent)
            enclosing.insert(p);
        std::unordered_set<std::string> locals;
        CollectVisibleLocals(func, enclosing, expr->getStart()->getTokenIndex(), locals);
        if (locals.count(head) != 0) return false;
    }
    return true;
}
std::string DirectReturnIdentifier(CFlatParser::ExpressionContext* expr)
{
    antlr4::tree::ParseTree* node = expr;
    while (node != nullptr)
    {
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
        {
            if (primary->genericIdentifier() != nullptr && node->children.size() == 1
                && primary->genericIdentifier()->genericTypeParameters() == nullptr)
                return primary->genericIdentifier()->Identifier()->getText();
            if (primary->expression() != nullptr)
            {
                node = primary->expression();
                continue;
            }
            return {};
        }
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
            cast != nullptr && cast->castExpression() != nullptr)
        {
            node = cast->castExpression();
            continue;
        }
        if (node->children.size() != 1) return {};
        node = node->children[0];
    }
    return {};
}
int ReturnedPointerParameterIndex(
    CFlatParser::FunctionDefinitionContext* func,
    CFlatParser::ExpressionContext* expr,
    const std::vector<LLVMBackend::TypeAndValue>& allParams)
{
    if (func == nullptr || expr == nullptr) return -1;
    const std::string name = DirectReturnIdentifier(expr);
    if (name.empty()) return -1;
    std::unordered_set<antlr4::tree::ParseTree*> enclosing;
    for (antlr4::tree::ParseTree* p = expr; p != nullptr; p = p->parent)
        enclosing.insert(p);
    std::unordered_set<std::string> locals;
    CollectVisibleLocals(func, enclosing, expr->getStart()->getTokenIndex(), locals);
    if (locals.count(name) != 0) return -1;
    for (size_t i = 0; i < allParams.size(); ++i)
        if (allParams[i].VariableName == name && allParams[i].Pointer
            && !allParams[i].IsMove && !allParams[i].IsAlias)
            return static_cast<int>(i);
    return -1;
}
bool ReturnsParameterBorrow(CFlatParser::FunctionDefinitionContext* func,
                                   const std::vector<LLVMBackend::TypeAndValue>& allParams,
                                   const IfConstEvaluator& evalIfConst)
{
    if (func == nullptr || func->compoundStatement() == nullptr) return false;
    std::vector<CFlatParser::ExpressionContext*> returns;
    CollectOwnReturnExpressions(func->compoundStatement(), returns, evalIfConst);
    for (auto* expr : returns)
        if (ReturnedPointerParameterIndex(func, expr, allParams) >= 0) return true;
    return false;
}
// A `new` expression reached through single-child rules only (the whole returned value).
static bool IsDirectNewExpression(antlr4::tree::ParseTree* node)
{
    while (node != nullptr)
    {
        if (RuleAs<CFlatParser::NewExpressionContext>(node) != nullptr) return true;
        if (node->children.size() != 1) return false;
        node = node->children[0];
    }
    return false;
}
// Identifier tokens spelled `name` under node. A member access (`name->f`, `name.f`) reads the
// pointee and cannot rebind the local, so it is not counted.
static size_t CountIdentifierTokens(antlr4::tree::ParseTree* node, const std::string& name)
{
    if (node == nullptr) return 0;
    if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
    {
        if (terminal->getSymbol()->getType() != CFlatParser::Identifier
            || terminal->getText() != name) return 0;
        antlr4::tree::ParseTree* at = terminal;
        while (at->parent != nullptr && at->parent->children.size() == 1) at = at->parent;
        if (at->parent != nullptr)
        {
            const auto& siblings = at->parent->children;
            const auto next = std::find(siblings.begin(), siblings.end(), at) + 1;
            if (next != siblings.end())
                if (auto* op = TreeAs<antlr4::tree::TerminalNode>(*next))
                    if (op->getText() == "->" || op->getText() == ".") return 0;
        }
        return 1;
    }
    size_t count = 0;
    for (auto* child : node->children) count += CountIdentifierTokens(child, name);
    return count;
}
// Every declarator (with its initializer) that declares a local `name` under node.
static void CollectLocalInitDeclarators(antlr4::tree::ParseTree* node, const std::string& name,
    std::vector<CFlatParser::InitDeclaratorContext*>& out)
{
    if (node == nullptr) return;
    if (auto* init = RuleAs<CFlatParser::InitDeclaratorContext>(node))
    {
        auto* declarator = init->declarator();
        if (declarator != nullptr && declarator->directDeclarator() != nullptr
            && getDirectDeclName(declarator->directDeclarator()) == name)
            out.push_back(init);
    }
    for (auto* child : node->children) CollectLocalInitDeclarators(child, name, out);
}
// A `nullptr` return owns and borrows nothing.
static bool IsNullReturn(antlr4::tree::ParseTree* node)
{
    while (node != nullptr)
    {
        if (auto* token = TreeAs<antlr4::tree::TerminalNode>(node))
            return token->getSymbol()->getType() == CFlatParser::NullPtrConstant;
        if (node->children.size() != 1) return false;
        node = node->children[0];
    }
    return false;
}
// The callee name of a direct call `name(...)` used as a whole expression, else empty.
static std::string DirectCallCalleeName(CFlatParser::ExpressionContext* expr)
{
    antlr4::tree::ParseTree* node = expr;
    while (node != nullptr && RuleAs<CFlatParser::PostfixExpressionContext>(node) == nullptr)
    {
        // `(T*)call(...)`: a cast does not change what the call hands back.
        if (RuleAs<CFlatParser::CastExpressionContext>(node) != nullptr && node->children.size() == 4)
            node = node->children[3];
        else if (node->children.size() == 1)
            node = node->children[0];
        else
            break;
    }
    auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
    if (postfix == nullptr || postfix->primaryExpression() == nullptr
        || postfix->children.size() < 3)
        return {};
    auto* generic = postfix->primaryExpression()->genericIdentifier();
    auto* terminal = TreeAs<antlr4::tree::TerminalNode>(postfix->children[1]);
    if (generic == nullptr || generic->Identifier() == nullptr
        || generic->genericTypeParameters() != nullptr || terminal == nullptr
        || terminal->getSymbol()->getType() != CFlatParser::LeftParen)
        return {};
    return generic->Identifier()->getText();
}
// The scope that declares an initializer's local: its compound statement, or the `for` statement
// whose header declares it (that local ends with the loop).
static antlr4::tree::ParseTree* DeclaringBlock(CFlatParser::InitDeclaratorContext* init)
{
    for (antlr4::tree::ParseTree* p = init->parent; p != nullptr; p = p->parent)
        if (RuleAs<CFlatParser::CompoundStatementContext>(p) != nullptr
            || RuleAs<CFlatParser::IterationStatementContext>(p) != nullptr) return p;
    return nullptr;
}
// True when the return's nearest declaring block holds one of decls. A return outside every such
// block resolves to a parameter, field or global of that name, never to the local.
static bool ReturnResolvesToLocal(antlr4::tree::ParseTree* ret,
    const std::vector<CFlatParser::InitDeclaratorContext*>& decls)
{
    for (antlr4::tree::ParseTree* p = ret->parent; p != nullptr; p = p->parent)
        for (auto* init : decls)
            // Declared before the return in source order: a `return d;` above `R* d = ...` is the outer name.
            if (DeclaringBlock(init) == p
                && init->getSourceInterval().a < ret->getSourceInterval().a) return true;
    return false;
}
// Every function definition named `name` anywhere under node (free functions and struct methods).
static void CollectFunctionDefinitionsNamed(antlr4::tree::ParseTree* node, const std::string& name,
    std::vector<CFlatParser::FunctionDefinitionContext*>& out)
{
    if (node == nullptr) return;
    if (auto* def = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
        if (def->directDeclarator() != nullptr && getDirectDeclName(def->directDeclarator()) == name)
            out.push_back(def);
    for (auto* child : node->children) CollectFunctionDefinitionsNamed(child, name, out);
}
using FunctionDefinitionsByName = std::unordered_map<std::string, std::vector<CFlatParser::FunctionDefinitionContext*>>;
// What ReturnsInferredOwned reads of one body: whether every return that is not a direct call hands
// back owned memory, and the callees of those that are.
struct ReturnOwnershipFacts
{
    bool otherReturnsOwned = false; // false too when the body returns nothing
    std::vector<std::string> callees;
};
struct FunctionDefinitionIndexScope::Index
{
    std::unordered_map<const CFlatParser::FunctionDefinitionContext*, ReturnOwnershipFacts> returnOwnership;
    std::unordered_map<const antlr4::tree::ParseTree*, FunctionDefinitionsByName> roots;
};
static thread_local FunctionDefinitionIndexScope::Index* activeFunctionDefinitionIndex = nullptr;
FunctionDefinitionIndexScope::FunctionDefinitionIndexScope()
{
    if (activeFunctionDefinitionIndex != nullptr) return;
    owned_ = std::make_unique<Index>();
    activeFunctionDefinitionIndex = owned_.get();
}
FunctionDefinitionIndexScope::~FunctionDefinitionIndexScope()
{
    if (owned_ != nullptr) activeFunctionDefinitionIndex = nullptr;
}
// Same pre-order as CollectFunctionDefinitionsNamed, every name at once.
static void IndexFunctionDefinitions(antlr4::tree::ParseTree* node, FunctionDefinitionsByName& out)
{
    if (node == nullptr) return;
    if (auto* def = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
        if (def->directDeclarator() != nullptr)
            out[getDirectDeclName(def->directDeclarator())].push_back(def);
    for (auto* child : node->children) IndexFunctionDefinitions(child, out);
}
static void FindFunctionDefinitionsNamed(antlr4::tree::ParseTree* root, const std::string& name,
    std::vector<CFlatParser::FunctionDefinitionContext*>& out)
{
    if (activeFunctionDefinitionIndex == nullptr)
    {
        CollectFunctionDefinitionsNamed(root, name, out);
        return;
    }
    auto [it, inserted] = activeFunctionDefinitionIndex->roots.try_emplace(root);
    if (inserted) IndexFunctionDefinitions(root, it->second);
    if (auto found = it->second.find(name); found != it->second.end()) out = found->second;
}
static bool BodyMayContain(antlr4::tree::ParseTree* body, std::string_view word);
static ReturnOwnershipFacts ReadReturnOwnership(CFlatParser::FunctionDefinitionContext* func,
                                                const IfConstEvaluator& evalIfConst)
{
    ReturnOwnershipFacts facts;
    std::vector<CFlatParser::ExpressionContext*> returns;
    CollectOwnReturnExpressions(func->compoundStatement(), returns, evalIfConst);
    for (auto* expr : returns)
    {
        if (IsDirectNewExpression(expr) || IsNullReturn(expr)) continue;
        std::string callee = DirectCallCalleeName(expr);
        if (!callee.empty())
        {
            facts.callees.push_back(std::move(callee));
            continue;
        }
        const std::string name = DirectReturnIdentifier(expr);
        std::vector<CFlatParser::InitDeclaratorContext*> decls;
        // A local initialized by `new` needs that keyword in the body: without it no declarator
        // can qualify, so the declarator walk is skipped.
        if (!name.empty() && BodyMayContain(func->compoundStatement(), "new"))
            CollectLocalInitDeclarators(func->compoundStatement(), name, decls);
        // The return must name a local declared in an enclosing block; a parameter, field or
        // global with the same name is never owned.
        const bool allNew = !decls.empty() && std::all_of(decls.begin(), decls.end(), [](auto* init) {
            return init->initializer() != nullptr && init->initializer()->assignmentExpression() != nullptr
                && IsDirectNewExpression(init->initializer()->assignmentExpression()); });
        if (!allNew || !ReturnResolvesToLocal(expr, decls)) return facts;
        size_t returnsNamed = 0;
        for (auto* other : returns)
            if (DirectReturnIdentifier(other) == name) ++returnsNamed;
        if (CountIdentifierTokens(func->compoundStatement(), name) != decls.size() + returnsNamed)
            return facts;
    }
    facts.otherReturnsOwned = !returns.empty();
    return facts;
}
void FunctionDefinitionIndexScope::NoteReturnOwnership(CFlatParser::FunctionDefinitionContext* func,
                                                    const IfConstEvaluator& evalIfConst)
{
    if (activeFunctionDefinitionIndex != nullptr)
        activeFunctionDefinitionIndex->returnOwnership.emplace(func, ReadReturnOwnership(func, evalIfConst));
}
// Inferred ownership of a plain pointer return: every return hands back a fresh `new`, a local
// declared from a `new` that the return resolves to (inside the declaring block), a direct call to
// a function that is itself inferred owned, or a direct call to an extern C function (through
// casts). Any other return leaves the result a borrow.
static bool ReturnsInferredOwnedImpl(CFlatParser::FunctionDefinitionContext* func,
                                     const IfConstEvaluator& evalIfConst,
                                     const std::function<bool(const std::string&)>& isExternCCallee,
                                     std::vector<CFlatParser::FunctionDefinitionContext*>& visiting)
{
    if (func == nullptr || func->compoundStatement() == nullptr) return false;
    if (std::find(visiting.begin(), visiting.end(), func) != visiting.end()) return false;
    ReturnOwnershipFacts read;
    const ReturnOwnershipFacts* facts = &read;
    if (activeFunctionDefinitionIndex != nullptr)
        if (auto it = activeFunctionDefinitionIndex->returnOwnership.find(func);
            it != activeFunctionDefinitionIndex->returnOwnership.end())
            facts = &it->second;
    if (facts == &read) read = ReadReturnOwnership(func, evalIfConst);
    if (!facts->otherReturnsOwned) return false;
    visiting.push_back(func);
    antlr4::tree::ParseTree* root = func;
    while (root->parent != nullptr) root = root->parent;
    const bool owned = std::ranges::all_of(facts->callees, [&](const std::string& callee)
    {
        std::vector<CFlatParser::FunctionDefinitionContext*> defs;
        FindFunctionDefinitionsNamed(root, callee, defs);
        // No CFlat definition in the tree: an extern C callee (malloc and friends) hands out owned memory.
        if (defs.empty()) return isExternCCallee && isExternCCallee(callee);
        return std::ranges::all_of(defs, [&](auto* def) {
            return ReturnsInferredOwnedImpl(def, evalIfConst, isExternCCallee, visiting); });
    });
    visiting.pop_back();
    return owned;
}
bool FunctionNameIsExternC(const std::unordered_map<std::string, std::vector<LLVMBackend::FunctionSymbol>>& table, const std::string& name)
{
    auto it = table.find(name);
    return it != table.end() && !it->second.empty()
        && std::all_of(it->second.begin(), it->second.end(),
            [](const LLVMBackend::FunctionSymbol& sym) { return sym.External && !sym.IsCxx; });
}
bool ReturnsInferredOwned(CFlatParser::FunctionDefinitionContext* func,
                          const std::vector<LLVMBackend::TypeAndValue>& allParams,
                          const IfConstEvaluator& evalIfConst,
                          const std::function<bool(const std::string&)>& isExternCCallee)
{
    (void)allParams;
    std::vector<CFlatParser::FunctionDefinitionContext*> visiting;
    return ReturnsInferredOwnedImpl(func, evalIfConst, isExternCCallee, visiting);
}
int ReturnsSingleParameterIndex(
    CFlatParser::FunctionDefinitionContext* func,
    const std::vector<LLVMBackend::TypeAndValue>& allParams,
    const IfConstEvaluator& evalIfConst)
{
    if (func == nullptr || func->compoundStatement() == nullptr) return -1;
    std::vector<CFlatParser::ExpressionContext*> returns;
    CollectOwnReturnExpressions(func->compoundStatement(), returns, evalIfConst);
    if (returns.empty()) return -1;
    const int index = ReturnedPointerParameterIndex(func, returns.front(), allParams);
    if (index < 0) return -1;
    for (size_t i = 1; i < returns.size(); ++i)
        if (ReturnedPointerParameterIndex(func, returns[i], allParams) != index)
            return -1;
    return index;
}
void SetPointerBorrowReturnSummaries(
    std::vector<LLVMBackend::FunctionSymbol>& overloads,
    const std::vector<LLVMBackend::TypeAndValue>& allParams,
    bool returnsGlobal, bool returnsParameter, int singleParameterIndex, bool returnsInferredOwned,
    bool returnsFreshOnly)
{
    for (auto& sym : overloads)
        if (sym.ReturnType.Pointer && sym.Parameters.size() == allParams.size()
            && std::equal(allParams.begin(), allParams.end(), sym.Parameters.begin(),
                [](const auto& a, const auto& b) { return a.TypeName == b.TypeName && a.Pointer == b.Pointer; }))
        {
            sym.ReturnsGlobalBorrow = returnsGlobal;
            sym.ReturnsParameterBorrow = returnsParameter;
            sym.ReturnsSingleParameterIndex = singleParameterIndex;
            sym.ReturnsInferredOwned = returnsInferredOwned;
            sym.ReturnsFreshOnly = returnsFreshOnly;
        }
}
bool UniquePointerSourceIsOwned(const LLVMBackend::NamedVariable& source)
{
    return source.IsOwning || source.IsNewAllocated;
}
bool MainListener::IsOwnedUniqueInitializerSource(LLVMBackend* compiler,
        const LLVMBackend::NamedVariable& source, llvm::Value* value, bool additionalOwnedProof)
{
    if (compiler == nullptr) return false;
    if ((compiler->JoinHasProvenBorrowedArm(value) && !source.IsExplicitMove)
        || (!source.IsExplicitMove && compiler->JoinHasUnmovedUniqueAdoptionArm(value))) return false;
    const bool ownedConditionalMove = std::any_of(
        source.ConditionalMoveSources.begin(), source.ConditionalMoveSources.end(),
        [&](const auto& moveSource) {
            if (!moveSource.IsExplicitMove || moveSource.CallerName.empty()
                || moveSource.BorrowedPointer) return false;
            const auto* movedSource = compiler->FindLiveNamedVariable(moveSource.CallerName);
            return movedSource != nullptr
                && (movedSource->IsOwning || movedSource->TypeAndValue.IsUnique
                    || compiler->IsCoreUniqueType(movedSource->TypeAndValue.TypeName)
                    || compiler->IsVariableOwning(moveSource.CallerName));
        });
    return compiler->lastOwningResult || compiler->lastCallReturnsOwned
        || source.IsOwning || source.IsOwningStruct || source.TypeAndValue.IsMove
        || source.IsExplicitMove || compiler->IsOwnedNewTemp(value)
        || compiler->IsOwningPtrTempValue(value) || compiler->IsMovedOutPtrValue(value)
        || compiler->CoalesceArmsOwned(value)
        || ownedConditionalMove || additionalOwnedProof;
}
std::string ArrowNormalizeLockText(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); )
    {
        if (text[i] == '-' && i + 1 < text.size() && text[i + 1] == '>')
        {
            out += '.';
            i += 2;
        }
        else
        {
            out += text[i];
            i++;
        }
    }
    return out;
}
std::string NormalizeLockText(const std::string& text)
{
    std::string out = ArrowNormalizeLockText(text);
    if (out.ends_with(".read"))
        out.resize(out.size() - 5);
    else if (out.ends_with(".write"))
        out.resize(out.size() - 6);
    else if (out.ends_with(".optimistic"))
        out.resize(out.size() - 11);
    return out;
}
bool IsSimpleLockPath(const std::string& text)
{
    if (text.empty()) return false;
    unsigned char first = (unsigned char)text[0];
    if (!(std::isalpha(first) || first == '_')) return false;
    for (char c : text)
    {
        unsigned char u = (unsigned char)c;
        if (!(std::isalnum(u) || c == '_' || c == '.' || c == '[' || c == ']')) return false;
    }
    return true;
}
std::string LockPathForOperandText(const std::string& operandText)
{
    // IsSimpleLockPath over the normalized characters, read in place: a reject copies nothing.
    bool first = true;
    for (size_t i = !operandText.empty() && operandText.front() == '&' ? 1 : 0;
         i < operandText.size(); )
    {
        char c = operandText[i];
        if (c == '-' && i + 1 < operandText.size() && operandText[i + 1] == '>')
        {
            c = '.';
            i += 2;
        }
        else
            ++i;
        const unsigned char u = (unsigned char)c;
        if (first && !(std::isalpha(u) || c == '_')) return std::string();
        first = false;
        if (!(std::isalnum(u) || c == '_' || c == '.' || c == '[' || c == ']')) return std::string();
    }
    if (first) return std::string();
    std::string text = operandText;
    if (!text.empty() && text.front() == '&') text.erase(0, 1);
    text = ArrowNormalizeLockText(text);
    return IsSimpleLockPath(text) ? text : std::string();
}
std::string GuardKeyForPath(const std::string& receiverPath, const std::string& guard)
{
    if (receiverPath.empty() || receiverPath == "this") return guard;
    return receiverPath + "." + guard;
}
std::string LockTextMode(const std::string& text)
{
    // Arrow-normalize first so 'p->rw.read' (and 'rw->read') still detect the mode suffix.
    std::string dotted = ArrowNormalizeLockText(text);
    if (dotted.ends_with(".read"))
        return "read";
    if (dotted.ends_with(".write"))
        return "write";
    if (dotted.ends_with(".optimistic"))
        return "optimistic";
    return "";
}
LockMode LockModeFromSuffix(const std::string& mode)
{
    if (mode == "read")       return LockMode::Shared;
    if (mode == "optimistic") return LockMode::Optimistic;
    return LockMode::Exclusive;
}
const char* CapabilityForLockMode(const std::string& mode)
{
    if (mode == "read")       return "ISharedLockable";
    if (mode == "optimistic") return "IOptimisticLockable";
    return "ILockable";
}
bool SubtreeContainsFunctionReturn(antlr4::tree::ParseTree* node, ReturnScanMemo* memo)
{
    if (node == nullptr || HoldsNoOwnStatement(node)) return false;
    if (memo != nullptr)
    {
        auto it = memo->find(node);
        if (it != memo->end()) return it->second;
    }
    if (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node))
    {
        if (memo != nullptr) (*memo)[node] = false;
        return false;
    }
    if (auto* jump = AsRuleCtx<CFlatParser::JumpStatementContext>(node))
        if (jump->Return() != nullptr)
        {
            if (memo != nullptr) (*memo)[node] = true;
            return true;
        }
    for (auto* child : node->children)
        if (SubtreeContainsFunctionReturn(child, memo))
        {
            if (memo != nullptr) (*memo)[node] = true;
            return true;
        }
    if (memo != nullptr) (*memo)[node] = false;
    return false;
}
bool TryGetKnownIfConstBranch(CFlatParser::SelectionStatementContext* sel,
                                     const IfConstEvaluator& evalIfConst,
                                     antlr4::tree::ParseTree*& liveBranch)
{
    liveBranch = nullptr;
    if (sel == nullptr || !evalIfConst || !sel->If() || !sel->Const()) return false;
    const int taken = evalIfConst(sel->expression());
    if (taken < 0) return false;
    auto inner = sel->statement();
    if (taken == 1 && inner.size() > 0) liveBranch = inner[0];
    else if (taken == 0 && inner.size() > 1) liveBranch = inner[1];
    return true;
}
void CollectUnconditionalMovedNames(antlr4::tree::ParseTree* node, std::unordered_set<std::string>& out,
                                           const IfConstEvaluator& evalIfConst,
                                           ReturnScanMemo* returnScanMemo, bool underExpression)
{
    if (node == nullptr) return;
    if (auto* sel = AsRuleCtx<CFlatParser::SelectionStatementContext>(node))
    {
        antlr4::tree::ParseTree* liveBranch = nullptr;
        if (TryGetKnownIfConstBranch(sel, evalIfConst, liveBranch) && liveBranch != nullptr)
            CollectUnconditionalMovedNames(liveBranch, out, evalIfConst, returnScanMemo, underExpression);
        // A runtime `if`/`switch` (or an undecidable if-const) is conditional - stop descending.
        return;
    }
    // A move reached only through one of these executes conditionally (or in a captured
    // scope), so it cannot make the parameter a sink - stop descending here.
    if (AsRuleCtx<CFlatParser::IterationStatementContext>(node)
        || AsRuleCtx<CFlatParser::LabeledStatementContext>(node)
        || AsRuleCtx<CFlatParser::LambdaExpressionContext>(node))
        return;
    // A ternary `a ? b : c` (or `a ?? b`) makes its branches conditional.
    if (auto* cond = AsRuleCtx<CFlatParser::ConditionalExpressionContext>(node))
        if (cond->children.size() > 1) return;
    if (auto* mv = AsRuleCtx<CFlatParser::MoveExpressionContext>(node))
        if (auto* u = mv->unaryExpression())
            out.insert(BareSourceText(u));
    // Below an expression or declaration a return sits only in a lambda, which the return scan
    // never enters: no child there can return, so the scan is skipped.
    const bool childUnderExpression = underExpression || HoldsNoOwnStatement(node);
    for (auto* child : node->children)
    {
        CollectUnconditionalMovedNames(child, out, evalIfConst, returnScanMemo, childUnderExpression);
        // A statement that can return from the function makes every LATER sibling conditional,
        // so a `move` after an early exit (e.g. `if (b) return; g = move v;`) is not a sink -
        // consuming the caller there would leak on the not-moved path.
        if (!childUnderExpression && SubtreeContainsFunctionReturn(child, returnScanMemo)) break;
    }
}
void CollectPositionalBraceElementNames(CFlatParser::InitializerListContext* list,
                                               std::unordered_set<std::string>& out,
                                               WrappedSourceNames* wrapped)
{
    if (list == nullptr) return;
    for (auto* fi : list->fieldInit())
        if (fi != nullptr && fi->Identifier() == nullptr && fi->assignmentExpression().size() == 1)
            RecordConsumeSourceName(fi->assignmentExpression(0), out, wrapped);
}
bool NameShadowedByEnclosingLocal(antlr4::tree::ParseTree* use, const std::string& name,
        const CFlatParser::LambdaExpressionContext* functionLambda,
        const antlr4::tree::ParseTree* stopAt)
{
    auto* useCtx = TreeAs<antlr4::ParserRuleContext>(use);
    if (useCtx == nullptr || useCtx->getStart() == nullptr || name.empty()) return false;
    const size_t token = (size_t)useCtx->getStart()->getTokenIndex();
    // A token spanning more characters than `name` has bytes cannot spell it: skip its text.
    auto spellsName = [&](antlr4::tree::TerminalNode* id) {
        const antlr4::Token* tok = id->getSymbol();
        if (tok->getStopIndex() >= tok->getStartIndex()
            && tok->getStopIndex() - tok->getStartIndex() + 1 > name.size())
            return false;
        return id->getText() == name;
    };
    auto declares = [&](CFlatParser::InitDeclaratorListContext* list) {
        if (list == nullptr) return false;
        for (auto* child : list->children)
        {
            auto* init = RuleAs<CFlatParser::InitDeclaratorContext>(child);
            if (init == nullptr) continue;
            auto* declarator = init->declarator();
            auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
            auto* id = direct != nullptr ? direct->Identifier() : nullptr;
            if (id != nullptr && spellsName(id)) return true;
        }
        return false;
    };
    for (auto* parent = use->parent; parent != nullptr && parent != stopAt; parent = parent->parent)
    {
        if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(parent))
        {
            if (lambda == functionLambda) break;
            auto* params = lambda->lambdaParamList();
            if (params != nullptr)
                for (auto* param : params->lambdaParam())
                    if (param->Identifier() != nullptr && param->Identifier()->getText() == name)
                        return true;
            continue;
        }
        if (RuleAs<CFlatParser::FunctionDefinitionContext>(parent) != nullptr)
            break;
        if (auto* loop = RuleAs<CFlatParser::IterationStatementContext>(parent))
        {
            if (loop->Identifier() != nullptr && loop->Identifier()->getText() == name)
                return true;
            if (auto* cond = loop->forCondition())
                if (cond->forDeclaration() != nullptr
                    && declares(cond->forDeclaration()->initDeclaratorList()))
                    return true;
            continue;
        }
        auto* block = RuleAs<CFlatParser::CompoundStatementContext>(parent);
        if (block == nullptr || block->blockItemList() == nullptr) continue;
        // Walk the children in place: blockItem() would first copy every later statement too.
        for (auto* child : block->blockItemList()->children)
        {
            auto* item = RuleAs<CFlatParser::BlockItemContext>(child);
            if (item == nullptr) continue;
            if (item->getStart() == nullptr || (size_t)item->getStart()->getTokenIndex() >= token)
                break; // items are in token order
            if (auto* declaration = item->declaration())
                if (declares(declaration->initDeclaratorList()))
                    return true;
            if (auto* destructuring = item->destructuringDeclaration())
                for (auto* entry : destructuring->destructuringEntry())
                    if (entry->Identifier() != nullptr && entry->Identifier()->getText() == name)
                        return true;
        }
    }
    return false;
}
// `return c ? a : b;` hands back the arm taken, so each arm is a returned name, as in
// `if (c) return a; return b;`. Parenthesized and nested `?:` arms are followed; any other node is a leaf.
static void RecordReturnedArmNames(CFlatParser::JumpStatementContext* jump, antlr4::tree::ParseTree* node,
                                   const CFlatParser::LambdaExpressionContext* functionLambda,
                                   std::unordered_set<std::string>& out, WrappedSourceNames* wrapped)
{
    std::vector<antlr4::tree::ParseTree*> arms;
    CollectReturnArmLeaves(node, arms);
    for (auto* arm : arms)
        if (!NameShadowedByEnclosingLocal(jump, BareSourceText(arm), functionLambda))
            RecordConsumeSourceName(arm, out, wrapped);
}
// The `?:` arms of every return under node, for an 'alias' return only: the same returned names
// that `if (c) return a; return b;` gives, so an arm's by-value param is passed by address too.
static void CollectReturnedArmNames(antlr4::tree::ParseTree* node, std::unordered_set<std::string>& out,
                                    WrappedSourceNames* wrapped,
                                    const CFlatParser::LambdaExpressionContext* functionLambda,
                                    const IfConstEvaluator& evalIfConst)
{
    if (node == nullptr || !antlr4::RuleContext::is(*node)) return;
    if (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node)) return;
    if (AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node)) return;
    if (auto* sel = AsRuleCtx<CFlatParser::SelectionStatementContext>(node))
    {
        antlr4::tree::ParseTree* liveBranch = nullptr;
        if (TryGetKnownIfConstBranch(sel, evalIfConst, liveBranch))
        {
            if (liveBranch != nullptr) CollectReturnedArmNames(liveBranch, out, wrapped, functionLambda, evalIfConst);
            return;
        }
    }
    if (auto* jump = AsRuleCtx<CFlatParser::JumpStatementContext>(node))
    {
        if (jump->expression() != nullptr)
            RecordReturnedArmNames(jump, jump->expression(), functionLambda, out, wrapped);
        return;
    }
    for (auto* child : node->children)
        CollectReturnedArmNames(child, out, wrapped, functionLambda, evalIfConst);
}
void CollectConsumedStoreNames(antlr4::tree::ParseTree* node, std::unordered_set<std::string>& out,
                                      WrappedSourceNames* wrapped,
                                      std::unordered_set<std::string>* returned,
                                      WrappedSourceNames* returnedWrapped,
                                      std::unordered_set<std::string>* written,
                                      const CFlatParser::LambdaExpressionContext* functionLambda,
                                      std::unordered_set<std::string>* explicitMoves,
                                      const IfConstEvaluator& evalIfConst)
{
    // Every case below needs an operator, a keyword or an initializer: two tokens at least.
    if (node == nullptr || !antlr4::RuleContext::is(*node) || SpansOneToken(node)) return;
    if (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node)) return;
    if (AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node)) return;
    if (auto* sel = AsRuleCtx<CFlatParser::SelectionStatementContext>(node))
    {
        antlr4::tree::ParseTree* liveBranch = nullptr;
        if (TryGetKnownIfConstBranch(sel, evalIfConst, liveBranch))
        {
            if (liveBranch != nullptr)
                CollectConsumedStoreNames(liveBranch, out, wrapped, returned, returnedWrapped, written,
                                          functionLambda, explicitMoves, evalIfConst);
            return;
        }
    }
    if (auto* asn = AsRuleCtx<CFlatParser::AssignmentExpressionContext>(node))
        if (asn->assignmentOperator() != nullptr && asn->assignmentExpression() != nullptr)
        {
            if (asn->assignmentOperator()->getText() == "=")
                RecordConsumeSourceName(asn->assignmentExpression(), out, wrapped);
            // A store INTO the whole name (`w = v`, `w += k`) drops the value it held, so the body
            // takes that value over exactly as `T t = w; t = v;` does. A shadowing local is not w.
            if (asn->unaryExpression() != nullptr)
            {
                std::string dest = BareSourceText(asn->unaryExpression());
                if (!NameShadowedByEnclosingLocal(asn, dest, functionLambda))
                    (written != nullptr ? *written : out).insert(dest);
            }
        }
    // `return w;` hands the whole value to the caller - the same consume as `T t = w; return t;`.
    // Kept apart when asked: a unique-owning passthrough is an inferred 'alias' return instead.
    if (auto* jump = AsRuleCtx<CFlatParser::JumpStatementContext>(node))
        if (jump->expression() != nullptr
            && !NameShadowedByEnclosingLocal(jump, BareSourceText(jump->expression()), functionLambda))
            RecordConsumeSourceName(jump->expression(), returned != nullptr ? *returned : out,
                                    returned != nullptr ? returnedWrapped : wrapped);
    // `construct_at(slot, value)` is the explicit raw-slot spelling of the same native
    // owning sink as `_data[i] = value`; its second argument must participate in inference.
    if (auto* call = RuleAs<CFlatParser::PostfixExpressionContext>(node))
        // The call shape first: spelling the primary of every postfix node is the costly test.
        if (call->children.size() >= 4 && call->primaryExpression() != nullptr
            && call->argumentExpressionList().size() == 1
            && call->primaryExpression()->getText() == "construct_at")
        {
            auto args = call->argumentExpressionList(0)->argumentNamedExpression();
            if (args.size() == 2 && args[1]->assignmentExpression() != nullptr)
                RecordConsumeSourceName(args[1]->assignmentExpression(), out, wrapped);
        }
    if (auto* init = AsRuleCtx<CFlatParser::InitDeclaratorContext>(node))
    {
        if (auto* iz = init->initializer(); iz != nullptr)
        {
            if (iz->assignmentExpression() != nullptr)
                RecordConsumeSourceName(iz->assignmentExpression(), out, wrapped);
            CollectPositionalBraceElementNames(iz->initializerList(), out, wrapped);
        }
        // `T[N] d { p };` - the brace-ctor alternative hangs the list off the declarator itself.
        CollectPositionalBraceElementNames(init->initializerList(), out, wrapped);
    }
    if (auto* moved = AsRuleCtx<CFlatParser::MoveExpressionContext>(node))
        if (auto* source = moved->unaryExpression())
        {
            std::string name = BareSourceText(source);
            if (!NameShadowedByEnclosingLocal(moved, name, functionLambda))
            {
                out.insert(name);
                if (explicitMoves != nullptr) explicitMoves->insert(name);
            }
        }
    for (auto* child : node->children)
        CollectConsumedStoreNames(child, out, wrapped, returned, returnedWrapped, written,
                                  functionLambda, explicitMoves, evalIfConst);
}
void CollectWholeNameStoreDestinations(antlr4::tree::ParseTree* node,
                                              std::unordered_set<std::string>& out,
                                              bool skipLambdas,
                                              const CFlatParser::LambdaExpressionContext* functionLambda)
{
    // An assignment spans three tokens at least: a terminal or a one-token node holds none.
    if (node == nullptr || !antlr4::RuleContext::is(*node) || SpansOneToken(node)) return;
    if (AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node)) return;
    if (skipLambdas && AsRuleCtx<CFlatParser::LambdaExpressionContext>(node)) return;
    if (auto* asn = AsRuleCtx<CFlatParser::AssignmentExpressionContext>(node))
        if (asn->assignmentOperator() != nullptr && asn->unaryExpression() != nullptr)
        {
            std::string dest = BareSourceText(asn->unaryExpression());
            if (!NameShadowedByEnclosingLocal(asn, dest, functionLambda))
                out.insert(dest);
        }
    for (auto* child : node->children)
        CollectWholeNameStoreDestinations(child, out, skipLambdas, functionLambda);
}
char FirstSourceChar(antlr4::ParserRuleContext* ctx)
{
    if (ctx == nullptr || ctx->getStart() == nullptr) return '\0';
    const std::string first = ctx->getStart()->getText();
    return first.empty() ? '\0' : first[0];
}
void CollectAddressAliasWholeNameStores(
        antlr4::tree::ParseTree* body,
        const std::vector<LLVMBackend::TypeAndValue>& params,
        std::unordered_set<std::string>& writtenNames,
        bool addressMayWrite,
        const CFlatParser::LambdaExpressionContext* functionLambda)
{
    if (std::none_of(params.begin(), params.end(), [](const auto& p) { return !p.VariableName.empty(); }))
        return;
    // Every alias source and every escaping address below begins with a `&` token.
    if (!BodyMayContain(body, "&")) return;
    struct AddressedParam { std::string name; size_t token; };
    std::unordered_map<std::string, AddressedParam> pointerRoots;
    auto collectAddressAliases = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (auto* init = RuleAs<CFlatParser::InitDeclaratorContext>(node))
        {
            auto* direct = init->declarator() != nullptr ? init->declarator()->directDeclarator() : nullptr;
            auto* value = init->initializer() != nullptr ? init->initializer()->assignmentExpression() : nullptr;
            if (direct != nullptr && direct->Identifier() != nullptr && value != nullptr
                && FirstSourceChar(value) == '&')
            {
                const std::string source = value->getText();
                if (source.size() > 1 && source[0] == '&')
                {
                    const std::string target = source.substr(1);
                    for (const auto& p : params)
                        if (p.VariableName == target
                            && !NameShadowedByEnclosingLocal(init, target, functionLambda))
                            pointerRoots[direct->Identifier()->getText()] = {
                                target, (size_t)init->getStart()->getTokenIndex() };
                }
            }
        }
        if (auto* asn = AsRuleCtx<CFlatParser::AssignmentExpressionContext>(node))
        {
            auto* dest = asn->unaryExpression();
            auto* value = asn->assignmentExpression();
            if (dest != nullptr && value != nullptr && FirstSourceChar(value) == '&')
            {
                const std::string source = value->getText();
                if (source.size() > 1 && source[0] == '&')
                {
                    const std::string target = source.substr(1);
                    const std::string alias = BareSourceText(dest);
                    for (const auto& p : params)
                        if (p.VariableName == target && !alias.empty()
                            && !NameShadowedByEnclosingLocal(asn, target, functionLambda))
                            pointerRoots[alias] = {
                                target, (size_t)asn->getStart()->getTokenIndex() };
                }
            }
        }
        for (auto* child : node->children) self(self, child);
    };
    collectAddressAliases(collectAddressAliases, body);
    auto collectDerefWrites = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (auto* asn = AsRuleCtx<CFlatParser::AssignmentExpressionContext>(node))
        {
            auto* dest = asn->unaryExpression();
            if (dest != nullptr && FirstSourceChar(dest) == '*')
            {
                const std::string text = dest->getText();
                if (text.size() > 1 && text[0] == '*')
                    if (auto it = pointerRoots.find(text.substr(1)); it != pointerRoots.end()
                        && (size_t)asn->getStart()->getTokenIndex() > it->second.token)
                        writtenNames.insert(it->second.name);
            }
        }
        for (auto* child : node->children) self(self, child);
    };
    if (!pointerRoots.empty()) collectDerefWrites(collectDerefWrites, body);
    if (!addressMayWrite) return;
    // `&param...` that is the whole source of a local pointer alias is tracked by the alias
    // passes (deref stores above, container mutators in the caller); any other `&param...` use
    // escapes to code this pass cannot see, so it counts as a write.
    auto isSimpleAliasVariable = [](CFlatParser::UnaryExpressionContext* target) {
        if (target == nullptr || target->postfixExpression() == nullptr
            || target->postfixExpression()->children.size() != 1) return false;
        auto* primary = target->postfixExpression()->primaryExpression();
        return primary != nullptr && primary->genericIdentifier() != nullptr
            && primary->genericIdentifier()->Identifier() != nullptr
            && primary->genericIdentifier()->genericTypeParameters() == nullptr;
    };
    auto isAliasSource = [&](CFlatParser::UnaryExpressionContext* unary) {
        const size_t startToken = (size_t)unary->getStart()->getTokenIndex();
        const size_t stopToken = (size_t)unary->getStop()->getTokenIndex();
        for (auto* parent = unary->parent; parent != nullptr; parent = parent->parent)
        {
            if ((size_t)parent->getSourceInterval().a != startToken
                || (size_t)parent->getSourceInterval().b != stopToken) return false;
            if (RuleAs<CFlatParser::InitializerContext>(parent) != nullptr)
            {
                auto* init = RuleAs<CFlatParser::InitDeclaratorContext>(parent->parent);
                auto* direct = init != nullptr && init->declarator() != nullptr
                    ? init->declarator()->directDeclarator() : nullptr;
                if (direct != nullptr && direct->Identifier() != nullptr
                    && direct->assignmentExpression() == nullptr) return true;
            }
            if (auto* asn = RuleAs<CFlatParser::AssignmentExpressionContext>(parent->parent))
                if (asn->assignmentExpression() == parent
                    && isSimpleAliasVariable(asn->unaryExpression())) return true;
        }
        return false;
    };
    auto collectAddressedParams = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (auto* arg = RuleAs<CFlatParser::ArgumentNamedExpressionContext>(node))
        {
            // A tracked alias handed to a callee may be written there.
            std::string text = BareSourceText(arg);
            if (!text.empty() && (text[0] == '*' || text[0] == '&')) text = text.substr(1);
            if (auto it = pointerRoots.find(text); it != pointerRoots.end()
                && (size_t)arg->getStart()->getTokenIndex() > it->second.token)
                writtenNames.insert(it->second.name);
        }
        auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
        if (unary != nullptr && FirstSourceChar(unary) == '&')
        {
            const std::string text = unary->getText();
            if (!text.empty() && text[0] == '&' && !isAliasSource(unary))
            {
                for (const auto& p : params)
                    if (!p.VariableName.empty()
                        && text.size() > p.VariableName.size() + 1
                        && text.compare(1, p.VariableName.size(), p.VariableName) == 0
                        && (text[p.VariableName.size() + 1] == '.'
                            || text[p.VariableName.size() + 1] == '>'
                            || text[p.VariableName.size() + 1] == '[')
                        && !NameShadowedByEnclosingLocal(unary, p.VariableName, functionLambda))
                        writtenNames.insert(p.VariableName);
                    else if (!p.VariableName.empty() && text == "&" + p.VariableName
                        && !NameShadowedByEnclosingLocal(unary, p.VariableName, functionLambda))
                        writtenNames.insert(p.VariableName);
            }
        }
        for (auto* child : node->children) self(self, child);
    };
    collectAddressedParams(collectAddressedParams, body);
}
bool ParamIsOwningSinkEligible(const LLVMBackend::TypeAndValue& p)
{
    if (p.Pointer || p.ElemPointer) return false;
    if (p.IsInterface || p.IsInterfacePointer) return false;
    // A THIN C function pointer (function<...> / __c_fn_ptr, or an encoded cfn$...) owns NOTHING,
    // so it can never be an owning sink. A FAT closure (Lambda<...> / __closure_fat_ptr, or an
    // encoded fatfn$...) is an OWNING VALUE like string - it owns its captured env - so it IS
    // sink-eligible: moved into the slot on insert, freed on teardown. The concrete
    // owns-a-resource gate still runs at the call site on the monomorphized type.
    if (p.IsThinFnPtr() || IsThinMangledClosure(p.TypeName)) return false;
    if (p.IsArrayView || p.IsSimd) return false;
    if (p.ConstArraySize > 0) return false;
    if (p.IsMove || MangledBase(p.TypeName) == "unique"
        || p.IsAlias) return false;
    if (p.IsBorrowOfAliasElement) return false;
    return true;
}
std::string SimpleIdentifierPrimaryName(CFlatParser::PrimaryExpressionContext* primary);
std::string SimpleIdentifierExpressionName(antlr4::tree::ParseTree* expression)
{
    auto* postfix = SolePostfixExpressionShape(expression);
    if (postfix == nullptr || postfix->children.size() != 1) return {};
    return SimpleIdentifierPrimaryName(postfix->primaryExpression());
}
std::string SimpleIdentifierPrimaryName(CFlatParser::PrimaryExpressionContext* primary)
{
    auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
    if (primary == nullptr || primary->children.size() != 1 || generic == nullptr
        || generic->genericTypeParameters() != nullptr || generic->Identifier() == nullptr)
        return {};
    return generic->Identifier()->getText();
}
std::unordered_set<CFlatParser::DirectDeclaratorContext*> ClassifyThisReceiverAliasLocals(
    CFlatParser::FunctionDefinitionContext* func)
{
    constexpr size_t kNoCandidate = static_cast<size_t>(-1);
    struct Candidate
    {
        CFlatParser::DirectDeclaratorContext* Declarator = nullptr;
        bool InitValid = false;
        bool InitReceiver = false;
        size_t InitAlias = kNoCandidate;
        bool WritesValid = true;
        std::vector<size_t> WriteAliases;
    };
    struct ScopeEntry
    {
        std::string Name;
        size_t CandidateIndex = kNoCandidate;
    };
    struct Scan
    {
        std::vector<std::vector<ScopeEntry>> Scopes;
        std::vector<Candidate> Candidates;

        size_t Resolve(const std::string& name, bool& found) const
        {
            for (auto scope = Scopes.rbegin(); scope != Scopes.rend(); ++scope)
                for (auto entry = scope->rbegin(); entry != scope->rend(); ++entry)
                    if (entry->Name == name)
                    {
                        found = true;
                        return entry->CandidateIndex;
                    }
            found = false;
            return kNoCandidate;
        }
        size_t Bind(const std::string& name, CFlatParser::DirectDeclaratorContext* direct)
        {
            if (Scopes.empty()) return kNoCandidate;
            size_t index = kNoCandidate;
            if (direct != nullptr)
            {
                index = Candidates.size();
                Candidates.push_back(Candidate{direct});
            }
            Scopes.back().push_back({name, index});
            return index;
        }
        struct Source
        {
            bool Valid = false;
            bool Receiver = false;
            size_t Alias = kNoCandidate;
        };
        Source ResolveSource(antlr4::tree::ParseTree* expression) const
        {
            const std::string name = SimpleIdentifierExpressionName(expression);
            if (name.empty()) return {};
            bool found = false;
            const size_t local = Resolve(name, found);
            if (found)
                return local == kNoCandidate ? Source{} : Source{true, false, local};
            // `this` is recognized only as a bare identifier after local/parameter lookup.
            return name == "this" ? Source{true, true, kNoCandidate} : Source{};
        }
        void InvalidateTarget(antlr4::tree::ParseTree* target)
        {
            InvalidateName(SimpleIdentifierExpressionName(target));
        }
        void InvalidateName(const std::string& name)
        {
            if (name.empty()) return;
            bool found = false;
            const size_t local = Resolve(name, found);
            if (found && local != kNoCandidate) Candidates[local].WritesValid = false;
        }
        void RecordAssignment(CFlatParser::AssignmentExpressionContext* assignment)
        {
            if (assignment == nullptr || assignment->assignmentOperator() == nullptr) return;
            const std::string name = SimpleIdentifierExpressionName(assignment->unaryExpression());
            if (name.empty()) return;
            bool found = false;
            const size_t local = Resolve(name, found);
            if (!found || local == kNoCandidate) return;
            auto& candidate = Candidates[local];
            if (assignment->assignmentOperator()->getText() != "="
                || assignment->assignmentExpression() == nullptr)
            {
                candidate.WritesValid = false;
                return;
            }
            const Source source = ResolveSource(assignment->assignmentExpression());
            if (!source.Valid)
                candidate.WritesValid = false;
            else if (!source.Receiver)
                candidate.WriteAliases.push_back(source.Alias);
        }
        void BindDeclaration(CFlatParser::InitDeclaratorListContext* list,
            bool automatic)
        {
            if (list == nullptr) return;
            for (auto* init : list->initDeclarator())
            {
                auto* declarator = init->declarator();
                auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
                auto* identifier = LexicalDirectDeclaratorIdentifier(direct);
                if (identifier == nullptr) continue;
                const size_t index = Bind(identifier->getText(), automatic ? direct : nullptr);
                if (index != kNoCandidate)
                {
                    auto& candidate = Candidates[index];
                    auto* initializer = init->initializer();
                    const Source source = initializer != nullptr
                        ? ResolveSource(initializer->assignmentExpression()) : Source{};
                    candidate.InitValid = source.Valid;
                    candidate.InitReceiver = source.Receiver;
                    candidate.InitAlias = source.Alias;
                }
                Visit(init);
            }
        }
        void Visit(antlr4::tree::ParseTree* node)
        {
            if (node == nullptr) return;
            if (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node) != nullptr
                || AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node) != nullptr)
                return;
            if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(node))
            {
                Scopes.emplace_back();
                if (compound->blockItemList() != nullptr)
                    for (auto* item : compound->blockItemList()->blockItem()) Visit(item);
                Scopes.pop_back();
                return;
            }
            if (auto* loop = AsRuleCtx<CFlatParser::IterationStatementContext>(node))
            {
                Scopes.emplace_back();
                if (loop->In() != nullptr && loop->Identifier() != nullptr)
                    Bind(loop->Identifier()->getText(), nullptr);
                for (auto* child : loop->children) Visit(child);
                Scopes.pop_back();
                return;
            }
            if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
            {
                BindDeclaration(declaration->initDeclaratorList(),
                    !HasNonAutomaticStorageClass(declaration->declarationSpecifiers()));
                return;
            }
            if (auto* declaration = RuleAs<CFlatParser::ForDeclarationContext>(node))
            {
                BindDeclaration(declaration->initDeclaratorList(), true);
                return;
            }
            if (auto* destructuring = RuleAs<CFlatParser::DestructuringDeclarationContext>(node))
            {
                for (auto* entry : destructuring->destructuringEntry())
                    if (entry->Identifier() != nullptr) Bind(entry->Identifier()->getText(), nullptr);
                for (auto* child : destructuring->children) Visit(child);
                return;
            }
            if (auto* labeled = AsRuleCtx<CFlatParser::LabeledStatementContext>(node);
                labeled != nullptr && labeled->typeSpecifier() != nullptr
                && labeled->Identifier() != nullptr)
            {
                Scopes.emplace_back();
                Bind(labeled->Identifier()->getText(), nullptr);
                for (auto* child : labeled->children) Visit(child);
                Scopes.pop_back();
                return;
            }
            if (auto* assignment = AsRuleCtx<CFlatParser::AssignmentExpressionContext>(node))
                RecordAssignment(assignment);
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
                unary != nullptr && unary->unaryOperator() != nullptr
                && unary->unaryOperator()->getText() == "&")
                InvalidateTarget(unary->castExpression());
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
                postfix != nullptr && postfix->children.size() == 2
                && (postfix->children.back()->getText() == "++"
                    || postfix->children.back()->getText() == "--"))
                InvalidateName(SimpleIdentifierPrimaryName(postfix->primaryExpression()));
            for (auto* child : node->children) Visit(child);
        }
    } scan;

    // Every alias starts from a bare `this`: a body whose text has none has no candidate.
    if (func == nullptr || func->compoundStatement() == nullptr
        || !BodyMayContain(func->compoundStatement(), "this"))
        return {};
    scan.Scopes.emplace_back();
    auto* params = func->parameterTypeList() != nullptr
        ? func->parameterTypeList()->parameterList() : nullptr;
    if (params != nullptr)
        for (auto* param : params->parameterDeclaration())
        {
            auto* declarator = param->declarator();
            auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
            auto* identifier = LexicalDirectDeclaratorIdentifier(direct);
            if (identifier != nullptr) scan.Bind(identifier->getText(), nullptr);
        }
    scan.Visit(func->compoundStatement());

    std::vector<bool> viable(scan.Candidates.size(), false);
    for (size_t i = 0; i < scan.Candidates.size(); ++i)
    {
        const auto& candidate = scan.Candidates[i];
        viable[i] = candidate.InitValid && candidate.WritesValid
            && (candidate.InitReceiver
                || (candidate.InitAlias != kNoCandidate && viable[candidate.InitAlias]));
    }
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (size_t i = 0; i < scan.Candidates.size(); ++i)
        {
            if (!viable[i]) continue;
            const auto& candidate = scan.Candidates[i];
            const auto invalid = [&](size_t dependency) {
                return dependency >= viable.size() || !viable[dependency];
            };
            if ((candidate.InitAlias != kNoCandidate && invalid(candidate.InitAlias))
                || std::any_of(candidate.WriteAliases.begin(), candidate.WriteAliases.end(), invalid))
            {
                viable[i] = false;
                changed = true;
            }
        }
    }
    std::unordered_set<CFlatParser::DirectDeclaratorContext*> result;
    for (size_t i = 0; i < scan.Candidates.size(); ++i)
        if (viable[i]) result.insert(scan.Candidates[i].Declarator);
    return result;
}
bool NameIsImplicitThisField(antlr4::tree::ParseTree* bodyRoot,
        const std::string& name)
{
    if (bodyRoot == nullptr || name.empty()) return false;
    antlr4::tree::ParseTree* aggregate = nullptr;
    for (auto* parent = bodyRoot; parent != nullptr; parent = parent->parent)
        if (RuleAs<CFlatParser::StructDefinitionContext>(parent) != nullptr
            || RuleAs<CFlatParser::ClassDefinitionContext>(parent) != nullptr)
        {
            aggregate = parent;
            break;
        }
    if (aggregate == nullptr) return false;
    bool found = false;
    auto scan = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        // A declaration spans two tokens at least.
        if (found || node == nullptr || !antlr4::RuleContext::is(*node) || SpansOneToken(node)) return;
        if (node != aggregate
            && (AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node)
                || AsRuleCtx<CFlatParser::StructDefinitionContext>(node)
                || AsRuleCtx<CFlatParser::ClassDefinitionContext>(node))) return;
        if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
            if (auto* list = declaration->initDeclaratorList())
                for (auto* init : list->initDeclarator())
                {
                    auto* declarator = init->declarator();
                    auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
                    if (direct != nullptr && direct->Identifier() != nullptr
                        && direct->Identifier()->getText() == name)
                    {
                        found = true;
                        return;
                    }
                }
        for (auto* child : node->children) self(self, child);
    };
    scan(scan, aggregate);
    return found;
}
bool ViewFieldAliasProvesParam(antlr4::tree::ParseTree* bodyRoot,
        antlr4::tree::ParseTree* use, const std::string& aliasName,
        const LLVMBackend::TypeAndValue& param,
        const CFlatParser::LambdaExpressionContext* functionLambda)
{
    if (bodyRoot == nullptr || use == nullptr || aliasName.empty()
        || aliasName == param.VariableName
        || !NameShadowedByEnclosingLocal(use, aliasName, functionLambda))
        return false;
    const size_t useToken = static_cast<size_t>(use->getSourceInterval().a);
    std::vector<CFlatParser::InitDeclaratorContext*> declarations;
    auto collectDeclarations = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (node != bodyRoot
            && (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node)
                || AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node))) return;
        if (auto* init = AsRuleCtx<CFlatParser::InitDeclaratorContext>(node))
        {
            auto* declarator = init->declarator();
            auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
            if (direct != nullptr && direct->Identifier() != nullptr
                && direct->Identifier()->getText() == aliasName
                && static_cast<size_t>(init->getStart()->getTokenIndex()) < useToken)
                declarations.push_back(init);
        }
        for (auto* child : node->children) self(self, child);
    };
    collectDeclarations(collectDeclarations, bodyRoot);
    if (declarations.size() != 1) return false;
    auto* init = declarations.front();
    auto* declaration = RuleAs<CFlatParser::DeclarationContext>(init->parent);
    for (auto* parent = init->parent; declaration == nullptr && parent != nullptr;
         parent = parent->parent)
        declaration = RuleAs<CFlatParser::DeclarationContext>(parent);
    auto* specs = declaration != nullptr ? declaration->declarationSpecifiers() : nullptr;
    bool pointerType = false;
    if (specs != nullptr)
        for (auto* spec : specs->declarationSpecifier())
            pointerType = pointerType || (spec->typeSpecifier() != nullptr && spec->pointer() != nullptr);
    auto* initializer = init->initializer();
    auto* initialValue = initializer != nullptr ? initializer->assignmentExpression() : nullptr;
    if (!pointerType || SimpleIdentifierExpressionName(initialValue) != param.VariableName
        || NameShadowedByEnclosingLocal(initialValue, param.VariableName, functionLambda))
        return false;

    bool everyStoreAgrees = true;
    auto verifyStores = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (!everyStoreAgrees || node == nullptr) return;
        if (node != bodyRoot
            && (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node)
                || AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node))) return;
        if (auto* assignment = AsRuleCtx<CFlatParser::AssignmentExpressionContext>(node))
        {
            auto* lhs = assignment->unaryExpression();
            if (lhs != nullptr && SimpleIdentifierExpressionName(lhs) == aliasName
                && assignment->assignmentOperator() != nullptr)
            {
                auto* rhs = assignment->assignmentExpression();
                if (assignment->assignmentOperator()->getText() != "="
                    || SimpleIdentifierExpressionName(rhs) != param.VariableName
                    || NameShadowedByEnclosingLocal(rhs, param.VariableName, functionLambda))
                    everyStoreAgrees = false;
            }
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
            if (unary->unaryOperator() != nullptr && unary->unaryOperator()->getText() == "&"
                && SimpleIdentifierExpressionName(unary->castExpression()) == aliasName)
                everyStoreAgrees = false;
        for (auto* child : node->children) self(self, child);
    };
    verifyStores(verifyStores, bodyRoot);
    return everyStoreAgrees;
}
bool MoveIsLocalDeclInitializer(antlr4::tree::ParseTree* move)
{
    // Climb single-child expression wrappers; any other shape is not a bare initializer.
    antlr4::tree::ParseTree* node = move != nullptr ? move->parent : nullptr;
    while (node != nullptr && node->children.size() == 1
        && RuleAs<CFlatParser::InitializerContext>(node) == nullptr)
        node = node->parent;
    auto* initializer = RuleAs<CFlatParser::InitializerContext>(node);
    if (initializer == nullptr) return false;
    auto* declarator = RuleAs<CFlatParser::InitDeclaratorContext>(initializer->parent);
    if (declarator == nullptr || declarator->parent == nullptr) return false;
    auto* list = RuleAs<CFlatParser::InitDeclaratorListContext>(declarator->parent);
    if (list == nullptr || list->parent == nullptr) return false;
    if (RuleAs<CFlatParser::DeclarationContext>(list->parent) == nullptr) return false;
    // Local only: a function or lambda body encloses it before any struct or class does.
    for (auto* scope = list->parent; scope != nullptr; scope = scope->parent)
    {
        if (RuleAs<CFlatParser::FunctionDefinitionContext>(scope) != nullptr
            || RuleAs<CFlatParser::LambdaExpressionContext>(scope) != nullptr)
            return true;
        if (RuleAs<CFlatParser::StructDefinitionContext>(scope) != nullptr
            || RuleAs<CFlatParser::ClassDefinitionContext>(scope) != nullptr)
            return false;
    }
    return false;
}
std::string ViewFieldMovePath(CFlatParser::UnaryExpressionContext* source,
        antlr4::tree::ParseTree* bodyRoot,
        const LLVMBackend::TypeAndValue& param,
        const std::vector<LLVMBackend::TypeAndValue>& allParams,
        const CFlatParser::LambdaExpressionContext* functionLambda)
{
    if (source == nullptr || !param.Pointer || param.VariableName.empty()) return {};
    auto* postfix = SolePostfixExpressionShape(source);
    auto* primary = postfix != nullptr ? postfix->primaryExpression() : nullptr;
    auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
    auto* root = generic != nullptr ? generic->Identifier() : nullptr;
    if (primary == nullptr || primary->children.size() != 1 || generic == nullptr
        || generic->genericTypeParameters() != nullptr || root == nullptr)
        return {};
    const std::string rootName = root->getText();
    const bool isImplicitThisParam = param.VariableName == param.TypeName + "__";
    // A bare name spells a path only as an implicit-this field.
    if (postfix->children.size() == 1 && !isImplicitThisParam) return {};
    const bool isImplicitThis = isImplicitThisParam && rootName == "this";
    const bool isParam = rootName == param.VariableName
        && !NameShadowedByEnclosingLocal(primary, param.VariableName, functionLambda);
    const bool isParamAlias = rootName != param.VariableName
        && ViewFieldAliasProvesParam(bodyRoot, primary, rootName, param, functionLambda);
    const bool shadowsExplicitParam = std::any_of(allParams.begin(), allParams.end(),
        [&](const auto& candidate) {
            return candidate.VariableName == rootName
                && candidate.VariableName != candidate.TypeName + "__";
        });
    const bool isImplicitThisField = isImplicitThisParam && rootName != "this"
        && !shadowsExplicitParam
        && !NameShadowedByEnclosingLocal(primary, rootName, functionLambda)
        && NameIsImplicitThisField(bodyRoot, rootName);
    if (!isImplicitThis && !isParam && !isParamAlias && !isImplicitThisField) return {};

    std::string path = isImplicitThisField ? rootName : std::string{};
    bool sawArrow = false;
    for (size_t i = 1; i < postfix->children.size();)
    {
        auto* token = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
        if (token == nullptr) return {};
        const size_t tokenType = token->getSymbol()->getType();
        if (tokenType == CFlatParser::Arrow || tokenType == CFlatParser::Dot)
        {
            if (i + 1 >= postfix->children.size()) return {};
            auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i + 1]);
            if (member == nullptr || (i + 2 < postfix->children.size()
                && RuleAs<CFlatParser::GenericTypeParametersContext>(postfix->children[i + 2]) != nullptr))
                return {};
            if (tokenType == CFlatParser::Arrow)
            {
                if (sawArrow || !path.empty()) return {};
                sawArrow = true;
                path = member->getText();
            }
            else
            {
                if (!sawArrow && !isImplicitThisField) return {};
                path += "." + member->getText();
            }
            i += 2;
            continue;
        }
        if (tokenType == CFlatParser::LeftBracket)
        {
            if ((!sawArrow && !isImplicitThisField) || i + 2 >= postfix->children.size()) return {};
            auto* indexExpression = RuleAs<CFlatParser::ExpressionContext>(postfix->children[i + 1]);
            auto* close = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i + 2]);
            auto* indexPostfix = SolePostfixExpressionShape(indexExpression);
            auto* indexPrimary = indexPostfix != nullptr
                ? indexPostfix->primaryExpression() : nullptr;
            auto* literal = indexPrimary != nullptr ? indexPrimary->Constant() : nullptr;
            if (indexPostfix == nullptr || close == nullptr
                || close->getSymbol()->getType() != CFlatParser::RightBracket)
                return {};
            if (indexPostfix->children.size() == 1 && indexPrimary != nullptr
                && indexPrimary->children.size() == 1 && literal != nullptr)
            {
                const std::string digits = literal->getText();
                uint64_t index = 0;
                const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), index);
                if (parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size())
                    path += "[" + std::to_string(index) + "]";
                else path += "[*]";
            }
            else path += "[*]";
            i += 3;
            continue;
        }
        return {};
    }
    return sawArrow || isImplicitThisField ? path : std::string{};
}
void InferViewFieldMovePaths(antlr4::tree::ParseTree* node,
        antlr4::tree::ParseTree* bodyRoot,
        const LLVMBackend* compiler,
        std::vector<LLVMBackend::TypeAndValue>& allParams,
        const IfConstEvaluator& evalIfConst,
        const CFlatParser::LambdaExpressionContext* functionLambda)
{
    // A selection, a move and a call each span two or more tokens.
    if (node == nullptr || !antlr4::RuleContext::is(*node) || SpansOneToken(node)) return;
    if (auto* selection = AsRuleCtx<CFlatParser::SelectionStatementContext>(node))
    {
        // No branch can name a path: skip deciding an if-const condition, which compiles it.
        if (selection->If() != nullptr && selection->Const() != nullptr
            && !BodyMayMoveViewField(selection, compiler))
            return;
        antlr4::tree::ParseTree* liveBranch = nullptr;
        if (TryGetKnownIfConstBranch(selection, evalIfConst, liveBranch))
        {
            if (liveBranch != nullptr)
                InferViewFieldMovePaths(liveBranch, bodyRoot, compiler, allParams,
                                        evalIfConst, functionLambda);
            return;
        }
    }
    if (node != bodyRoot
        && (AsRuleCtx<CFlatParser::LambdaExpressionContext>(node)
            || AsRuleCtx<CFlatParser::FunctionDefinitionContext>(node)))
        return;
    // A local-declaration move copies a view (no sink), so it names no sink path.
    if (auto* move = AsRuleCtx<CFlatParser::MoveExpressionContext>(node);
        move != nullptr && !MoveIsLocalDeclInitializer(move)
        && !(compiler != nullptr && ViewMoveIsPlainCopy(const_cast<LLVMBackend*>(compiler),
                move, &allParams)))
        for (auto& param : allParams)
        {
            const std::string path = ViewFieldMovePath(
                move->unaryExpression(), bodyRoot, param, allParams, functionLambda);
            if (!path.empty()
                && std::find(param.Rare.get().ViewFieldMovePaths.begin(), param.Rare.get().ViewFieldMovePaths.end(), path)
                    == param.Rare.get().ViewFieldMovePaths.end())
                param.Rare.mut().ViewFieldMovePaths.push_back(path);
        }
    if (compiler != nullptr)
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
            postfix != nullptr && postfix->children.size() == 4)
        {
            auto* primary = postfix->primaryExpression();
            auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
            auto* name = generic != nullptr ? generic->Identifier() : nullptr;
            auto* open = TreeAs<antlr4::tree::TerminalNode>(postfix->children[1]);
            auto* args = RuleAs<CFlatParser::ArgumentExpressionListContext>(postfix->children[2]);
            auto* close = TreeAs<antlr4::tree::TerminalNode>(postfix->children[3]);
            if (primary != nullptr && primary->children.size() == 1 && generic != nullptr
                && generic->genericTypeParameters() == nullptr && name != nullptr
                && open != nullptr && open->getSymbol()->getType() == CFlatParser::LeftParen
                && args != nullptr && !args->argumentNamedExpression().empty()
                && close != nullptr && close->getSymbol()->getType() == CFlatParser::RightParen)
            {
                const std::string calleeName = name->getText();
                const bool shadowsParam = std::any_of(allParams.begin(), allParams.end(),
                    [&](const auto& param) { return param.VariableName == calleeName; });
                // The callee check is first: the shadowing scans below walk the whole body.
                if (!shadowsParam && compiler->HasViewFieldMoveParam(calleeName)
                    && !NameShadowedByEnclosingLocal(primary, calleeName, functionLambda)
                    && !NameIsImplicitThisField(bodyRoot, calleeName)
                    && compiler->GlobalVariableStorage(calleeName) == nullptr)
                {
                    for (auto& callerParam : allParams)
                    {
                        if (!callerParam.Pointer || callerParam.VariableName.empty()) continue;
                        for (size_t argumentIndex = 0;
                             argumentIndex < args->argumentNamedExpression().size(); ++argumentIndex)
                        {
                            auto* argument = args->argumentNamedExpression(argumentIndex);
                            if (argument == nullptr || argument->assignmentExpression() == nullptr)
                                continue;
                            auto* forwarded = argument->assignmentExpression();
                            const std::string argName = SimpleIdentifierExpressionName(forwarded);
                            const bool directParam = argName == callerParam.VariableName
                                && !NameShadowedByEnclosingLocal(forwarded,
                                    callerParam.VariableName, functionLambda);
                            const bool localAlias = argName != callerParam.VariableName
                                && ViewFieldAliasProvesParam(bodyRoot, forwarded, argName,
                                    callerParam, functionLambda);
                            if (!directParam && !localAlias) continue;
                            const std::string namedParameter = argument->Identifier() != nullptr
                                ? argument->Identifier()->getText() : std::string{};
                            const auto calleeParams = compiler->FindCFlatViewFieldMoveParams(
                                calleeName, callerParam.TypeName,
                                args->argumentNamedExpression().size(), argumentIndex,
                                namedParameter);
                            for (const auto* calleeParam : calleeParams)
                                for (const auto& path : calleeParam->Rare.get().ViewFieldMovePaths)
                                    if (std::find(callerParam.Rare.get().ViewFieldMovePaths.begin(),
                                                  callerParam.Rare.get().ViewFieldMovePaths.end(), path)
                                        == callerParam.Rare.get().ViewFieldMovePaths.end())
                                        callerParam.Rare.mut().ViewFieldMovePaths.push_back(path);
                        }
                    }
                }
            }
        }
    for (auto* child : node->children)
        InferViewFieldMovePaths(child, bodyRoot, compiler, allParams, evalIfConst, functionLambda);
}
// False only when the source text of `body` cannot hold a name or keyword spelled `word`.
static bool BodyMayContain(antlr4::tree::ParseTree* body, std::string_view word)
{
    auto* context = TreeAs<antlr4::ParserRuleContext>(body);
    if (context == nullptr || context->start == nullptr || context->stop == nullptr) return true;
    auto* source = dynamic_cast<SourceInputStream*>(context->start->getInputStream());
    return source == nullptr || source != context->stop->getInputStream()
        || source->Contains(context->start->getStartIndex(), context->stop->getStopIndex(), word);
}
bool BodyMayMoveViewField(antlr4::tree::ParseTree* body, const LLVMBackend* compiler)
{
    return BodyMayContain(body, "move")
        || (compiler != nullptr && std::any_of(compiler->viewFieldMoveCallees_.begin(),
                compiler->viewFieldMoveCallees_.end(),
                [&](const std::string& callee) { return BodyMayContain(body, callee); }));
}
void ApplyOwningSinkInferenceToBody(const LLVMBackend* compiler,
                                     antlr4::tree::ParseTree* body,
                                     std::vector<LLVMBackend::TypeAndValue>& allParams,
                                     const IfConstEvaluator& evalIfConst,
                                     const CFlatParser::LambdaExpressionContext* functionLambda,
                                     CFlatParser::ConstructorInitializerListContext* ctorList,
                                     bool returnsAlias)
{
    if (body == nullptr) return;
    if (std::any_of(allParams.begin(), allParams.end(), [](const auto& p) {
            return p.Pointer && !p.VariableName.empty(); }) && BodyMayMoveViewField(body, compiler))
        InferViewFieldMovePaths(body, body, compiler, allParams, evalIfConst, functionLambda);
    // The scans only feed eligible parameters; a body with none (`main()`) skips them - their
    // shadowing checks are quadratic in the statement count of a large function.
    if (std::none_of(allParams.begin(), allParams.end(), [](const auto& p) {
            return !p.VariableName.empty() && ParamIsOwningSinkEligible(p); }))
        return;
    std::unordered_set<std::string> movedNames;
    ReturnScanMemo returnScanMemo;
    if (BodyMayContain(body, "move"))
        CollectUnconditionalMovedNames(body, movedNames, evalIfConst, &returnScanMemo);
    if (ctorList != nullptr && BodyMayContain(ctorList, "move"))
        CollectUnconditionalMovedNames(ctorList, movedNames, evalIfConst, &returnScanMemo);
    std::unordered_set<std::string> consumedNames;
    WrappedSourceNames wrappedConsumed;
    std::unordered_set<std::string> explicitMoves;
    std::unordered_set<std::string> returnedNames;
    WrappedSourceNames wrappedReturned;
    std::unordered_set<std::string> writtenNames;
    CollectConsumedStoreNames(body, consumedNames, &wrappedConsumed, &returnedNames, &wrappedReturned,
                              &writtenNames, functionLambda, &explicitMoves, evalIfConst);
    // An 'alias' return: a store inside a lambda to a COPYABLE param writes the closure's own copy
    // (the t216 accept set), so it is no write of the caller's value. A non-copyable param's
    // lambda store still writes the caller's slot, so it stays a write (r1 double free).
    std::unordered_set<std::string> writtenOutsideLambdas;
    if (returnsAlias)
    {
        CollectReturnedArmNames(body, returnedNames, &wrappedReturned, functionLambda, evalIfConst);
        writtenOutsideLambdas = writtenNames;
        CollectWholeNameStoreDestinations(body, writtenOutsideLambdas, true, functionLambda);
    }
    CollectWholeNameStoreDestinations(body, writtenNames, false, functionLambda);
    if (ctorList != nullptr)
        for (auto* entry : ctorList->constructorInitializer())
        {
            CollectConsumedStoreNames(entry->argumentExpressionList(), consumedNames, &wrappedConsumed,
                &returnedNames, &wrappedReturned, &writtenNames, functionLambda, &explicitMoves, evalIfConst);
            // `field(p)` hands `p` over as the store `field = p` does.
            const auto args = entry->argumentExpressionList()->argumentNamedExpression();
            if (args.size() == 1 && args[0]->assignmentExpression() != nullptr)
                RecordConsumeSourceName(args[0]->assignmentExpression(), consumedNames, &wrappedConsumed);
        }

    CollectAddressAliasWholeNameStores(body, allParams, writtenNames, false, functionLambda);
    for (auto& p : allParams)
    {
        if (p.VariableName.empty() || !ParamIsOwningSinkEligible(p)) continue;
        // An imported C++ class param follows the C++ by-value rule (the caller copy- or
        // move-constructs it), so a write or return in the body never consumes the caller.
        const bool cxxClass = compiler != nullptr
            && (compiler->IsCxxRecord(p.TypeName) || compiler->IsForeignNontrivialCxxClass(p.TypeName));
        // A const imported class param is never moved from (`move p` copies, as clang): no sink.
        if (cxxClass && compiler->IsForeignNontrivialCxxClass(p.TypeName)
            && !compiler->IsCppStructName(p.TypeName) && compiler->IsCxxConstClassObject(p)) continue;
        // A cast-wrapped source counts only when every peeled wrapper names the parameter's own
        // type - a TYPE-CHANGING cast is not a whole-value consume of the parameter.
        bool wrappedConsume = false;
        if (auto it = wrappedConsumed.find(p.VariableName); it != wrappedConsumed.end())
            wrappedConsume = AllWrapperTypesName(compiler, it->second, p.TypeName);
        bool wrappedReturn = false;
        if (auto it = wrappedReturned.find(p.VariableName); it != wrappedReturned.end())
            wrappedReturn = AllWrapperTypesName(compiler, it->second, p.TypeName);
        const bool returnsParam = returnedNames.count(p.VariableName) || wrappedReturn;
        const bool isStringParam = compiler != nullptr
            && compiler->ResolveTypeAlias(p.TypeName) == "string";
        if (movedNames.count(p.VariableName))
        {
            p.IsOwningSink = true;
            // An explicit string move consumes; copy-only string uses stay borrowed.
            if (isStringParam) p.IsConsumeInferredSink = true;
            if (returnsParam)
            {
                p.IsReturnInferredSink = true;
                p.IsWriteInferredSink = true;
                if (isStringParam) p.IsConsumeInferredSink = true;
            }
        }
        else if (consumedNames.count(p.VariableName) || wrappedConsume)
        {
            p.IsOwningSink = true;
            p.IsConsumeInferredSink = !isStringParam
                || explicitMoves.count(p.VariableName) != 0;
            if (returnsParam)
            {
                p.IsReturnInferredSink = true;
                p.IsWriteInferredSink = true;
            }
        }
        else if (cxxClass)
            continue;
        else if ((returnsAlias && compiler != nullptr && compiler->IsCopyableTypeForAnalysis(p.TypeName)
                ? writtenOutsideLambdas : writtenNames).count(p.VariableName))
        {
            // A whole write is structural consume for non-strings; strings copy on entry, so the
            // caller keeps its buffer. Concrete copyability is decided at the call site.
            p.IsOwningSink = true;
            p.IsConsumeInferredSink = true;
            p.IsWriteInferredSink = true;
        }
        else if (returnsParam)
        {
            // Only `return p` consumes it: OwningSinkConsumesConcrete leaves a unique-owning
            // type to the inferred 'alias' return (ClassifyValueStructReturns) as before.
            p.IsOwningSink = true;
            p.IsConsumeInferredSink = true;
            p.IsReturnInferredSink = true;
        }
    }
}
void AdoptInferredParamSinks(LLVMBackend::TypeAndValue& dest,
                                    const std::vector<LLVMBackend::TypeAndValue::FuncPtrParam>& src)
{
    if (dest.Rare.get().FuncPtrParams.size() != src.size()) return;
    for (size_t i = 0; i < src.size(); i++)
    {
        auto& d = dest.Rare.mut().FuncPtrParams[i];
        if (d.AllocAlignValue == 0)
            d.AllocAlignValue = src[i].AllocAlignValue;
        d.IsOwningSink = d.IsOwningSink || src[i].IsOwningSink;
        d.IsConsumeInferredSink = d.IsConsumeInferredSink || src[i].IsConsumeInferredSink;
        d.IsReturnInferredSink = d.IsReturnInferredSink || src[i].IsReturnInferredSink;
        d.IsWriteInferredSink = d.IsWriteInferredSink || src[i].IsWriteInferredSink;
    }
}
void ApplyOwningSinkInference(const LLVMBackend* compiler,
                                     CFlatParser::FunctionDefinitionContext* func,
                                     std::vector<LLVMBackend::TypeAndValue>& allParams,
                                     const IfConstEvaluator& evalIfConst,
                                     bool returnsAlias)
{
    ApplyOwningSinkInferenceToBody(compiler, func->compoundStatement(), allParams, evalIfConst,
                                   nullptr, func->constructorInitializerList(), returnsAlias);
}
std::string RecordReceiverScan(LLVMBackend* compiler, CFlatParser::FunctionDefinitionContext* func,
                                      const std::string& name, const LLVMBackend::DeclTypeAndValue& returnType,
                                      const std::vector<LLVMBackend::TypeAndValue>& allParams, bool varargs,
                                      const IfConstEvaluator& eval)
{
    if (compiler == nullptr || func == nullptr || func->compoundStatement() == nullptr || allParams.empty())
        return {};
    const auto& self = allParams.front();
    if (!self.Pointer || self.VariableName != self.TypeName + "__" || returnType.external) return {};
    const std::string unique = compiler->ComputeMangledName(name, returnType, allParams, varargs);
    auto facts = ReceiverScan(allParams, eval).Run(func->compoundStatement());
    facts.Line = func->getStart()->getLine();
    facts.Column = func->getStart()->getCharPositionInLine();
    compiler->RecordReceiverScanFacts(unique, std::move(facts));
    return unique;
}
static bool CtorTakesSretSlot(llvm::Function* ctorFn)
{
    return ctorFn->arg_size() == 1 && ctorFn->hasParamAttribute(0, llvm::Attribute::StructRet);
}

void MainListener::CallNoArgCtorInto(LLVMBackend* compiler, llvm::Function* ctorFn, llvm::Value* dest,
                       const char* name)
{
    if (CtorTakesSretSlot(ctorFn))
    {
        auto* call = compiler->builder->CreateCall(ctorFn->getFunctionType(), ctorFn, {dest});
        call->addParamAttr(0, ctorFn->getParamAttribute(0, llvm::Attribute::StructRet));
        return;
    }
    auto* value = compiler->builder->CreateCall(ctorFn->getFunctionType(), ctorFn, {}, name);
    compiler->builder->CreateStore(value, dest);
}

llvm::Value* MainListener::CallNoArgCtorValue(LLVMBackend* compiler, llvm::Function* ctorFn, const char* name)
{
    if (!CtorTakesSretSlot(ctorFn))
        return compiler->builder->CreateCall(ctorFn->getFunctionType(), ctorFn, {}, name);
    auto* structTy = ctorFn->getParamStructRetType(0);
    auto* slot = compiler->AllocaAtEntry(structTy, nullptr, name);
    CallNoArgCtorInto(compiler, ctorFn, slot, name);
    return compiler->builder->CreateLoad(structTy, slot);
}

bool SubtreeTakesAddress(antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return false;
    if (auto* unary = dynamic_cast<CFlatParser::UnaryExpressionContext*>(node);
        unary != nullptr && unary->unaryOperator() != nullptr
        && unary->unaryOperator()->getText() == "&")
        return true;
    for (auto* child : node->children)
        if (SubtreeTakesAddress(child)) return true;
    return false;
}

bool FunctionDeclaresReturnType(CFlatParser::FunctionDefinitionContext* func)
{
    auto* specs = func->declarationSpecifiers();
    if (specs == nullptr) return false;
    for (auto* spec : specs->declarationSpecifier())
        if (spec->typeSpecifier() != nullptr) return true;
    return false;
}
std::string DescribeParameterTypes(const LLVMBackend& compiler,
                                   const std::vector<LLVMBackend::TypeAndValue>& params)
{
    std::string text;
    for (const auto& p : params)
    {
        if (!text.empty()) text += ", ";
        const std::string unnamed = compiler.CxxUnnamedEnumDiagnosticName(p.TypeName);
        text += unnamed.empty() ? p.TypeName : unnamed;
        // An array-view param carries Pointer too, but spells as 'T[]', never 'T[]*'.
        if (p.IsArrayView) text += "[]";
        else if (p.Pointer) text += std::string(p.ValuePointerDepth(), '*');
    }
    return text;
}
