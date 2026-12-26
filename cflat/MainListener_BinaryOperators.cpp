#include "MainListener.h"
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicInst.h>
#include "CxxSpelling.h"
#include "LLVMBackend_CInteropShared.h"
#include "MainListener_ExpressionsShared.h"

static bool IsCxxOperatorClassOperand(LLVMBackend* compiler, llvm::Value* value,
                                      const std::string& sourceTypeName)
{
    if (compiler == nullptr) return false;
    if (!sourceTypeName.empty() && compiler->IsCxxRecord(sourceTypeName)) return true;
    auto* type = value != nullptr ? llvm::dyn_cast<llvm::StructType>(value->getType()) : nullptr;
    return type != nullptr && type->hasName() && compiler->IsCxxRecord(type->getName().str());
}

/*
 * Shared operator viability for a class operand (classIdx, type classType) beside a scalar operand
 * (scalarIdx, scalarValue). True only when the candidate is PROVEN unable to take the operands:
 * unrelated class, C++ enum (no int -> enum), int -> floating on a CFlat parameter (2026-10-29
 * ruling), non-null scalar -> pointer, scalar -> C++ class without an implicit converting ctor.
 */
static bool ScalarOperandProvablyUnviable(LLVMBackend* compiler, const LLVMBackend::FunctionSymbol& candidate,
                                          size_t classIdx, size_t scalarIdx, const std::string& classType,
                                          llvm::Value* scalarValue, const std::string& scalarTypeName)
{
    if (candidate.Parameters.size() != 2) return !candidate.Variadic;
    const auto& classParam = candidate.Parameters[classIdx];
    const auto& scalarParam = candidate.Parameters[scalarIdx];
    auto isCxxEnumParam = [&](const std::string& name) {
        return !compiler->CxxEnumPromotedTypeName(name).empty()
            || (candidate.IsCxx && (!compiler->ResolveEnumTypeName(name).empty()
                || compiler->IsScopedEnumTypeName(name)));
    };
    // A CFlat struct param takes the class operand only through a native converting ctor
    // whose parameter is the class (or its base); any other ctor needs two user conversions.
    auto cflatStructTakesNoClass = [&](const std::string& name) {
        if (name.empty() || name == classType || LLVMBackend::IsPrimitiveTypeName(name)
            || compiler->IsCxxRecord(name) || !compiler->IsDataStructure(name))
            return false;
        return !compiler->HasNativeConvertingCtorFrom(name, classType);
    };
    // A by-value C++ class cannot supply a free pointer parameter without an implicit conversion.
    const bool cxxClassCannotTakePointer = classParam.Pointer && !classParam.IsAlias
        && !classParam.IsCxxRef() && !classParam.IsFunctionPointer && !candidate.IsMethod
        && LLVMBackend::IsPrimitiveTypeName(classParam.TypeName)
        && compiler->IsCxxRecord(classType)
        && !compiler->HasImplicitPointerConversionTo(classType,
                                                      SpellTypeForSymbolDump(*compiler, classParam));
    const bool classBlocked = (compiler->IsCxxRecord(classParam.TypeName)
        && classParam.TypeName != classType && !compiler->IsCxxBaseOf(classParam.TypeName, classType))
        // A member's `this` is a pointer, but it still must be the object the class operand becomes.
        || ((!classParam.Pointer || candidate.IsMethod) && cflatStructTakesNoClass(classParam.TypeName))
        || cxxClassCannotTakePointer;
    if (classBlocked || (!classParam.Pointer && isCxxEnumParam(classParam.TypeName))) return true;
    // A C++ `const T&` scalar binds a converted temporary like a by-value T (only its shape is a pointer).
    const bool constScalarReference = scalarParam.IsAlias && scalarParam.CxxConstRef()
        && !scalarParam.IsRvalueRef && !scalarParam.IsCxxRefToPointer && !scalarParam.ElemPointer;
    if (scalarParam.Pointer && !constScalarReference)
    {
        auto* zero = llvm::dyn_cast_or_null<llvm::ConstantInt>(scalarValue);
        return !(zero != nullptr && zero->isZero());
    }
    // An enumerator (or any value) already of the parameter's enum is not an int.
    auto canonical = [&](const std::string& name) {
        const std::string resolved = compiler->ResolveEnumTypeName(name);
        return resolved.empty() ? name : resolved;
    };
    const bool sameEnum = !scalarTypeName.empty()
        && canonical(scalarTypeName) == canonical(scalarParam.TypeName);
    if (isCxxEnumParam(scalarParam.TypeName) && !sameEnum) return true;
    const bool integerScalar = scalarValue != nullptr && scalarValue->getType()->isIntegerTy();
    if (!candidate.IsCxx && integerScalar
        && (scalarParam.TypeName == "double" || scalarParam.TypeName == "float"))
        return true;
    return compiler->IsCxxRecord(scalarParam.TypeName)
        && !compiler->HasCxxImplicitConvertingCtor(scalarParam.TypeName, true);
}

/*
 * DERIVOP: a CFlat by-value base parameter takes a derived C++ class operand (derived-to-base) when the
 * base is unambiguous and its copy is usable; otherwise the operand keeps its own-type lookup.
 */
static bool CflatBaseParamTakesDerived(LLVMBackend* compiler, const LLVMBackend::FunctionSymbol& candidate,
                                       const std::string& derived)
{
    if (candidate.IsCxx || candidate.IsMethod || candidate.Parameters.empty()) return false;
    const auto& param = candidate.Parameters[0];
    if (param.Pointer || param.IsAlias || param.IsRvalueRef || param.ElemPointer
        || !compiler->IsCxxDerivedToBaseValue(LLVMBackend::TypeAndValue{ .TypeName = derived }, param, nullptr)
        || compiler->IsCxxAmbiguousBase(derived, param.TypeName))
        return false;
    if (compiler->IsCxxTriviallyCopyableRecord(param.TypeName))
        return compiler->CxxTrivialCopyCtorRefusal(param.TypeName, false, false)
            == LLVMBackend::CxxCopyCtorFault::None;
    const auto* copy = compiler->FindCxxCopyCtor(param.TypeName);
    return copy != nullptr && !copy->isDeleted;
}

static void MarkCxxBraceBinaryUnsignedness(llvm::Value* value, bool isUnsigned)
{
    auto* binary = llvm::dyn_cast_or_null<llvm::BinaryOperator>(value);
    if (binary == nullptr) return;
    auto* bit = llvm::ConstantInt::get(llvm::Type::getInt1Ty(binary->getContext()), isUnsigned);
    llvm::Metadata* operands[] = { llvm::ConstantAsMetadata::get(bit) };
    binary->setMetadata("cflat.cxx.brace.unsigned", llvm::MDNode::get(binary->getContext(), operands));
}

static bool CxxBraceSignedOperationOverflow(std::string_view op,
                                            const LLVMBackend::TypedValue& left,
                                            const LLVMBackend::TypedValue& right,
                                            bool resultUnsigned,
                                            const llvm::Value* result)
{
    if (left.cxxBraceInvalidConstant || right.cxxBraceInvalidConstant) return true;
    if (resultUnsigned || result == nullptr || !result->getType()->isIntegerTy()) return false;
    auto* lhs = llvm::dyn_cast_or_null<llvm::ConstantInt>(left.value);
    auto* rhs = llvm::dyn_cast_or_null<llvm::ConstantInt>(right.value);
    if (lhs == nullptr || rhs == nullptr) return false;
    const unsigned width = result->getType()->getIntegerBitWidth();
    llvm::APInt lhsValue = left.isUnsigned ? lhs->getValue().zextOrTrunc(width)
                                           : lhs->getValue().sextOrTrunc(width);
    llvm::APInt rhsValue = right.isUnsigned ? rhs->getValue().zextOrTrunc(width)
                                            : rhs->getValue().sextOrTrunc(width);
    bool overflow = false;
    if (op == "+") lhsValue.sadd_ov(rhsValue, overflow);
    else if (op == "-") lhsValue.ssub_ov(rhsValue, overflow);
    else if (op == "*") lhsValue.smul_ov(rhsValue, overflow);
    return overflow;
}

// Call an operator template without non-template overloads rejected for operand cv/category.
template <typename Table>
static llvm::Value* CallOperatorWithoutExcluded(
    Table& functionTable, LLVMBackend* compiler, const std::string& lookupName, const std::string& callee,
    const std::vector<LLVMBackend::NamedVariable>& args, const std::set<std::string>& excludedLinkages)
{
    std::vector<std::string> names{ lookupName };
    if (callee != lookupName) names.push_back(callee);
    std::vector<std::pair<std::string, std::vector<LLVMBackend::FunctionSymbol>>> saved;
    if (!excludedLinkages.empty())
        for (const auto& name : names)
            if (auto table = functionTable.find(name); table != functionTable.end())
            {
                saved.emplace_back(name, table->second);
                std::erase_if(table->second, [&](const LLVMBackend::FunctionSymbol& candidate) {
                    return excludedLinkages.count(candidate.UniqueName) != 0;
                });
            }
    auto restoreTables = [&]() {
        for (auto& [name, original] : saved)
        {
            auto restore = functionTable.find(name);
            if (restore == functionTable.end()) continue;
            auto afterCall = std::move(restore->second);
            restore->second = original;
            for (auto& appended : afterCall)
                if (std::none_of(restore->second.begin(), restore->second.end(),
                    [&](const LLVMBackend::FunctionSymbol& existing) {
                        return existing.UniqueName == appended.UniqueName;
                    }))
                    restore->second.push_back(std::move(appended));
            compiler->RecordFunctionSymbols(name);
        }
    };
    llvm::Value* result = nullptr;
    try
    {
        result = compiler->CreateOverloadedFunctionCall(callee, args, true);
    }
    catch (...)
    {
        restoreTables();
        throw;
    }
    restoreTables();
    return result;
}

std::string MainListener::CxxImportedEnumKey(
        LLVMBackend* compiler, const std::string& name, int pointerDepth, llvm::Value* value)
{
        if (name.empty() || LLVMBackend::IsPrimitiveTypeName(name)
            || pointerDepth > 0 || (value != nullptr && value->getType()->isPointerTy()))
            return {};
        std::string key = compiler->ResolveEnumTypeName(name);
        return compiler->importedEnumTypes_.count(key) != 0 ? key : std::string();
}

bool MainListener::CastTypeNameNamesValue(CFlatParser::CastTypeNameContext* typeName) {
        if (typeName == nullptr || typeName->typeQualifier() != nullptr
            || typeName->abstractDeclarator() != nullptr || typeName->typeSpecifier().size() != 1)
            return false;
        auto* typeSpec = typeName->typeSpecifier()[0];
        auto* compiler = Compiler();
        // `Spec<args>.name`: a value exactly when the member lookup says it is not a type.
        if (auto* memberType = typeSpec->memberTypeSpecifier())
            return !MemberTypeSpecifierNamesType(memberType);
        std::string text;
        if (auto* gid = typeSpec->genericIdentifier(); gid != nullptr && gid->genericTypeParameters() == nullptr)
            text = gid->getText();
        else if (auto* qid = typeSpec->qualifiedGenericIdentifier();
                 qid != nullptr && qid->genericTypeParameters() == nullptr)
            text = qid->getText();
        if (text.empty()
            || activeTypeSubstitutions.count(text) != 0 || activePackSubstitutions.count(text) != 0
            || compiler->IsTypeArgTypeKey(text))
            return false;
        const size_t dot = text.find('.');
        // A visible variable heads a member access (`(s.x)`); a bare name that is also a type
        // stays on the cast path, which reports the ambiguity.
        if (NamesVisibleVariable(compiler, text.substr(0, dot), typeName))
            return dot != std::string::npos || !compiler->IsKnownTypeName(text);
        if (dot == std::string::npos) return false;
        // A dotted global: a namespace constant (`ns.K`) or an enumerator (`E.v`).
        if (compiler->GlobalVariableStorage(text) != nullptr
            || compiler->GlobalVariableStorage(compiler->ResolveQualifiedName(text)) != nullptr)
            return true;
        const std::string owner = text.substr(0, text.rfind('.'));
        if (!compiler->GetEnumBackingType(compiler->ResolveTypeAlias(owner)).empty())
            return !compiler->IsKnownTypeName(text);
        return false;
}

CFlatParser::CastExpressionContext* MainListener::FindValueCastHazard(antlr4::tree::ParseTree* node) {
        // Only the expression levels an and-expression owns down to its casts and unary operands;
        // a parenthesized sub-expression, call or index is its own and-expression.
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node))
        {
            if (cast->castTypeName() != nullptr && cast->castExpression() != nullptr)
            {
                auto* operand = cast->castExpression()->unaryExpression();
                auto* op = operand != nullptr ? operand->unaryOperator() : nullptr;
                if (op != nullptr)
                {
                    const std::string opText = op->getText();
                    if ((opText == "+" || opText == "-" || opText == "*" || opText == "&")
                        && CastTypeNameNamesValue(cast->castTypeName()))
                        return cast;
                }
            }
            if (cast->castExpression() != nullptr) return FindValueCastHazard(cast->castExpression());
            return cast->unaryExpression() != nullptr ? FindValueCastHazard(cast->unaryExpression()) : nullptr;
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
            return unary->unaryOperator() != nullptr && unary->castExpression() != nullptr
                ? FindValueCastHazard(unary->castExpression()) : nullptr;
        if (RuleAs<CFlatParser::EqualityExpressionContext>(node) == nullptr
            && RuleAs<CFlatParser::TypeCheckExpressionContext>(node) == nullptr
            && RuleAs<CFlatParser::RelationalExpressionContext>(node) == nullptr
            && RuleAs<CFlatParser::SpaceshipExpressionContext>(node) == nullptr
            && RuleAs<CFlatParser::ShiftExpressionContext>(node) == nullptr
            && RuleAs<CFlatParser::AdditiveExpressionContext>(node) == nullptr
            && RuleAs<CFlatParser::MultiplicativeExpressionContext>(node) == nullptr
            && RuleAs<CFlatParser::AndExpressionContext>(node) == nullptr)
            return nullptr;
        for (auto* child : node->children)
            if (auto* found = FindValueCastHazard(child)) return found;
        return nullptr;
}

static void CollectValueCastTokens(antlr4::tree::ParseTree* node, CFlatParser::CastExpressionContext* hazard,
                                   std::vector<std::unique_ptr<antlr4::Token>>& out, bool& clean)
{
        if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
        {
            if (TreeAs<antlr4::tree::ErrorNode>(node) != nullptr) { clean = false; return; }
            const bool open = !hazard->children.empty() && hazard->children.front() == node;
            const bool close = hazard->children.size() > 2 && hazard->children[2] == node;
            // The extra parenthesis copies the original one, so every position stays exact.
            if (open) out.push_back(std::make_unique<antlr4::CommonToken>(terminal->getSymbol()));
            out.push_back(std::make_unique<antlr4::CommonToken>(terminal->getSymbol()));
            if (close) out.push_back(std::make_unique<antlr4::CommonToken>(terminal->getSymbol()));
            return;
        }
        for (auto* child : node->children)
            CollectValueCastTokens(child, hazard, out, clean);
}

CFlatParser::AndExpressionContext* MainListener::ReparseValueCast(CFlatParser::AndExpressionContext* ctx,
                                                                  CFlatParser::CastExpressionContext* hazard) {
        const std::string text = ctx->getText();
        if (auto it = valueCastReparses_.find(ctx); it != valueCastReparses_.end()
            && it->second->hazard == hazard && it->second->text == text)
            return it->second->root;
        std::vector<std::unique_ptr<antlr4::Token>> copied;
        bool clean = true;
        CollectValueCastTokens(ctx, hazard, copied, clean);
        if (!clean) return nullptr;
        // The token stream renumbers its tokens from zero; analyses keyed on the token index
        // (last use of a C++ param, shadowing, container aliases) need the original index back.
        std::vector<std::pair<antlr4::CommonToken*, size_t>> originalIndex;
        originalIndex.reserve(copied.size());
        for (auto& token : copied)
            originalIndex.emplace_back(static_cast<antlr4::CommonToken*>(token.get()), token->getTokenIndex());
        auto entry = std::make_unique<ValueCastReparse>();
        entry->source = std::make_unique<antlr4::ListTokenSource>(std::move(copied));
        entry->tokens = std::make_unique<antlr4::CommonTokenStream>(entry->source.get());
        entry->parser = std::make_unique<CFlatParser>(entry->tokens.get());
        MemoizedParserATNSimulator::Install(*entry->parser);
        entry->parser->removeErrorListeners();
        entry->parser->setErrorHandler(std::make_shared<antlr4::BailErrorStrategy>());
        CFlatParser::AndExpressionContext* root = nullptr;
        try { root = entry->parser->andExpression(); NormalizeForInitTree(*entry->parser, root); }
        catch (const antlr4::ParseCancellationException&) { return nullptr; }
        if (root == nullptr || entry->parser->getNumberOfSyntaxErrors() != 0
            || entry->tokens->LA(1) != cflat::kTokenEOF)
            return nullptr;
        for (auto& [token, index] : originalIndex) token->setTokenIndex(index);
        // Upward walks (enclosing statement, function, return) see the original context.
        root->parent = ctx->parent;
        entry->root = root;
        entry->hazard = hazard;
        entry->text = text;
        valueCastReparses_[ctx] = std::move(entry);
        return root;
}

LLVMBackend::TypedValue MainListener::ParseAndExpression(CFlatParser::AndExpressionContext* ctx, ResultUse use) {
        // `(value) op y` read as a cast: evaluate the C reading instead (see ValueCastReparse).
        if (auto* hazard = FindValueCastHazard(ctx))
            if (auto* reparsed = ReparseValueCast(ctx, hazard))
                return ParseAndExpression(reparsed, use);
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        const auto nextCtxs = operatorlevel::Operands(ctx);
        if (nextCtxs.size() == 1)
            return ParseOperatorLevel(nextCtxs[0], use);

        if (nextCtxs.size() > 1)
        {
            auto* compiler = Compiler(ctx);
            compiler->lastCallReturnsOwned = false;
            auto lv = ParseCxxFoldOperand(compiler, [&] {
                return ParseOperatorLevel(nextCtxs[0], ResultUse::Value);
            });
            NormalizeCxxReferenceOperand(ctx, lv);
            RegisterBorrowedStringOperandTemp(compiler, lv.value);
            compiler->RegisterOwnedPtrTemp(lv.value);
            llvm::Value* acc = lv.value;
            LLVMBackend::TypedValue arithRunning = lv;
            std::string accumulatorCxxArithIdentity = CxxScalarOperandIdentity(
                compiler, lv.cxxArithIdentity, lv.sourceTypeName, lv.value);
            if (accumulatorCxxArithIdentity.empty())
                accumulatorCxxArithIdentity = CxxLiteralOperandIdentity(nextCtxs[0]);
            llvm::Value* accumulatorStorage = lv.receiverStorage;
            bool accumulatorIsRvalue = lv.isRvalue;
            llvm::Type* accumulatorRefType = nullptr;
            std::string accumulatorSourceTypeName = lv.sourceTypeName;
            bool unsignedStorage = false;
            for (size_t i = 1; i < nextCtxs.size(); i++)
            {
                compiler->lastCallReturnsOwned = false;
                const bool cxxOperatorArgument = inCxxCallArgument_
                    || (IsCxxOperatorClassOperand(compiler, acc, accumulatorSourceTypeName)
                        && SoleTernaryExpression(nextCtxs[i]) != nullptr);
                auto rv = [&] {
                    CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                    return ParseCxxFoldOperand(compiler, [&] {
                        return ParseOperatorLevel(nextCtxs[i], ResultUse::Value);
                    });
                }();
                NormalizeCxxReferenceOperand(ctx, rv);
                // A bit-field beside a scalar is a promoted int operand (C 6.3.1.1p2, clang).
                if (i == 1 && PromoteBitfieldOperand(compiler, lv, rv.value, rv.sourceTypeName))
                {
                    acc = lv.value;
                    arithRunning = lv;
                    accumulatorCxxArithIdentity = lv.cxxArithIdentity;
                    accumulatorSourceTypeName = lv.sourceTypeName;
                    accumulatorStorage = nullptr;
                    accumulatorIsRvalue = true;
                }
                PromoteBitfieldOperand(compiler, rv, acc, accumulatorSourceTypeName);
                RegisterBorrowedStringOperandTemp(compiler, rv.value);
                compiler->RegisterOwnedPtrTemp(rv.value);
                CxxFoldSretScope foldSret(compiler, i + 1 < nextCtxs.size());
                // A struct operand routes to 'operator&' the way the shift/relational paths do;
                // without it an overloaded receiver reaches the raw integer op and fails the verifier.
                auto* overload = TryBinaryOperatorOverload(acc, "&", rv.value, ctx, lv.elemType,
                                                           rv.pointerDepth, rv.elemPointer,
                                                           accumulatorStorage, rv.receiverStorage,
                                                           true, true, accumulatorIsRvalue, rv.isRvalue,
                                                           accumulatorSourceTypeName,
                                                           rv.sourceTypeName,
                                                           acc == lv.value ? lv.pointerDepth : 0,
                                                           acc == lv.value && lv.elemPointer, {}, {},
                                                           false, {}, {}, false, {}, {},
                                                           rv.cxxPointeeConst,
                                                           acc == lv.value ? lv.cxxArithIdentity.get() : std::string(),
                                                           rv.cxxArithIdentity, rv.isExplicitMove, acc == lv.value && lv.isExplicitMove,
                                                           acc == lv.value && lv.hasSourceType && lv.sourceType.get().IsCxxNullptrT,
                                                           rv.hasSourceType && rv.sourceType.get().IsCxxNullptrT,
                                                           false, acc == lv.value && lv.cxxPointeeConst,
                                                           acc == lv.value ? lv.cxxObjectCv : 0,
                                                           rv.cxxObjectCv, false, false, nullptr,
                                                           nextCtxs[i], rv.bitfieldStorage);
                if (overload == nullptr && acc != nullptr && rv.value != nullptr
                    && (acc->getType()->isStructTy() || rv.value->getType()->isStructTy()))
                    LogErrorContext(ctx, "no overload of 'operator&' matches the given arguments.");
                if (overload != nullptr)
                {
                    LLVMBackend::NamedVariable resultNV;
                    resultNV.Primary = overload;
                    resultNV.TypeAndValue = compiler->lastCallReturnType;
                    DiagnoseVoidResultConsumed(ctx, resultNV, use, "'operator&'");
                    CarryCxxOperatorResult(ctx, overload, i + 1 < nextCtxs.size(), acc,
                                           accumulatorStorage, accumulatorIsRvalue,
                                           accumulatorRefType, accumulatorSourceTypeName);
                    accumulatorCxxArithIdentity.clear();
                    lv.isUnsigned = resultNV.TypeAndValue.IsUnsignedInteger() != -1;
                }
                else
                {
                    const std::string leftIdentity = accumulatorCxxArithIdentity;
                    std::string rightIdentity = CxxScalarOperandIdentity(
                        compiler, rv.cxxArithIdentity, rv.sourceTypeName, rv.value);
                    if (rightIdentity.empty()) rightIdentity = CxxLiteralOperandIdentity(nextCtxs[i]);
                    bool resultUnsigned = BinaryJoinIsUnsigned(
                        lv.isUnsigned, BinaryOperandBits(acc), rv.isUnsigned, BinaryOperandBits(rv.value));
                    const LLVMBackend::TypedValue arithLhs = ArithRunningOperand(arithRunning, acc);
                    acc = compiler->CreateOperation(LLVMBackend::Operation::BitwiseAnd, acc, rv.value,
                                                     lv.isUnsigned, rv.isUnsigned);
                    accumulatorCxxArithIdentity = acc != nullptr
                        ? ScalarArithmeticResultName(compiler, leftIdentity, rightIdentity,
                                                     acc->getType())
                        : std::string();
                    arithRunning = ArithComputedOperand(acc, LLVMBackend::ArithResultNarrowWidth(arithLhs, rv));
                    accumulatorStorage = nullptr;
                    accumulatorIsRvalue = true;
                    accumulatorRefType = nullptr;
                    accumulatorSourceTypeName.clear();
                    unsignedStorage = acc != nullptr && acc->getType()->isIntegerTy()
                        && acc->getType()->getIntegerBitWidth() < 32
                        && (lv.isUnsigned || rv.isUnsigned);
                    lv.isUnsigned = resultUnsigned;
                }
            }
            LLVMBackend::TypedValue result{ acc, lv.isUnsigned };
            result.arithNarrowWidth = ArithRunningOperand(arithRunning, acc).arithNarrowWidth;
            result.isRvalue = accumulatorIsRvalue;
            result.receiverStorage = accumulatorStorage;
            result.cxxRefValueType = accumulatorRefType;
            result.isAlias = accumulatorRefType != nullptr
                && !accumulatorSourceTypeName.empty();
            result.storage = result.isAlias ? accumulatorStorage : nullptr;
            result.sourceTypeName = accumulatorSourceTypeName;
            result.cxxArithIdentity = accumulatorCxxArithIdentity;
            result.isUnsignedStorage = unsignedStorage;
            return result;
        }

        LogErrorContext(ctx, "Bitwise-AND expression has no operands.");
        return {};
    }

void MainListener::LowerInterfaceNullCompare(antlr4::ParserRuleContext* ctx,
                                   LLVMBackend::TypedValue& lv, LLVMBackend::TypedValue& rv) {
        auto* compiler = Compiler(ctx);
        auto* fatTy = compiler->GetFatPtrType();
        auto isFat  = [&](const LLVMBackend::TypedValue& v)
            { return v.value != nullptr && v.value->getType() == fatTy; };
        auto isNull = [&](const LLVMBackend::TypedValue& v)
            { return llvm::isa_and_nonnull<llvm::ConstantPointerNull>(v.value); };

        if (isFat(lv) && isFat(rv))
        {
            lv.value = compiler->builder->CreateExtractValue(lv.value, { 1u }, "iface_data");
            rv.value = compiler->builder->CreateExtractValue(rv.value, { 1u }, "iface_data");
        }
        else if (isFat(lv) && isNull(rv))
            lv.value = compiler->builder->CreateExtractValue(lv.value, { 1u }, "iface_data");
        else if (isFat(rv) && isNull(lv))
            rv.value = compiler->builder->CreateExtractValue(rv.value, { 1u }, "iface_data");
        else if (isFat(lv) != isFat(rv))
        {
            // Interface value vs object pointer: object identity, like fat-vs-fat. A pointer that
            // can never address a CFlat interface object (primitive, C++ class, T**) is refused.
            LLVMBackend::TypedValue& fat = isFat(lv) ? lv : rv;
            const LLVMBackend::TypedValue& other = isFat(lv) ? rv : lv;
            if (other.value == nullptr || !other.value->getType()->isPointerTy()) return;
            const LLVMBackend::TypeAndValue otherType = InferTernaryArmType(other);
            if (otherType.Pointer && !otherType.IsFunctionPointer && !otherType.TypeName.empty())
            {
                const std::string ifaceSpelling = SpellType(*compiler, InferTernaryArmType(fat));
                const std::string otherSpelling = SpellType(*compiler, otherType);
                if (otherType.ValuePointerDepth() >= 2 || otherType.IsInterfacePointer)
                {
                    LogErrorContext(ctx, std::format(
                        "cannot compare interface '{}' with '{}': a multi-level pointer is never "
                        "an interface object; dereference it or cast it to 'void*'",
                        ifaceSpelling, otherSpelling));
                    return;
                }
                if (compiler->IsPrimitiveTypeName(otherType.TypeName) && otherType.TypeName != "void")
                {
                    LogErrorContext(ctx, std::format(
                        "cannot compare interface '{}' with '{}': a primitive pointee is never an "
                        "interface object; cast it to 'void*' to compare addresses",
                        ifaceSpelling, otherSpelling));
                    return;
                }
                if (compiler->IsCxxRecord(otherType.TypeName))
                {
                    LogErrorContext(ctx, std::format(
                        "cannot compare interface '{}' with '{}': a C++ class pointee is never a "
                        "CFlat interface object; cast it to 'void*' to compare addresses",
                        ifaceSpelling, otherSpelling));
                    return;
                }
            }
            fat.value = compiler->builder->CreateExtractValue(fat.value, { 1u }, "iface_data");
        }
    }

// A C++ comparison category value (`std::strong_ordering` and friends), by its spelled type.
static bool IsOrderingCategoryName(const std::string& name) {
        return !StdOrderingCategoryOf(name).empty();
}

// The i8 ordering code of a category value: the one field of its named struct, unwrapped.
static llvm::Value* OrderingCodeOf(llvm::IRBuilderBase& builder, llvm::Value* value) {
        while (value != nullptr && (value->getType()->isStructTy() || value->getType()->isArrayTy()))
        {
            if (auto* st = llvm::dyn_cast<llvm::StructType>(value->getType()))
            {
                if (st->getNumElements() != 1) return nullptr;
            }
            else if (llvm::cast<llvm::ArrayType>(value->getType())->getNumElements() != 1)
                return nullptr;
            value = builder.CreateExtractValue(value, { 0 }, "ordering.code");
        }
        return value != nullptr && value->getType()->isIntegerTy() ? value : nullptr;
}

// The named struct of a category (`%std.weak_ordering`), the shape a C++ return slot uses. A
// record nobody has demanded yet is requested once, lazily, from its spelling.
llvm::StructType* MainListener::OrderingCategoryStruct(LLVMBackend* compiler, const std::string& category) {
        compiler->EnsureCxxRecordProjected(category, false);
        auto found = compiler->dataStructures.find(category);
        if (found == compiler->dataStructures.end() || found->second.StructType == nullptr)
        {
            std::string error;
            if (!compiler->RequestCxxType(category, {}, category, error)) return nullptr;
            found = compiler->dataStructures.find(category);
        }
        return found != compiler->dataStructures.end() ? found->second.StructType : nullptr;
}

// True once the category record is known, demanding it from the imported headers first: no use
// may have projected it yet even though `<compare>` is imported.
static bool OrderingCategoryAvailable(LLVMBackend* compiler, const std::string& category) {
        if (compiler->IsCxxRecord(category)) return true;
        return MainListener::OrderingCategoryStruct(compiler, category) != nullptr
            && compiler->IsCxxRecord(category);
}

// Wraps an i8 ordering code back into the one-field shape of a category value (`{ [1 x i8] }`).
static llvm::Value* WrapOrderingCodeLike(llvm::IRBuilderBase& builder, llvm::Value* code,
                                         llvm::Type* shape) {
        if (shape == code->getType()) return code;
        if (auto* st = llvm::dyn_cast<llvm::StructType>(shape); st != nullptr && st->getNumElements() == 1)
        {
            llvm::Value* element = WrapOrderingCodeLike(builder, code, st->getElementType(0));
            return element != nullptr && element->getType() == st->getElementType(0)
                ? builder.CreateInsertValue(llvm::UndefValue::get(st), element, { 0 }) : nullptr;
        }
        if (auto* at = llvm::dyn_cast<llvm::ArrayType>(shape); at != nullptr && at->getNumElements() == 1)
        {
            llvm::Value* element = WrapOrderingCodeLike(builder, code, at->getElementType());
            return element != nullptr && element->getType() == at->getElementType()
                ? builder.CreateInsertValue(llvm::UndefValue::get(at), element, { 0 }) : nullptr;
        }
        return nullptr;
}

// SPENUM: an unscoped imported C++ enum takes part in `<=>` at its backing type (clang: unsigned-backed
// enums refuse int, signed-backed take int); scoped and non-enum names give "".
static std::string SpaceshipEnumPromotedName(LLVMBackend* compiler, const std::string& name)
{
    if (name.empty() || compiler->IsScopedEnumTypeName(name)) return std::string();
    if (compiler->CxxEnumPromotedTypeName(name).empty()) return std::string();
    const std::string key = compiler->ResolveEnumTypeName(name);
    const std::string backing = compiler->GetEnumBackingType(key.empty() ? name : key);
    if (backing.empty()) return std::string();
    // [conv.prom]: a backing type narrower than int promotes to int.
    LLVMBackend::TypeAndValue backingType;
    backingType.TypeName = backing;
    llvm::Type* backingLlvm = compiler->GetType(backingType, nullptr, false);
    if (backingLlvm != nullptr && backingLlvm->isIntegerTy() && backingLlvm->getIntegerBitWidth() < 32)
        return std::string("int");
    return backing;
}

static bool IsEnumScalarBuiltinOperator(const std::string& op)
{
    return op == "+" || op == "-" || op == "*" || op == "/" || op == "%"
        || op == "&" || op == "|" || op == "^" || op == "<<" || op == ">>"
        || op == "<" || op == "<=" || op == ">" || op == ">="
        || op == "==" || op == "!=" || op == "<=>";
}

static std::string SpaceshipEnumTypeName(LLVMBackend* compiler, const std::string& name,
                                         bool scopedEnumResult = false)
{
    if (name.empty()) return std::string();
    if (!scopedEnumResult && !compiler->IsScopedEnumTypeName(name)
        && compiler->CxxEnumPromotedTypeName(name).empty())
        return std::string();
    const std::string key = compiler->ResolveEnumTypeName(name);
    return key.empty() ? compiler->ResolveTypeAlias(name) : key;
}

static bool SpaceshipUnsignedNarrowEnum(LLVMBackend* compiler, const std::string& name)
{
    if (SpaceshipEnumPromotedName(compiler, name).empty()) return false;
    const std::string key = compiler->ResolveEnumTypeName(name);
    LLVMBackend::TypeAndValue backingType;
    backingType.TypeName = compiler->GetEnumBackingType(key.empty() ? name : key);
    llvm::Type* backingLlvm = compiler->GetType(backingType, nullptr, false);
    return backingLlvm != nullptr && backingLlvm->isIntegerTy()
        && backingLlvm->getIntegerBitWidth() < 32 && backingType.IsUnsignedInteger() != -1;
}

static bool SpaceshipEnumUsesFixedBacking(LLVMBackend* compiler, const std::string& name)
{
    if (SpaceshipEnumPromotedName(compiler, name).empty()) return false;
    const std::string key = compiler->ResolveEnumTypeName(name);
    const std::string resolved = key.empty() ? name : key;
    return compiler->CxxEnumPromotedTypeName(resolved) == compiler->GetEnumBackingType(resolved);
}

// SPENUM2 r2: an enum whose promoted type is unsigned (clang: only then a non-negative constant is exempt).
static bool SpaceshipEnumUnsignedPromoted(LLVMBackend* compiler, const std::string& name)
{
    const std::string promoted = SpaceshipEnumPromotedName(compiler, name);
    if (promoted.empty()) return false;
    LLVMBackend::TypeAndValue promotedType;
    promotedType.TypeName = promoted;
    return promotedType.IsUnsignedInteger() != -1;
}

static bool SpaceshipEnumScalarCompatible(LLVMBackend* compiler,
    const std::string& lhsScalar, const std::string& rhsScalar,
    const std::string& lhsEnum, const std::string& rhsEnum)
{
    auto promoted = [&](const std::string& name, unsigned& width, bool& isUnsigned) {
        LLVMBackend::TypeAndValue type;
        type.TypeName = name;
        llvm::Type* llvmType = compiler->GetType(type, nullptr, false);
        if (llvmType == nullptr || !llvmType->isIntegerTy() || name == "bool") return false;
        width = llvmType->getIntegerBitWidth();
        isUnsigned = type.IsUnsignedInteger() != -1;
        if (width < 32) { width = 32; isUnsigned = false; }
        return true;
    };
    unsigned lhsWidth = 0, rhsWidth = 0;
    bool lhsUnsigned = false, rhsUnsigned = false;
    if (!promoted(lhsScalar, lhsWidth, lhsUnsigned)
        || !promoted(rhsScalar, rhsWidth, rhsUnsigned)) return false;
    if (SpaceshipUnsignedNarrowEnum(compiler, lhsEnum)
        || SpaceshipUnsignedNarrowEnum(compiler, rhsEnum)) return true;
    const bool commonUnsigned = lhsWidth == rhsWidth ? (lhsUnsigned || rhsUnsigned)
        : lhsWidth > rhsWidth ? lhsUnsigned : rhsUnsigned;
    return !(commonUnsigned && (!lhsUnsigned || !rhsUnsigned));
}

static bool SpaceshipFixedEnumConstantOperand(LLVMBackend* compiler,
    const std::string& lhsEnum, const std::string& rhsEnum, llvm::Value* other,
    bool requireNonnegative = true)
{
    const auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(other);
    return constant != nullptr && (!requireNonnegative || !constant->isNegative())
        && ((SpaceshipEnumUsesFixedBacking(compiler, lhsEnum)
                && SpaceshipEnumUnsignedPromoted(compiler, lhsEnum))
            || (SpaceshipEnumUsesFixedBacking(compiler, rhsEnum)
                && SpaceshipEnumUnsignedPromoted(compiler, rhsEnum)));
}

// SPENUM3: holds the scoped-enum conversion gate open for one `<=>` probe conversion.
struct SpaceshipScopedEnumOpen
{
    LLVMBackend* compiler;
    bool on;
    SpaceshipScopedEnumOpen(LLVMBackend* c, bool enable) : compiler(c), on(enable)
    {
        if (on) ++compiler->scopedEnumTargetOpen;
    }
    ~SpaceshipScopedEnumOpen()
    {
        if (on) --compiler->scopedEnumTargetOpen;
    }
};

// SPENUM3: the backing type a scoped enum compares at (sub-int promotes to int); "" for other names.
static std::string ScopedEnumBackingName(LLVMBackend* compiler, const std::string& name)
{
    if (name.empty() || !compiler->IsScopedEnumTypeName(name)) return std::string();
    const std::string key = compiler->ResolveEnumTypeName(name);
    const std::string backing = compiler->GetEnumBackingType(key.empty() ? name : key);
    if (backing.empty()) return std::string();
    LLVMBackend::TypeAndValue backingType;
    backingType.TypeName = backing;
    llvm::Type* backingLlvm = compiler->GetType(backingType, nullptr, false);
    if (backingLlvm != nullptr && backingLlvm->isIntegerTy() && backingLlvm->getIntegerBitWidth() < 32)
        return std::string("int");
    return backing;
}

static llvm::Value* BuildSpaceshipOrdering(LLVMBackend* compiler, llvm::IRBuilderBase& builder,
                                            llvm::LLVMContext& context, llvm::Value* less,
                                            llvm::Value* greater, llvm::Value* unordered,
                                            const std::string& category) {
        auto* i8 = llvm::Type::getInt8Ty(context);
        llvm::Value* code = builder.CreateSelect(
            less, llvm::ConstantInt::getSigned(i8, -1),
            builder.CreateSelect(greater, llvm::ConstantInt::get(i8, 1),
                                 llvm::ConstantInt::get(i8, 0)));
        if (unordered != nullptr)
            code = builder.CreateSelect(unordered, llvm::ConstantInt::getSigned(i8, -127), code);
        if (llvm::StructType* shape = MainListener::OrderingCategoryStruct(compiler, category))
            if (llvm::Value* wrapped = WrapOrderingCodeLike(builder, code, shape))
                code = wrapped;
        return code;
}

/*
 * A compare operand's type for the C++ class-pointer rules. A `?:` / `??` join names its class
 * and depth only on the TypedValue (JoinTernaryClassPointee), so a bare joined pointer takes it.
 */
LLVMBackend::TypeAndValue MainListener::CxxCompareOperandType(const LLVMBackend::TypedValue& value) {
        LLVMBackend::TypeAndValue type = InferTernaryArmType(value);
        if ((type.Pointer && !type.TypeName.empty()) || value.joinClassPointee.empty()
            || value.joinClassPointeeDepth < 1 || !compilerLLVM->IsCxxRecord(value.joinClassPointee))
            return type;
        LLVMBackend::TypeAndValue joined;
        joined.TypeName = value.joinClassPointee;
        joined.Pointer = true;
        joined.PointerDepth = value.joinClassPointeeDepth;
        joined.ElemPointer = value.joinClassPointeeDepth > 1;
        return joined;
    }

// An operand's pointee volatile levels as a CxxVolatileMask (the innermost from IsCxxPointeeVolatile).
static uint32_t OperandVolatileMask(const LLVMBackend::TypedValue& value)
{
    if (!value.hasSourceType) return 0;
    uint32_t mask = value.sourceType.get().CxxVolatileMask;
    const int depth = value.sourceType.get().ValuePointerDepth();
    if (value.sourceType.get().IsCxxPointeeVolatile && depth >= 1) mask |= 1u << (depth - 1);
    return mask;
}

LLVMBackend::TypedValue MainListener::ParseEqualityExpression(CFlatParser::EqualityExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        const auto nextCtxs = operatorlevel::Operands(ctx);
        if (nextCtxs.size() == 1)
        {
            return ParseOperatorLevel(nextCtxs[0], use);
        }
        else if (nextCtxs.size() == 2)
        {
            // Each operand's moved-slot value reads are deferred (CheckMovedValueRead); the operand
            // result decides below which of them is exempt. Receiver and dereference uses never defer.
            auto parseOperand = [&](antlr4::ParserRuleContext* operand,
                                    std::vector<DeferredMovedRead>& deferred) {
                struct RestoreSink
                {
                    std::vector<DeferredMovedRead>*& sink;
                    std::vector<DeferredMovedRead>* saved;
                    ~RestoreSink() { sink = saved; }
                } restore{ deferredMovedReads_, deferredMovedReads_ };
                deferredMovedReads_ = &deferred;
                return ParseOperatorLevel(operand, ResultUse::Value);
            };
            // Clear lastCallReturnsOwned before each operand: a prior operand would leave it set
            // and the next (possibly a named variable) would be mis-registered and double-freed.
            // Each owned-string operand that is a call result is a temporary the comparison only
            // borrows; register it for end-of-statement cleanup (see RegisterBorrowedStringOperandTemp).
            // An owning-POINTER operand (`makePtr() != nullptr`) is the same shape: the comparison
            // yields a bool, so the pointer cannot escape and the temp is freed at the same point.
            Compiler(ctx)->lastCallReturnsOwned = false;
            const bool bondedBefore = Compiler(ctx)->lastCallIsBonded;
            std::vector<DeferredMovedRead> lvMovedReads, rvMovedReads;
            auto lv = parseOperand(nextCtxs[0], lvMovedReads);
            StampFloatLiteralIdentity(lv, nextCtxs[0]);
            NormalizeCxxReferenceOperand(ctx, lv);
            RegisterBorrowedStringOperandTemp(Compiler(ctx), lv.value);
            Compiler(ctx)->RegisterComparedOwner(lv.value);
            Compiler(ctx)->lastCallReturnsOwned = false;
            const bool cxxOperatorArgument = inCxxCallArgument_
                || (IsCxxOperatorClassOperand(Compiler(ctx), lv.value, lv.sourceTypeName)
                    && SoleTernaryExpression(nextCtxs[1]) != nullptr);
            auto rv = [&] {
                CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                return parseOperand(nextCtxs[1], rvMovedReads);
            }();
            // Comparing a closure yields a bool, so an operand's bond does not reach the result.
            auto isClosure = [&](const LLVMBackend::TypedValue& operand) {
                return operand.value != nullptr
                    && operand.value->getType() == Compiler(ctx)->GetClosureFatPtrType();
            };
            if (!bondedBefore && (isClosure(lv) || isClosure(rv)))
            {
                Compiler(ctx)->lastCallIsBonded = false;
                Compiler(ctx)->lastCallBondByAddress = false;
                Compiler(ctx)->lastCallBondedSources.clear();
            }
            NormalizeCxxReferenceOperand(ctx, rv);
            // A bit-field beside a scalar is a promoted int operand (C 6.3.1.1p2, clang).
            PromoteBitfieldOperand(Compiler(ctx), lv, rv.value, rv.sourceTypeName);
            PromoteBitfieldOperand(Compiler(ctx), rv, lv.value, lv.sourceTypeName);
            RegisterBorrowedStringOperandTemp(Compiler(ctx), rv.value);
            Compiler(ctx)->RegisterComparedOwner(rv.value);
            Compiler(ctx)->RegisterTestedReceivers(lv.value);
            Compiler(ctx)->RegisterTestedReceivers(rv.value);
            // UNIQRAW: `mk() != nullptr` compares the unique value with no conversion, so nothing else
            // frees it; a comparison with a raw pointer already takes the pointer's owner.
            if (llvm::isa_and_nonnull<llvm::ConstantPointerNull>(rv.value))
                Compiler(ctx)->RegisterUniqueCallTempForFullExpr(lv.value);
            if (llvm::isa_and_nonnull<llvm::ConstantPointerNull>(lv.value))
                Compiler(ctx)->RegisterUniqueCallTempForFullExpr(rv.value);
            // A moved slot compared with the null constant is exempt only when the operand IS that
            // slot's load (`a[0] == nullptr`, `o.a[0].p == (nullptr)`). A read beneath the operand
            // (`a[0]->next`, a call argument) keeps its check. Decided on the resolved values only.
            const bool lvIsNull = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(lv.value);
            const bool rvIsNull = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(rv.value);
            auto settleMovedReads = [&](const std::vector<DeferredMovedRead>& reads,
                                        const LLVMBackend::TypedValue& operand, bool otherIsNull) {
                // Pointer-to-pointer casts keep the slot's value: compare through them, never through a
                // dereference or a non-pointer cast (those are new values, not the read's value).
                auto stripPointerCasts = [](llvm::Value* v) {
                    while (auto* cast = llvm::dyn_cast_or_null<llvm::BitCastInst>(v))
                    {
                        if (!cast->getSrcTy()->isPointerTy() || !cast->getDestTy()->isPointerTy()) break;
                        v = cast->getOperand(0);
                    }
                    return v;
                };
                llvm::Value* whole = stripPointerCasts(operand.value);
                for (const auto& read : reads)
                {
                    const bool wholeOperand = read.ownSlot && read.value != nullptr && whole != nullptr
                        && whole == stripPointerCasts(read.value);
                    if (!(otherIsNull && wholeOperand))
                        LogMovedUse(read.subject, read.line, read.column, read.pointeeMove);
                }
            };
            settleMovedReads(lvMovedReads, lv, rvIsNull);
            settleMovedReads(rvMovedReads, rv, lvIsNull);
            std::string op = ctx->children[1]->getText();

            // `ordering == 0` / `!= 0`: the category compares its code with 0 (C++ operator==
            // against the literal), before any overload lookup over the imported <compare> types.
            {
                const bool lvOrdering = IsOrderingCategoryName(lv.sourceTypeName);
                const bool rvOrdering = IsOrderingCategoryName(rv.sourceTypeName);
                auto zeroConstant = [](llvm::Value* value) {
                    auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
                    return constant != nullptr && constant->isZero();
                };
                if (((lvOrdering && zeroConstant(rv.value)) || (rvOrdering && zeroConstant(lv.value)))
                    && (op == "==" || op == "!="))
                {
                    llvm::Value* code = OrderingCodeOf(*Compiler(ctx)->builder,
                        lvOrdering ? lv.value : rv.value);
                    if (code != nullptr)
                    {
                        llvm::Value* zero = llvm::ConstantInt::get(code->getType(), 0);
                        return LLVMBackend::TypedValue{ op == "=="
                            ? Compiler(ctx)->builder->CreateICmpEQ(code, zero, "ordering.equal.zero")
                            : Compiler(ctx)->builder->CreateICmpNE(code, zero, "ordering.notequal.zero"),
                            false };
                    }
                }
            }

            // Distinct struct pointees compare only through a cast, like a store (C++: an error).
            RejectPointeeCompare(lv, rv);
            Compiler(ctx)->RejectCxxClassPointerCompare(CxxCompareOperandType(lv),
                                                        CxxCompareOperandType(rv));
            Compiler(ctx)->AdjustCxxClassPointerCompare(CxxCompareOperandType(lv), lv.value,
                                                        CxxCompareOperandType(rv), rv.value);

            // Interface comparisons use the DATA pointer (fat-ptr field 1): a failed `as <Interface>`
            // yields a zeroed fat pointer, while fat-vs-fat compares test object identity.
            // Reduce each fat operand to its data pointer before comparing pointers.
            LowerInterfaceNullCompare(ctx, lv, rv);

            // A core unique value compares null through its validity method, avoiding a struct
            // versus pointer LLVM comparison and keeping the spelling independent of its origin.
            auto coreUniqueType = [](llvm::Value* value) -> std::string {
                auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(
                    value != nullptr ? value->getType() : nullptr);
                if (structTy == nullptr || !structTy->hasName()) return {};
                std::string name = structTy->getName().str();
                return MangledBase(name) == "unique" ? name : std::string();
            };
            // R5: the `unique` keyword's std::unique_ptr<T> compares through get(), as C++ does.
            auto cxxUniquePtrType = [&](llvm::Value* value) -> std::string {
                auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(
                    value != nullptr ? value->getType() : nullptr);
                if (structTy == nullptr || !structTy->hasName()) return {};
                std::string name = structTy->getName().str();
                return Compiler(ctx)->CxxUniquePtrPointee(name).empty() ? std::string() : name;
            };
            auto lowerCxxUniquePtrValue = [&](LLVMBackend::TypedValue& uniqueValue) {
                std::string typeName = cxxUniquePtrType(uniqueValue.value);
                if (typeName.empty()) return;
                LLVMBackend::NamedVariable receiver;
                receiver.Primary = uniqueValue.value;
                receiver.Storage = uniqueValue.receiverStorage;
                receiver.BaseType = uniqueValue.value->getType();
                receiver.TypeAndValue.TypeName = typeName;
                LLVMBackend::TypeAndValue rawType;
                rawType.TypeName = Compiler(ctx)->CxxUniquePtrPointee(typeName);
                rawType.Pointer = true;
                uniqueValue.value = Compiler(ctx)->CreateCoreUniqueRawPointerCall(receiver, rawType);
                auto elemType = rawType;
                elemType.Pointer = false;
                uniqueValue.elemType = Compiler(ctx)->GetType(elemType);
                uniqueValue.pointerDepth = 0;
                uniqueValue.elemPointer = false;
                uniqueValue.receiverStorage = nullptr;
            };
            lowerCxxUniquePtrValue(lv);
            lowerCxxUniquePtrValue(rv);
            auto lowerCoreUniqueNullCompare = [&](LLVMBackend::TypedValue& uniqueValue,
                                                   bool isEqual) -> llvm::Value* {
                std::string typeName = coreUniqueType(uniqueValue.value);
                if (typeName.empty() || !Compiler(ctx)->IsCoreUniqueType(typeName)) return nullptr;
                LLVMBackend::NamedVariable receiver;
                receiver.Primary = uniqueValue.value;
                receiver.Storage = uniqueValue.receiverStorage;
                receiver.BaseType = uniqueValue.value->getType();
                receiver.TypeAndValue.TypeName = typeName;
                auto* valid = Compiler(ctx)->CreateOverloadedFunctionCall("valid", { receiver });
                return isEqual ? Compiler(ctx)->builder->CreateNot(valid, "unique_isnull") : valid;
            };
            if (llvm::isa_and_nonnull<llvm::ConstantPointerNull>(rv.value))
                if (auto* result = lowerCoreUniqueNullCompare(lv, op == "=="))
                    return { result, false };
            if (llvm::isa_and_nonnull<llvm::ConstantPointerNull>(lv.value))
                if (auto* result = lowerCoreUniqueNullCompare(rv, op == "=="))
                    return { result, false };

            auto lowerCoreUniqueValue = [&](LLVMBackend::TypedValue& uniqueValue) {
                std::string typeName = coreUniqueType(uniqueValue.value);
                if (typeName.empty() || !Compiler(ctx)->IsCoreUniqueType(typeName)) return;
                LLVMBackend::NamedVariable receiver;
                receiver.Primary = uniqueValue.value;
                receiver.Storage = uniqueValue.receiverStorage;
                receiver.BaseType = uniqueValue.value->getType();
                receiver.TypeAndValue.TypeName = typeName;
                LLVMBackend::TypeAndValue rawType;
                rawType.TypeName = MangledGenericArgument(*Compiler(ctx), typeName);
                rawType.Pointer = true;
                uniqueValue.value = Compiler(ctx)->CreateCoreUniqueRawPointerCall(receiver, rawType);
                auto elemType = rawType;
                elemType.Pointer = false;
                uniqueValue.elemType = Compiler(ctx)->GetType(elemType);
                uniqueValue.pointerDepth = 0;
                uniqueValue.elemPointer = false;
                uniqueValue.receiverStorage = nullptr;
            };
            lowerCoreUniqueValue(lv);
            lowerCoreUniqueValue(rv);

            overloadOperandSign_ = { true, lv.isUnsigned, rv.isUnsigned };
            overloadOperandDecay_ = { lv.sourceType.get().DecayedPointerDepth(), rv.sourceType.get().DecayedPointerDepth() };
            auto* overload = TryBinaryOperatorOverload(lv, op, rv, ctx, lv.elemType,
                                                       rv.pointerDepth, rv.elemPointer,
                                                       lv.receiverStorage, rv.receiverStorage,
                                                       true, true, lv.isRvalue, rv.isRvalue,
                                                       lv.sourceTypeName, rv.sourceTypeName,
                                                       lv.pointerDepth, lv.elemPointer,
                                                       {}, {}, false, {}, {}, false, {}, {},
                                                       rv.cxxPointeeConst, lv.cxxArithIdentity, rv.cxxArithIdentity, rv.isExplicitMove, lv.isExplicitMove,
                                                       lv.hasSourceType && lv.sourceType.get().IsCxxNullptrT,
                                                       rv.hasSourceType && rv.sourceType.get().IsCxxNullptrT,
                                                       false, lv.cxxPointeeConst,
                                                       lv.cxxObjectCv, rv.cxxObjectCv,
                                                       false, false, nullptr, nullptr, rv.bitfieldStorage,
                                                       nullptr, {}, nullptr, {},
                                                       OperandVolatileMask(lv), OperandVolatileMask(rv));
            if (overload)
            {
                LLVMBackend::NamedVariable resultNV;
                resultNV.Primary = overload;
                resultNV.TypeAndValue = Compiler(ctx)->lastCallReturnType;
                DiagnoseVoidResultConsumed(ctx, resultNV, use, std::format("'operator{}'", op));
            }
            llvm::Value* result = overload ? overload
                                           : Compiler(ctx)->CreateOperation(op, lv, rv, lv.isUnsigned, rv.isUnsigned);
            LLVMBackend::TypedValue typedResult{ result, false };
            if (overload && Compiler(ctx)->lastCallReturnType.IsAlias
                && Compiler(ctx)->IsCxxRecord(Compiler(ctx)->lastCallReturnType.TypeName))
            {
                CarryCxxOperatorResult(ctx, overload, false, typedResult.value,
                    typedResult.receiverStorage, typedResult.isRvalue,
                    typedResult.cxxRefValueType, typedResult.sourceTypeName.mut());
                typedResult.isAlias = true;
                typedResult.storage = typedResult.receiverStorage;
            }
            return typedResult;
        }

        LogErrorContext(ctx, "Equality expression has unexpected operand count.");
        return {};
    }

void MainListener::ResolveGenericFunctionValueOperand(LLVMBackend::NamedVariable& namedVar,
                                                      antlr4::ParserRuleContext* ctx) {
        if (namedVar.Primary == nullptr && namedVar.GenericFunctionValue && !namedVar.CallerName.empty())
        {
            namedVar.Primary = Compiler(ctx)->GetFunctionForFuncPtr(namedVar.CallerName);
            if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(namedVar.Primary);
                fn != nullptr && !namedVar.TypeAndValue.IsFunctionPointer)
                if (const auto* sym = Compiler(ctx)->FindSymbolForFunction(fn))
                    namedVar.TypeAndValue = Compiler(ctx)->FuncPtrSigOfSymbol(*sym);
        }
}

// A borrowing C macro's wrapper call (tagged where emitted): its result references an argument slot.
bool MainListener::IsCMacroPointerWrapperCall(const llvm::Value* value)
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
        return call != nullptr && call->getMetadata("cflat.cmacro.pointer") != nullptr;
}

bool MainListener::ConvertCMacroPointerValue(LLVMBackend::NamedVariable& namedVar, bool keepLvalue)
{
        if (!namedVar.TypeAndValue.Pointer) return false;
        if (!(namedVar.TypeAndValue.IsAlias || namedVar.IsAliasBorrow || namedVar.PointsToAliasBorrow))
            return false;
        llvm::Value* reference = namedVar.Primary != nullptr ? namedVar.Primary : namedVar.Storage;
        if (!IsCMacroPointerWrapperCall(reference)) return false;
        auto* compiler = Compiler();
        if (llvm::cast<llvm::CallBase>(reference)->getMetadata("cflat.cmacro.function") != nullptr)
        {
            namedVar.Primary = reference;
            keepLvalue = false;
        }
        else
            namedVar.Primary = compiler->builder->CreateLoad(
                compiler->GetType(namedVar.TypeAndValue), reference);
        // Cast and access operands stay lvalues, as `p` is: a `T*&` parameter can still bind them.
        namedVar.Storage = keepLvalue ? reference : nullptr;
        // A plain T* rvalue: no alias, no reference shape, so the pointer checks apply to it as usual.
        namedVar.TypeAndValue.IsAlias = false;
        // The macro shape records no pointer depth; a plain T* is one level, so the depth check sees it.
        if (namedVar.TypeAndValue.PointerDepth == 0 && !namedVar.TypeAndValue.ElemPointer)
        {
            if (namedVar.TypeAndValue.IsFunctionPointer)
            {
                // Its star was the slot reference; freeze keeps a `?:` arm a value, not a slot join.
                namedVar.TypeAndValue.Pointer = false;
                namedVar.Primary = compiler->builder->CreateFreeze(namedVar.Primary);
            }
            else namedVar.TypeAndValue.PointerDepth = 1;
        }
        namedVar.TypeAndValue.IsCxxRefToPointer = false;
        namedVar.TypeAndValue.IsRvalueRef = false;
        if (namedVar.TypeAndValue.IsCxxRef()) namedVar.TypeAndValue.DropCxxRef();
        namedVar.IsAliasBorrow = false;
        namedVar.IsAliasReturnBorrow = false;
        namedVar.PointsToAliasBorrow = false;
        return true;
}

LLVMBackend::TypedValue MainListener::TypedValueOfNamedOperand(LLVMBackend::NamedVariable& namedVar,
                                                     antlr4::ParserRuleContext* ctx) {
        // A generic function instantiation named as a VALUE (`wrap<int>`) publishes only its mangled
        // CallerName. Resolve it to the instantiated function, with its signature, the way a plain
        // named function value is, so a `?:` arm sees the function and can compare it with the other.
        // Only this value path resolves it: declarations and assignments keep the CallerName fallback
        // that binds the signature check.
        ResolveGenericFunctionValueOperand(namedVar, ctx);
        MaterializeNullConditionalOwningValue(namedVar, ctx);
        ConvertCMacroPointerValue(namedVar);
        llvm::Value* loaded = LoadNamedVariable(namedVar);
        bool isUnsigned = namedVar.TypeAndValue.IsUnsignedInteger() != -1;
        if (loaded != nullptr && loaded->getType()->isIntegerTy()
            && loaded->getType()->getIntegerBitWidth() >= 32)
        {
            const std::string promoted = Compiler(ctx)->CxxEnumPromotedTypeName(
                namedVar.TypeAndValue.TypeName);
            if (!promoted.empty())
            {
                LLVMBackend::TypeAndValue promotedType;
                promotedType.TypeName = promoted;
                isUnsigned = promotedType.IsUnsignedInteger() != -1;
            }
        }
        llvm::Type* elemType = nullptr;
        if (namedVar.TypeAndValue.Pointer)
        {
            auto elemTV = namedVar.TypeAndValue;
            elemTV.ElemPointer ? (elemTV.ElemPointer = false) : (elemTV.Pointer = false, elemTV.IsInterfacePointer = false);
            elemType = Compiler(ctx)->GetType(elemTV);
        }
        if (!namedVar.TypeAndValue.IsArrayView)
        {
            if (auto* arrayType = llvm::dyn_cast_or_null<llvm::ArrayType>(namedVar.BaseType))
                elemType = arrayType->getElementType();
        }
        LLVMBackend::TypedValue result{ loaded, isUnsigned };
        result.arithNarrowWidth = namedVar.ArithNarrowWidth;
        result.cxxBraceInvalidConstant = namedVar.CxxBraceInvalidConstant;
        result.isAlias = namedVar.TypeAndValue.IsAlias || namedVar.IsAliasBorrow;
        const bool functionReferenceLvalue = Compiler(ctx)->IsCxxFunctionReferenceLvalue(namedVar);
        const bool functionDereference = LeadingUnaryOperator(ctx) == "*"
            && namedVar.TypeAndValue.IsFunctionPointer && !namedVar.TypeAndValue.Pointer
            && !namedVar.TypeAndValue.IsCxxRefToPointer
            && Compiler(ctx)->IsCxxFunctionPointerStorage(namedVar);
        result.isCxxFunctionReferenceValue = namedVar.IsCxxFunctionReferenceValue
            || functionReferenceLvalue || functionDereference
            || Compiler(ctx)->IsCxxDeclaredFunctionDesignator(namedVar)
            || Compiler(ctx)->IsCxxFunctionCallResultArgument(namedVar);
        result.cxxFunctionReferenceStorageIsCode = namedVar.CxxFunctionReferenceStorageIsCode
            || functionReferenceLvalue;
        result.stackCharBufferBorrow = namedVar.StackCharBufferBorrow;
        result.stackCharBufferSource = namedVar.RareFields.get().StackCharBufferSource;
        result.stackCharBufferScopeDepth = namedVar.StackCharBufferScopeDepth;
        // A borrowed view-field read (as `r = p->v` sees it) or a join already carrying one.
        if (namedVar.TypeAndValue.IsArrayView && namedVar.IsBorrowed && !namedVar.FieldName.empty()
            && !namedVar.OwningStructName.empty() && !namedVar.BorrowedOrigin.empty())
            result.viewFieldBorrow = Compiler(ctx)->InternViewFieldBorrow(
                namedVar.OwningStructName, namedVar.FieldName, namedVar.BorrowedOrigin);
        else
            result.viewFieldBorrow = namedVar.JoinViewFieldBorrow;
        result.sourceCallerName = namedVar.CallerName.empty()
            ? namedVar.TypeAndValue.VariableName : namedVar.CallerName.get();
        result.sourceFieldName = namedVar.FieldName.empty() && namedVar.RootIsBorrowedThisField
            ? namedVar.ThisFieldPath : namedVar.FieldName;
        result.bitfieldStorage = namedVar.RarePtrs.get().BitfieldStorage;
        result.isBitfieldLvalue = namedVar.IsBitfieldLvalue || namedVar.RarePtrs.get().BitfieldStorage != nullptr;
        result.bitfieldPromotion = LLVMBackend::BitfieldArithPromotion(namedVar);
        result.bitfieldReadUnsigned = namedVar.BitfieldUnsigned;
        if (Compiler(ctx)->IsCxxFoldedConstObject(namedVar))
            result.cxxFoldedConstObject = namedVar.RarePtrs.get().CxxFoldedConstGlobal;
        result.sourceMovePathKey = namedVar.MovePathKey;
        result.sourceMovePathHasDynamicIndex = namedVar.MovePathHasDynamicIndex;
        result.sourceIsElementAccess = namedVar.IsElementAccess;
        result.sourceIsPointeeMove = namedVar.IsExplicitMove && namedVar.PointeeMove;
        result.sourceRootIsAliasBorrowLocal = namedVar.RootIsAliasBorrowLocal;
        result.sourceBorrowedOrigin.mut() = namedVar.IsBorrowed ? namedVar.BorrowedOrigin.get() : std::string();
        result.sourceRootIsBorrowedThisField = namedVar.RootIsBorrowedThisField;
        result.sourceThisFieldPath = namedVar.ThisFieldPath;
        result.conditionalMoveSources = namedVar.ConditionalMoveSources;
        // An explicit `move` of a C++ record is an xvalue: it binds an rvalue reference as a temp.
        result.isRvalue = namedVar.IsRvalue
            || (namedVar.IsExplicitMove && Compiler(ctx)->IsCxxRecord(namedVar.TypeAndValue.TypeName));
        result.isCxxPrvalueConditional = namedVar.IsCxxPrvalueConditional;
        result.isCxxSameTypeCastCopy = namedVar.IsCxxSameTypeCastCopy;
        result.cxxRefValueType = namedVar.RarePtrs.get().CxxRefValueType;
        result.isExplicitMove = namedVar.IsExplicitMove;
        result.isDataNullCast = namedVar.IsDataNullCast;
        result.storage = result.isAlias ? namedVar.Storage : nullptr;
        result.receiverStorage = namedVar.Storage;
        if (result.isAlias) Compiler(ctx)->RegisterAliasValue(result.value);
        if (namedVar.FromOwningTempField && !namedVar.OwningTempParent)
            Compiler(ctx)->RegisterTempFieldValue(result.value);
        // `c ? h.p : new T()` after `h.p = &x;`: the arm value keeps the slot's may-borrow fact.
        Compiler(ctx)->NoteSlotReadBorrowValue(namedVar, result.value);
        result.elemType = elemType;
        result.isArrayView = namedVar.TypeAndValue.IsArrayView;
        result.sourceTypeName = namedVar.TypeAndValue.TypeName;
        result.cxxArithIdentity = namedVar.CxxArithIdentity;
        result.sourceType = namedVar.TypeAndValue;
        result.hasSourceType = true;
        result.cxxClosureLenders = namedVar.RareFields.get().CxxClosureLenders;
        result.cxxPointeeConst = namedVar.TypeAndValue.PointeeConstBit()
            && namedVar.TypeAndValue.Pointer;
        result.cxxPointeeConstMask = namedVar.TypeAndValue.PointeeConstMask();
        result.cxxSpelledCvrQualifier = namedVar.TypeAndValue.CxxSpelledCvrQualifier;
        result.cxxObjectCv = Compiler(ctx)->CxxOperandObjectCv(namedVar);
        result.joinClassPointee = namedVar.JoinClassPointee;
        result.joinClassPointeeDepth = namedVar.JoinClassPointeeDepth;
        OperandPointerDepth(namedVar, result.value, result.pointerDepth, result.elemPointer);
        return result;
    }

/*
 * The pointer depth an operand's VALUE is proven to have, for an operator's right operand whose
 * raw llvm::Value has lost it. 0 = unrecorded; -1 = a pointer no depth describes (`T(*)[N]`).
 */
void MainListener::OperandPointerDepth(const LLVMBackend::NamedVariable& namedVar, llvm::Value* value,
                                       int& depth, bool& elemPointer) {
        const auto& tv = namedVar.TypeAndValue;
        const bool isPointerValue = value != nullptr && value->getType()->isPointerTy();
        // A fixed array - or a row of one (`m[1]` of `char[4][4]`) - decays to a pointer to its
        // element: element stars + 1. A row of rows decays to `T(*)[N]` instead.
        if (auto* arrTy = llvm::dyn_cast_or_null<llvm::ArrayType>(namedVar.BaseType);
            arrTy != nullptr && isPointerValue && !tv.IsArrayView && !tv.IsSimd
            && LLVMBackend::IsPrimitiveTypeName(tv.TypeName) && tv.TypeName != "void")
        {
            depth = arrTy->getElementType()->isArrayTy() ? -1 : FixedArrayElementStars(tv) + 1;
            elemPointer = depth >= 2;
            return;
        }
        // Only a depth that is about THIS value is carried; everything else stays unrecorded.
        if (tv.DepthIsAboutThisValue())
        {
            depth = tv.PointerDepth;
            elemPointer = tv.ElemPointer;
            // No recorded depth: the Pointer / ElemPointer bits still name it (`&c`, `u.c_str()`).
            if (depth == 0 && isPointerValue) depth = tv.ValuePointerDepth();
        }
        // A fixed 1-D `T[N]` of a primitive decays to a `T*` value: the depth is PROVEN at 1.
        else if (tv.ConstArraySize > 0 && tv.Rare.get().ConstInnerDimensions.empty() && !tv.Pointer
                 && !tv.ElemPointer && !tv.IsArrayView && !tv.IsSimd && isPointerValue
                 && LLVMBackend::IsPrimitiveTypeName(tv.TypeName) && tv.TypeName != "void")
            depth = 1;
    }

CFlatParser::CastExpressionContext* MainListener::SoleCastOperandOf(antlr4::tree::ParseTree* level) {
        // `is`, `as` and the operators all add a child, so a single child means a plain pass-through.
        while (level != nullptr && level->children.size() == 1 && antlr4::RuleContext::is(*level)
               && operatorlevel::Rank(static_cast<antlr4::RuleContext*>(level)->getRuleIndex()) > 1)
            level = level->children.front();
        return RuleAs<CFlatParser::CastExpressionContext>(level);
    }

LLVMBackend::TypedValue MainListener::ParseTypeCheckExpression(CFlatParser::TypeCheckExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        auto relCtx = ctx->relationalExpression();
        if (!relCtx)
        {
            LogErrorContext(ctx, "Type check expression has no operand.");
            return {};
        }

        // An 'is'/'as' operand is parsed through the cast level when it is a plain passthrough,
        // so the source binding survives; every other shape keeps today's relational path.
        auto typeSpecs = ctx->typeSpecifier();
        LLVMBackend::NamedVariable srcNV;
        const LLVMBackend::NamedVariable* srcBinding = nullptr;
        LLVMBackend::TypedValue tv;
        auto* castOperand = typeSpecs.empty() ? nullptr : SoleCastOperandOf(relCtx);
        if (castOperand != nullptr)
        {
            srcNV = ParseCastExpression(castOperand);
            tv = TypedValueOfNamedOperand(srcNV, castOperand);
            // `owner is/as X` on a blessed unique<I> probes the BORROWED interface value; the
            // wrapper keeps its scope-exit release.
            auto* castCompiler = Compiler(ctx);
            if (!srcNV.TypeAndValue.Pointer
                && castCompiler->IsCoreUniqueType(srcNV.TypeAndValue.TypeName)
                && castCompiler->IsInterfaceType(MangledGenericArgument(
                    *castCompiler, srcNV.TypeAndValue.TypeName)))
            {
                auto coreUnique = srcNV;
                coreUnique.TypeAndValue.VariableName.clear();
                auto* borrowed = castCompiler->CreateOverloadedFunctionCall("get", { coreUnique });
                std::string ifaceName = MangledGenericArgument(
                    *castCompiler, srcNV.TypeAndValue.TypeName);
                srcNV.TypeAndValue = {};
                srcNV.TypeAndValue.TypeName = ifaceName;
                srcNV.TypeAndValue.IsInterface = true;
                srcNV.Storage = nullptr;
                srcNV.Primary = borrowed;
                srcNV.BaseType = borrowed != nullptr ? borrowed->getType() : nullptr;
                srcNV.IsOwning = false;
                tv.value = borrowed;
                tv.elemType = nullptr;
            }
            srcBinding = &srcNV;
        }
        else
        {
            tv = ParseRelationalExpression(relCtx, typeSpecs.empty() ? use : ResultUse::Value);
        }
        llvm::Value* result = tv.value;
        llvm::Type* srcElemType = tv.elemType;

        // A REDUNDANT `x as T` (T is x's own value type) is a spelling of x, not a conversion:
        // publish the operand binding so the whole-expression consumer can adopt its provenance.
        lastRedundantAsCtx_ = nullptr;
        if (typeSpecs.size() == 1 && srcBinding != nullptr && ctx->children.size() >= 2
            && ctx->children[1]->getText() == "as")
        {
            LLVMBackend::TypeAndValue asTarget;
            asTarget.TypeName = ParseTypeSpecifierName(typeSpecs[0],
                ctx->multiWordTypeSuffix().empty() ? nullptr : ctx->multiWordTypeSuffix()[0]);
            if (IsRedundantCastOfSource(srcNV.TypeAndValue, asTarget))
            {
                lastRedundantAsCtx_ = ctx;
                lastRedundantAsNamed_ = srcNV;
            }
        }

        if (typeSpecs.size() > 0)
        {
            for (size_t i = 0; i < typeSpecs.size(); i++)
            {
                std::string op = ctx->children[2 * i + 1]->getText();  // 'is' or 'as' token
                std::string targetTypeName = ParseTypeSpecifierName(typeSpecs[i],
                    i < ctx->multiWordTypeSuffix().size() ? ctx->multiWordTypeSuffix()[i] : nullptr);

                // Name the source when a binding survived, so ClassifyCastSource can fill in
                // shape.TypeName for an interface-valued source (an LLVM fat pointer carries no
                // interface identity, so the name can only come from here).
                std::string srcTypeName = srcBinding != nullptr ? srcBinding->TypeAndValue.TypeName
                                                                : std::string{};
                /*
                 * M6 - `is` / `as` on an imported C++ class is a dynamic_cast, which needs the
                 * Itanium RTTI ABI (__dynamic_cast plus a typeinfo reference). CFlat's own is/as
                 * is driven by its interface type descriptors, which a C++ object does not carry,
                 * so answering from them would be silently wrong. Refuse instead.
                 */
                auto* cxxCompiler = Compiler(ctx);
                if (cxxCompiler->IsCxxRecord(srcTypeName) || cxxCompiler->IsCxxRecord(targetTypeName))
                {
                    LogErrorContext(ctx, std::format(
                        "'{}' is not supported on the imported C++ class '{}': a C++ runtime type "
                        "test is a dynamic_cast, which needs the C++ RTTI ABI (not supported yet). "
                        "Use a C++-side helper that performs the cast and returns the result",
                        op, cxxCompiler->DisplayCxxClassName(
                            cxxCompiler->IsCxxRecord(srcTypeName) ? srcTypeName : targetTypeName)));
                    return { result, false };
                }
                if (op == "is")
                {
                    // `is` only reads the vtable: an unadopted `move IFace` temp ends with the statement.
                    if (i == 0 && cxxCompiler->IsOwningInterfaceTempValue(result))
                        cxxCompiler->RegisterOwnedPtrTemp(result);
                    result = GenerateIsCheck(result, targetTypeName, ctx, srcElemType, srcTypeName, srcBinding);
                }
                else if (op == "as")
                {
                    result = GenerateSafeCast(result, targetTypeName, ctx, srcElemType, srcBinding,
                                              srcTypeName);
                }
                // Only the first operand's static type is known here; a chained is/as
                // operates on the previous op's result, whose element type isn't tracked.
                srcElemType = nullptr;
                srcBinding = nullptr;
            }
            return { result, false };  // is/as result is bool or pointer, not unsigned
        }

        return tv;
    }

llvm::Value* MainListener::LoadTypeDescFromInterface(llvm::Value* interfaceValue, antlr4::ParserRuleContext* ctx,
                                                     bool nullIsNoType) {
        auto* compiler = Compiler(ctx);
        auto ptrTy = cflat_llvm::PointerTo(compiler->builder->getInt8Ty());

        llvm::Value* vtablePtr;
        if (interfaceValue->getType()->isStructTy())
        {
            vtablePtr = compiler->builder->CreateExtractValue(interfaceValue, {0u});
        }
        else
        {
            auto fatTy = compiler->GetFatPtrType();
            auto vtablePtrField = compiler->builder->CreateStructGEP(fatTy, interfaceValue, 0);
            vtablePtr = compiler->builder->CreateLoad(ptrTy, vtablePtrField);
        }

        // `as` on a null interface (a moved-from global, say) matches no type and yields null.
        llvm::BasicBlock* nullBlock = nullptr;
        llvm::BasicBlock* doneBlock = nullptr;
        if (nullIsNoType)
        {
            nullBlock = compiler->builder->GetInsertBlock();
            auto* loadBlock = compiler->CreateBasicBlock("as_typedesc_load");
            doneBlock = compiler->CreateBasicBlock("as_typedesc_done");
            compiler->builder->CreateCondBr(compiler->builder->CreateIsNull(vtablePtr), doneBlock, loadBlock);
            compiler->SwitchToBlock(loadBlock);
        }
        // vtable[0] holds the type descriptor pointer
        auto typeDescField = compiler->builder->CreateGEP(ptrTy, vtablePtr, compiler->builder->getInt32(0));
        llvm::Value* typeDesc = compiler->builder->CreateLoad(ptrTy, typeDescField);
        if (!nullIsNoType) return typeDesc;
        auto* loadedBlock = compiler->builder->GetInsertBlock();
        compiler->builder->CreateBr(doneBlock);
        compiler->SwitchToBlock(doneBlock);
        auto* joined = compiler->builder->CreatePHI(typeDesc->getType(), 2);
        joined->addIncoming(llvm::Constant::getNullValue(typeDesc->getType()), nullBlock);
        joined->addIncoming(typeDesc, loadedBlock);
        return joined;
    }

std::string MainListener::ConcreteStructNameFromElemType(llvm::Type* elemType, LLVMBackend* compiler) {
        auto* st = elemType ? llvm::dyn_cast<llvm::StructType>(elemType) : nullptr;
        if (!st || !st->hasName()) return "";
        std::string name = st->getName().str();
        return compiler->dataStructures.count(name) ? name : "";
    }

std::string MainListener::ConcreteStructNameFromValue(llvm::Value* value, LLVMBackend* compiler) {
        auto* st = value ? llvm::dyn_cast<llvm::StructType>(value->getType()) : nullptr;
        if (!st || !st->hasName()) return "";
        std::string name = st->getName().str();
        return compiler->dataStructures.count(name) ? name : "";
    }

bool MainListener::ClassifyPointerShapedSource(llvm::Value* value, llvm::Type* elemType, LLVMBackend* compiler,
                                     LLVMBackend::TypeAndValue& shape,
                                     const LLVMBackend::NamedVariable* srcBinding) {
        if (srcBinding != nullptr)
        {
            const auto& declared = srcBinding->TypeAndValue;
            if (declared.ConstArraySize > 0 || (declared.Pointer && declared.ElemPointer))
            {
                shape = declared;
                return true;
            }
        }

        llvm::Type* valueType = value->getType();
        llvm::ArrayType* arrayType = llvm::dyn_cast<llvm::ArrayType>(valueType);
        if (arrayType == nullptr && valueType->isPointerTy())
        {
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                arrayType = llvm::dyn_cast<llvm::ArrayType>(gep->getSourceElementType());
            else if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(value))
                arrayType = llvm::dyn_cast<llvm::ArrayType>(global->getValueType());
        }
        if (arrayType != nullptr)
        {
            // Unwrap inner dimensions to reach the class; the reported size stays the outer one.
            llvm::Type* inner = arrayType->getElementType();
            while (auto* nested = llvm::dyn_cast<llvm::ArrayType>(inner)) inner = nested->getElementType();
            std::string elem = ConcreteStructNameFromElemType(inner, compiler);
            // An array OF POINTERS names no class this way; fall through to the declared type.
            if (!elem.empty())
            {
                shape.TypeName = elem;
                shape.ConstArraySize = arrayType->getNumElements();
                return true;
            }
        }

        // Shapes no llvm type can name: a `T**`, and a global whose array ELEMENT is itself a
        // pointer. Both come from the binding's declared type instead.
        const llvm::Value* storage = nullptr;
        if (llvm::isa<llvm::GlobalVariable>(value)) storage = value;
        else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
        {
            // Gated on a POINTER elemType, which a plain `T*` and an array VIEW are not - both
            // were already classified as concrete pointers above.
            if (elemType != nullptr && elemType->isPointerTy()) storage = load->getPointerOperand();
        }
        if (storage != nullptr)
        {
            const auto* declared = compiler->FindDeclaredTypeAndValueForStorage(storage);
            // A REGISTERED class or a BUILTIN primitive element: both are named types whose
            // boxability is decidable, and both spellings must reject a primitive array in step.
            bool namedElement = declared != nullptr
                && (compiler->dataStructures.count(declared->TypeName)
                    || LLVMBackend::IsPrimitiveTypeName(compiler->ResolveTypeAlias(declared->TypeName)));
            if (namedElement
                && !compiler->DescribePointerShapedInterfaceSource(*declared).empty())
            {
                shape = *declared;  // copy out now; the pointer aliases live map storage
                return true;
            }
        }
        return false;
    }

MainListener::CastSourceKind MainListener::ClassifyCastSource(llvm::Value* value, llvm::Type* elemType, LLVMBackend* compiler,
                                      std::string& structName, LLVMBackend::TypeAndValue& shape,
                                      const std::string& srcTypeName,
                                      const LLVMBackend::NamedVariable* srcBinding) {
        structName.clear();
        shape = LLVMBackend::TypeAndValue{};
        if (value == nullptr) return CastSourceKind::Unknown;
        llvm::Type* valueType = value->getType();
        auto* fatTy = compiler->GetFatPtrType();

        // A genuine interface value: the fat aggregate itself, or a pointer to one. `shape` is
        // populated on BOTH arms - it used to be left default-constructed here, which silently gave
        // every caller an empty TypeName for the entire interface-valued input class.
        if (valueType == fatTy || (valueType->isPointerTy() && elemType == fatTy))
        {
            shape.TypeName = srcTypeName;   // empty when the caller could not name the source
            shape.IsInterface = true;
            shape.Pointer = (valueType != fatTy);
            return CastSourceKind::InterfaceValue;
        }

        // Keep the declared array shape ahead of its decayed element type: both are available on
        // a fixed-array operand, but only the binding distinguishes the whole array from arr[i].
        if (ClassifyPointerShapedSource(value, elemType, compiler, shape, srcBinding))
            return CastSourceKind::PointerShaped;

        structName = ConcreteStructNameFromElemType(elemType, compiler);
        if (!structName.empty()) return CastSourceKind::ConcretePointer;
        structName = ConcreteStructNameFromValue(value, compiler);
        if (!structName.empty()) return CastSourceKind::ConcreteValue;

        // A pointer join carries no elemType; each leaf arm has its own concrete class. The
        // collector recognizes both a PHI from '?:' and the slot-backed load from '??'.
        if (valueType->isPointerTy() && !CollectPointerJoinArms(value).empty())
            return CastSourceKind::TernaryPointerJoin;

        return CastSourceKind::Unknown;
    }

llvm::Value* MainListener::AddressOfClassValueOperand(llvm::Value* value, LLVMBackend* compiler) {
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            return load->getPointerOperand();
        auto* slot = compiler->CreateAlloca(value->getType());
        compiler->CreateAssignment(value, slot);
        return slot;
    }

llvm::Value* MainListener::GenerateIsCheck(llvm::Value* interfaceValue, const std::string& targetTypeNameIn,
                                  antlr4::ParserRuleContext* ctx, llvm::Type* srcElemType,
                                  const std::string& srcTypeNameIn,
                                  const LLVMBackend::NamedVariable* srcBinding) {
        auto* compiler = Compiler(ctx);
        // targetTypeName is LOAD-BEARING: every direct interfaceTable.find/count below used to
        // miss an aliased spelling that IsInterfaceType (which resolves aliases) would accept -
        // that was the bug (see internal/issue p1, now closed). targetTypeNameIn (unresolved) is
        // kept around and used in every LogErrorContext message below, so a rejected 'AliasIA'
        // is reported as 'AliasIA', not as the interface it resolves to.
        //
        // srcTypeName's resolution here is DEFENSIVE, not load-bearing: srcTypeNameIn always
        // arrives already resolved (the caller reads it off a NamedVariable.TypeAndValue.TypeName,
        // which ParseDeclarationSpecifiers resolves at declaration time), so this is a no-op today.
        // Kept so a future caller that stops pre-resolving does not silently reintroduce the same
        // asymmetry on the source side - Test/test_interface.cb's iface_alias_is_source /
        // iface_alias_as_source legs are a tripwire for exactly that, not current-bug coverage.
        std::string targetTypeName = compiler->ResolveTypeAlias(targetTypeNameIn);
        std::string srcTypeName = compiler->ResolveTypeAlias(srcTypeNameIn);
        LLVMBackend::TypeAndValue targetType;
        targetType.TypeName = targetTypeNameIn;
        const std::string targetTypeSpelling = SpellType(*compiler, targetType);

        std::string srcStructName;
        LLVMBackend::TypeAndValue srcShape;
        CastSourceKind srcKind = ClassifyCastSource(interfaceValue, srcElemType, compiler,
                                                    srcStructName, srcShape, srcTypeName, srcBinding);

        // An unrouted generic-interface SOURCE has no method table, so its type-descriptor slot is
        // null and dereferencing it crashes. Only the SOURCE: as a TARGET the name is never
        // dereferenced (the answer is a pure implementor lookup, correctly false), and rejecting it
        // there is a false rejection - see scratch/rev4/p/t13_iscls.cb.
        compiler->RecordInterfaceMaterialization(srcShape.TypeName, "the source of 'is'");

        // Interface target: shared helper, shared wording. Guard on its bool exactly as the other
        // call sites do, so control cannot reach the concrete-target message if it stopped throwing.
        if (srcKind == CastSourceKind::PointerShaped)
        {
            // Membership gates on the resolved name; the message spells what the user wrote.
            if (compiler->HasInterface(targetTypeName)
                && RejectPointerShapedInterfaceUpcast(ctx, srcShape, targetTypeNameIn))
                return nullptr;
            LogErrorContext(ctx, std::format(
                "'is' needs an interface value or a single class instance, not '{}'",
                compiler->DescribePointerShapedInterfaceSource(srcShape)));
            return nullptr;
        }

        // A '?:' join has one concrete class per arm, so the answer is per arm too.
        if (srcKind == CastSourceKind::TernaryPointerJoin)
        {
            bool targetIsInterface = compiler->HasInterface(targetTypeName);
            if (!targetIsInterface && !compiler->dataStructures.count(targetTypeName))
            {
                LogErrorContext(ctx, std::format("'{}' is not a known struct or interface type for 'is' check", targetTypeSpelling));
                return nullptr;
            }
            std::string failure;
            if (auto* answer = BuildJoinArmPredicate(interfaceValue, targetTypeName,
                                                      targetIsInterface, compiler, failure))
                return answer;
            LogErrorContext(ctx, std::format("cannot test join arm against '{}': {}",
                                             targetTypeSpelling, failure));
            return nullptr;
        }

        if (srcKind == CastSourceKind::Unknown)
        {
            LogErrorContext(ctx, std::format(
                "'is' requires an interface value or a class instance on the left of '{}'; this "
                "expression is neither", targetTypeSpelling));
            return nullptr;
        }

        // Concrete source, pointer (e.g. `w is IW` where w is W*) or stack value (`s is IW`),
        // not a boxed interface value: no vtable/typedesc header to load, so the answer is
        // known at compile time.
        if (srcKind == CastSourceKind::ConcretePointer || srcKind == CastSourceKind::ConcreteValue)
        {
            if (compiler->HasInterface(targetTypeName))
                return compiler->builder->getInt1(compiler->StructImplementsInterface(srcStructName, targetTypeName));
            if (compiler->dataStructures.count(targetTypeName))
                return compiler->builder->getInt1(srcStructName == targetTypeName);

            LogErrorContext(ctx, std::format("'{}' is not a known struct or interface type for 'is' check", targetTypeSpelling));
            return nullptr;
        }

        // Interface target: true when the runtime type is any implementor of that interface.
        if (compiler->HasInterface(targetTypeName))
            // A null interface value is an empty answer, not a vtable load (`is` on null is false).
            return compiler->TypeDescImplementsInterface(
                LoadTypeDescFromInterface(interfaceValue, ctx, true), targetTypeName);

        auto targetIt = compiler->dataStructures.find(targetTypeName);
        if (targetIt == compiler->dataStructures.end())
        {
            LogErrorContext(ctx, std::format("'{}' is not a known struct type for 'is' check", targetTypeSpelling));
            return nullptr;
        }

        auto* typeDesc = targetIt->second.typeDescriptor;
        if (!typeDesc)
        {
            LogErrorContext(ctx, std::format("'{}' has no type descriptor", targetTypeSpelling));
            return nullptr;
        }

        auto loadedDesc = LoadTypeDescFromInterface(interfaceValue, ctx, true);
        return compiler->builder->CreateICmpEQ(loadedDesc, typeDesc);
    }

llvm::Value* MainListener::GenerateSafeCast(llvm::Value* interfaceValue, const std::string& targetTypeNameIn,
                                  antlr4::ParserRuleContext* ctx, llvm::Type* srcElemType,
                                  const LLVMBackend::NamedVariable* srcBinding,
                                  const std::string& srcTypeNameIn) {
        auto* compiler = Compiler(ctx);
        auto ptrTy = cflat_llvm::PointerTo(compiler->builder->getInt8Ty());
        // targetTypeName resolution is LOAD-BEARING (see the matching comment in
        // GenerateIsCheck); targetTypeNameIn (unresolved) is kept for every message below so a
        // rejected alias is reported by the name the user wrote. srcTypeName's resolution is
        // DEFENSIVE only - srcTypeNameIn always arrives pre-resolved already.
        std::string targetTypeName = compiler->ResolveTypeAlias(targetTypeNameIn);
        std::string srcTypeName = compiler->ResolveTypeAlias(srcTypeNameIn);
        LLVMBackend::TypeAndValue targetType;
        targetType.TypeName = targetTypeNameIn;
        const std::string targetTypeSpelling = SpellType(*compiler, targetType);

        std::string srcStructName;
        LLVMBackend::TypeAndValue srcShape;
        CastSourceKind srcKind = ClassifyCastSource(interfaceValue, srcElemType, compiler,
                                                    srcStructName, srcShape, srcTypeName, srcBinding);

        // An unrouted generic-interface SOURCE has no method table, so its type-descriptor slot is
        // null and dereferencing it crashes. Only the SOURCE: as a TARGET the name is never
        // dereferenced (the answer is a pure implementor lookup, correctly false), and rejecting it
        // there is a false rejection - see scratch/rev4/p/t13_iscls.cb.
        compiler->RecordInterfaceMaterialization(srcShape.TypeName, "the source of 'as'");
        bool srcIsValue = srcKind == CastSourceKind::ConcreteValue;

        // Not one object: same rejection, same wording, as the plain-assignment spelling. Guarded
        // on the helper's bool like every other call site (see its comment for why).
        if (srcKind == CastSourceKind::PointerShaped)
        {
            // Membership gates on the resolved name; the message spells what the user wrote.
            if (compiler->HasInterface(targetTypeName)
                && RejectPointerShapedInterfaceUpcast(ctx, srcShape, targetTypeNameIn))
                return nullptr;
            LogErrorContext(ctx, std::format(
                "cannot cast '{}' to '{}' - index or dereference it first to get a single instance",
                compiler->DescribePointerShapedInterfaceSource(srcShape), targetTypeSpelling));
            return nullptr;
        }

        // A pointer join carries no single concrete class: box each arm in its own block, exactly
        // as the plain-assignment path does. This includes the slot-backed '??' spelling.
        if (srcKind == CastSourceKind::TernaryPointerJoin)
        {
            if (compiler->HasInterface(targetTypeName))
            {
                std::string armFailure;
                std::string joinSpelling;
                if (auto* fat = UpcastPointerJoinToInterface(interfaceValue, targetTypeName,
                                                              &armFailure, &joinSpelling))
                    return fat;
                LogErrorContext(ctx, armFailure.empty()
                    ? std::format("cannot convert '{}' result to interface '{}'",
                                  joinSpelling.empty() ? "join" : joinSpelling, targetTypeSpelling)
                    : std::format("cannot convert '{}' arm to interface '{}': {}",
                                  joinSpelling.empty() ? "join" : joinSpelling,
                                  targetTypeSpelling, armFailure));
                return nullptr;
            }
            LogErrorContext(ctx, std::format(
                "cannot cast a join result to '{}'; 'as' performs a runtime-checked downcast only "
                "from an interface value - bind the join to a local first", targetTypeSpelling));
            return nullptr;
        }

        if (srcKind == CastSourceKind::Unknown)
        {
            LogErrorContext(ctx, std::format(
                "'as' requires an interface value or a class instance on the left of '{}'; this "
                "expression is neither", targetTypeSpelling));
            return nullptr;
        }

        // CONCRETE source, pointer (e.g. `w as X` where w is W*) or stack value (`s as X`).
        // A concrete object carries no vtable/typedesc header, so every target is resolved
        // statically here; this branch always returns, keeping the runtime-checked downcast
        // below interface-source-only.
        if (srcKind == CastSourceKind::ConcretePointer || srcKind == CastSourceKind::ConcreteValue)
        {
            // Interface target: the shared boxing helper, so this spelling carries the same
            // implements/shape/ownership guards the plain-assignment spelling does.
            if (compiler->HasInterface(targetTypeName))
            {
                return BoxConcreteIntoInterface(ctx, interfaceValue, !srcIsValue, srcStructName,
                                                targetTypeName, srcBinding);
            }

            if (compiler->dataStructures.count(targetTypeName))
            {
                // Same concrete type: identity cast, the pointer is already what was asked for.
                if (srcStructName == targetTypeName) return interfaceValue;

                // Different concrete type. There is no inheritance between concrete classes and
                // no runtime type info on the object, so this can never be a checked downcast.
                LogErrorContext(ctx, std::format(
                    "cannot cast '{}' to unrelated type '{}'; 'as' performs a runtime-checked downcast only from an interface value",
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = srcStructName }), targetTypeSpelling));
                return nullptr;
            }

            LogErrorContext(ctx, std::format("'{}' is not a known struct or interface type for 'as' cast", targetTypeSpelling));
            return nullptr;
        }

        // Only InterfaceValue reaches here, so the source carries the vtable + typedesc header
        // the checks below load from. Interface target: runtime-checked interface-to-interface.
        if (compiler->HasInterface(targetTypeName))
        {
            auto fatTy = compiler->GetFatPtrType();

            // Extract dataPtr from source fat pointer
            llvm::Value* dataPtr;
            if (interfaceValue->getType()->isStructTy())
                dataPtr = compiler->builder->CreateExtractValue(interfaceValue, {1u});
            else
            {
                auto dp = compiler->builder->CreateStructGEP(fatTy, interfaceValue, 1);
                dataPtr = compiler->builder->CreateLoad(ptrTy, dp);
            }

            // Load type descriptor from source
            llvm::Value* loadedDesc = LoadTypeDescFromInterface(interfaceValue, ctx, true);

            // Alloca for result: defaults to null fat ptr (aggregate zero)
            auto* resultAlloca = compiler->CreateAlloca(fatTy);
            compiler->builder->CreateStore(llvm::ConstantAggregateZero::get(fatTy), resultAlloca);

            // No class provides the target: the result is null, and carries nothing of the source.
            if (!compiler->InterfaceImplementorSetIsUncertain(targetTypeName)
                && !compiler->AnyTypeMayProvideInterface(targetTypeName))
                return compiler->builder->CreateLoad(fatTy, resultAlloca);

            // Ownership analyses follow the object from the source into this slot.
            auto* vtable = compiler->InterfaceVTableOfTypeDesc(loadedDesc, targetTypeName);
            auto* matchBlock = compiler->CreateBasicBlock("as_iface_match");
            auto* afterBlock = compiler->CreateBasicBlock("as_iface_after");
            compiler->builder->CreateCondBr(compiler->builder->CreateIsNotNull(vtable), matchBlock, afterBlock);
            compiler->SwitchToBlock(matchBlock);
            compiler->builder->CreateStore(compiler->BuildInterfaceFatValue(vtable, dataPtr), resultAlloca);
            compiler->builder->CreateBr(afterBlock);
            compiler->SwitchToBlock(afterBlock);

            // Return the fat pointer value (aggregate)
            return compiler->builder->CreateLoad(fatTy, resultAlloca);
        }

        // Concrete target from an interface source: the runtime-checked downcast.
        auto targetIt = compiler->dataStructures.find(targetTypeName);
        if (targetIt == compiler->dataStructures.end())
        {
            LogErrorContext(ctx, std::format("'{}' is not a known struct or interface type for 'as' cast", targetTypeSpelling));
            return nullptr;
        }

        auto* typeDesc = targetIt->second.typeDescriptor;
        if (!typeDesc)
        {
            LogErrorContext(ctx, std::format("'{}' has no type descriptor", targetTypeSpelling));
            return nullptr;
        }

        // Extract data pointer (field 1)
        llvm::Value* dataPtr;
        if (interfaceValue->getType()->isStructTy())
            dataPtr = compiler->builder->CreateExtractValue(interfaceValue, {1u});
        else
        {
            auto fatTy = compiler->GetFatPtrType();
            auto dataPtrField = compiler->builder->CreateStructGEP(fatTy, interfaceValue, 1);
            dataPtr = compiler->builder->CreateLoad(ptrTy, dataPtrField);
        }

        auto loadedDesc = LoadTypeDescFromInterface(interfaceValue, ctx, true);
        auto typeMatches = compiler->builder->CreateICmpEQ(loadedDesc, typeDesc);

        // In opaque pointer mode, dataPtr is already the right pointer type - no bitcast needed
        auto nullPtr = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(dataPtr->getType()));
        // Reclaiming the concrete pointer out of a local that ADOPTED its box retires that
        // adoption, so an explicit `delete` on the result stays the single release path.
        if (srcBinding != nullptr && srcBinding->OwnsInterfaceBox && !srcBinding->CallerName.empty()
            && srcBinding->TypeAndValue.IsFatInterfaceValue() && !srcBinding->TypeAndValue.Pointer)
        {
            compiler->SetVariableOwning(srcBinding->CallerName, false);
            compiler->SetVariableOwnsInterfaceBox(srcBinding->CallerName, false);
        }
        auto* downcast = compiler->builder->CreateSelect(typeMatches, dataPtr, nullPtr);
        compiler->NoteMoveIfaceDowncast(downcast);
        return downcast;
    }

LLVMBackend::TypedValue MainListener::ParseRelationalExpression(CFlatParser::RelationalExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        const auto nextCtxs = operatorlevel::Operands(ctx);
        if (nextCtxs.size() == 1)
        {
            return ParseOperatorLevel(nextCtxs[0], use);
        }
        else if (nextCtxs.size() == 2)
        {
            // See ParseEqualityExpression: a string operand returned from a call (e.g.
            // `s < other.toString()`) is an owned temp the relational operator only borrows.
            // Reset lastCallReturnsOwned before each operand and register each call-result
            // operand for end-of-statement cleanup (see RegisterBorrowedStringOperandTemp).
            // Owning-POINTER operands are registered here too - see ParseEqualityExpression.
            Compiler(ctx)->lastCallReturnsOwned = false;
            auto lv = ParseOperatorLevel(nextCtxs[0], ResultUse::Value);
            StampFloatLiteralIdentity(lv, nextCtxs[0]);
            NormalizeCxxReferenceOperand(ctx, lv);
            RegisterBorrowedStringOperandTemp(Compiler(ctx), lv.value);
            Compiler(ctx)->RegisterComparedOwner(lv.value);
            Compiler(ctx)->RegisterTestedReceivers(lv.value);
            Compiler(ctx)->lastCallReturnsOwned = false;
            const bool cxxOperatorArgument = inCxxCallArgument_
                || (IsCxxOperatorClassOperand(Compiler(ctx), lv.value, lv.sourceTypeName)
                    && SoleTernaryExpression(nextCtxs[1]) != nullptr);
            auto rv = [&] {
                CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                return ParseOperatorLevel(nextCtxs[1], ResultUse::Value);
            }();
            NormalizeCxxReferenceOperand(ctx, rv);
            // A bit-field beside a scalar is a promoted int operand (C 6.3.1.1p2, clang).
            PromoteBitfieldOperand(Compiler(ctx), lv, rv.value, rv.sourceTypeName);
            PromoteBitfieldOperand(Compiler(ctx), rv, lv.value, lv.sourceTypeName);
            RegisterBorrowedStringOperandTemp(Compiler(ctx), rv.value);
            Compiler(ctx)->RegisterComparedOwner(rv.value);
            Compiler(ctx)->RegisterTestedReceivers(rv.value);
            std::string op = ctx->children[1]->getText();

            auto orderingCategory = [](const std::string& name) {
                return !StdOrderingCategoryOf(name).empty();
            };
            const bool leftOrdering = orderingCategory(lv.sourceTypeName);
            const bool rightOrdering = orderingCategory(rv.sourceTypeName);
            auto isZero = [](llvm::Value* value) {
                auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
                return constant != nullptr && constant->isZero();
            };
            if ((leftOrdering && isZero(rv.value)) || (rightOrdering && isZero(lv.value)))
            {
                const std::string_view relationSpelling = leftOrdering
                    ? std::string_view(op) : MirrorRelationSpelling(op);
                const SpaceshipRelation* relation = nullptr;
                for (const auto& candidate : kSpaceshipRelations)
                    if (candidate.spelling == relationSpelling) { relation = &candidate; break; }
                llvm::Value* order = leftOrdering ? lv.value : rv.value;
                while (order != nullptr && (order->getType()->isStructTy() || order->getType()->isArrayTy()))
                {
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(order->getType()))
                    {
                        if (st->getNumElements() != 1) break;
                    }
                    else if (llvm::cast<llvm::ArrayType>(order->getType())->getNumElements() != 1)
                        break;
                    order = Compiler(ctx)->builder->CreateExtractValue(order, { 0 }, "ordering.zero.value");
                }
                if (relation != nullptr && order != nullptr && order->getType()->isIntegerTy())
                {
                    llvm::Type* type = order->getType();
                    llvm::Value* shifted = Compiler(ctx)->builder->CreateSub(
                        order, llvm::ConstantInt::getSigned(type, relation->low), "ordering.zero.base");
                    llvm::Value* compared = Compiler(ctx)->builder->CreateICmpULT(shifted,
                        llvm::ConstantInt::get(type, relation->high - relation->low + 1),
                        "ordering.zero.compare");
                    return LLVMBackend::TypedValue{ compared, false };
                }
            }
            else if (leftOrdering || rightOrdering)
            {
                LogErrorContext(ctx,
                    "comparison ordering values can only be compared with 0");
                return {};
            }

            // An interface value has no address order (only == / != test its object identity);
            // relational lowering on the fat value failed LLVM verification.
            if (auto* fatTy = Compiler(ctx)->GetFatPtrType();
                (lv.value != nullptr && lv.value->getType() == fatTy)
                || (rv.value != nullptr && rv.value->getType() == fatTy))
            {
                LogErrorContext(ctx, std::format(
                    "operator '{}' cannot compare an interface value: interface values compare "
                    "only with '==' and '!='", op));
                return {};
            }

            // Distinct struct pointees compare only through a cast, like a store (C++: an error).
            RejectPointeeCompare(lv, rv);
            Compiler(ctx)->RejectCxxClassPointerCompare(CxxCompareOperandType(lv),
                                                        CxxCompareOperandType(rv));
            Compiler(ctx)->AdjustCxxClassPointerCompare(CxxCompareOperandType(lv), lv.value,
                                                        CxxCompareOperandType(rv), rv.value);

            overloadOperandSign_ = { true, lv.isUnsigned, rv.isUnsigned };
            overloadOperandDecay_ = { lv.sourceType.get().DecayedPointerDepth(), rv.sourceType.get().DecayedPointerDepth() };
            auto* overload = TryBinaryOperatorOverload(lv, op, rv, ctx, lv.elemType,
                                                       rv.pointerDepth, rv.elemPointer,
                                                       lv.receiverStorage, rv.receiverStorage,
                                                       true, true, lv.isRvalue, rv.isRvalue,
                                                       lv.sourceTypeName, rv.sourceTypeName,
                                                       lv.pointerDepth, lv.elemPointer,
                                                       {}, {}, false, {}, {}, false, {}, {},
                                                       rv.cxxPointeeConst, lv.cxxArithIdentity, rv.cxxArithIdentity, rv.isExplicitMove, lv.isExplicitMove,
                                                       lv.hasSourceType && lv.sourceType.get().IsCxxNullptrT,
                                                       rv.hasSourceType && rv.sourceType.get().IsCxxNullptrT,
                                                       false, lv.cxxPointeeConst,
                                                       lv.cxxObjectCv, rv.cxxObjectCv,
                                                       false, false, nullptr, nullptr, rv.bitfieldStorage,
                                                       nullptr, {}, nullptr, {},
                                                       OperandVolatileMask(lv), OperandVolatileMask(rv));
            if (overload)
            {
                LLVMBackend::NamedVariable resultNV;
                resultNV.Primary = overload;
                resultNV.TypeAndValue = Compiler(ctx)->lastCallReturnType;
                DiagnoseVoidResultConsumed(ctx, resultNV, use, std::format("'operator{}'", op));
            }
            llvm::Value* result = overload ? overload
                                           : Compiler(ctx)->CreateOperation(op, lv, rv, lv.isUnsigned, rv.isUnsigned);
            LLVMBackend::TypedValue typedResult{ result, false };
            if (overload && Compiler(ctx)->lastCallReturnType.IsAlias
                && Compiler(ctx)->IsCxxRecord(Compiler(ctx)->lastCallReturnType.TypeName))
            {
                CarryCxxOperatorResult(ctx, overload, false, typedResult.value,
                    typedResult.receiverStorage, typedResult.isRvalue,
                    typedResult.cxxRefValueType, typedResult.sourceTypeName.mut());
                typedResult.isAlias = true;
                typedResult.storage = typedResult.receiverStorage;
            }
            return typedResult;
        }

        LogErrorContext(ctx, "Relational expression has unexpected operand count.");
        return {};
    }

LLVMBackend::TypedValue MainListener::ParseSpaceshipExpression(
        CFlatParser::SpaceshipExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        const auto operands = ctx->shiftExpression();
        if (operands.size() == 1) return ParseShiftExpression(operands[0], use);
        if (operands.size() != 2)
        {
            LogErrorContext(ctx, "Spaceship expression has unexpected operand count.");
            return {};
        }

        auto* compiler = Compiler(ctx);
        compiler->lastCallReturnsOwned = false;
        auto left = ParseShiftExpression(operands[0], ResultUse::Value);
        NormalizeCxxReferenceOperand(ctx, left);
        RegisterBorrowedStringOperandTemp(compiler, left.value);
        compiler->RegisterOwnedPtrTemp(left.value);
        compiler->lastCallReturnsOwned = false;
        const bool cxxOperatorArgument = inCxxCallArgument_
            || (IsCxxOperatorClassOperand(compiler, left.value, left.sourceTypeName)
                && SoleTernaryExpression(operands[1]) != nullptr);
        auto right = [&] {
            CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
            return ParseShiftExpression(operands[1], ResultUse::Value);
        }();
        NormalizeCxxReferenceOperand(ctx, right);
        RegisterBorrowedStringOperandTemp(compiler, right.value);
        compiler->RegisterOwnedPtrTemp(right.value);
        // A bit-field beside a scalar is a promoted int operand ([conv.prom]/5, clang).
        PromoteBitfieldOperand(compiler, left, right.value, right.sourceTypeName);
        PromoteBitfieldOperand(compiler, right, left.value, left.sourceTypeName);

        auto preserveSpaceshipEnumSign = [&](LLVMBackend::TypedValue& operand) {
            if (operand.pointerDepth != 0 || operand.value == nullptr
                || !operand.value->getType()->isIntegerTy())
                return;
            std::string backing = SpaceshipEnumPromotedName(compiler, operand.sourceTypeName);
            if (backing.empty()) backing = ScopedEnumBackingName(compiler, operand.sourceTypeName);
            if (backing.empty()) return;
            LLVMBackend::TypeAndValue backingType;
            backingType.TypeName = backing;
            operand.isUnsigned = backingType.IsUnsignedInteger() != -1;
        };
        preserveSpaceshipEnumSign(left);
        preserveSpaceshipEnumSign(right);

        lastRewriteWasReversed_ = false;
        // ICP4: only this call stores a class operand's pointer; the scope clears it on every exit.
        struct SpaceshipProbeScope
        {
            int& depth;
            std::optional<std::pair<llvm::Value*, LLVMBackend::TypeAndValue>>& leftSlot;
            std::optional<std::pair<llvm::Value*, LLVMBackend::TypeAndValue>>& rightSlot;
            SpaceshipProbeScope(int& d, decltype(leftSlot)& l, decltype(rightSlot)& r)
                : depth(d), leftSlot(l), rightSlot(r) { ++depth; leftSlot.reset(); rightSlot.reset(); }
            ~SpaceshipProbeScope() { --depth; leftSlot.reset(); rightSlot.reset(); }
        } spaceshipScope(spaceshipProbeDepth_, spaceshipPointerOperand_, spaceshipPointerRightOperand_);
        llvm::Value* ordering = TryBinaryOperatorOverload(
            left, "<=>", right, ctx, left.elemType, right.pointerDepth, right.elemPointer,
            left.receiverStorage, right.receiverStorage, true, true, left.isRvalue, right.isRvalue,
            left.sourceTypeName, right.sourceTypeName, left.pointerDepth, left.elemPointer,
            {}, {}, false, {}, {}, false, {}, {}, right.cxxPointeeConst,
            left.cxxArithIdentity, right.cxxArithIdentity, right.isExplicitMove, left.isExplicitMove,
            left.hasSourceType && left.sourceType.get().IsCxxNullptrT,
            right.hasSourceType && right.sourceType.get().IsCxxNullptrT,
            false, left.cxxPointeeConst, left.cxxObjectCv, right.cxxObjectCv);

        // ICP4: the class operand's selected pointer conversion is the builtin path's operand.
        const bool classScalarSelected = ordering == nullptr
            && (spaceshipPointerOperand_ || spaceshipPointerRightOperand_);
        if (classScalarSelected)
        {
            auto installPointer = [](LLVMBackend::TypedValue& operand,
                                     const std::pair<llvm::Value*, LLVMBackend::TypeAndValue>& selected) {
                operand.value = selected.first;
                operand.isRvalue = true;
                operand.hasSourceType = true;
                operand.sourceType = selected.second;
                operand.sourceTypeName = selected.second.TypeName;
                operand.pointerDepth = selected.second.ValuePointerDepth();
                // SPINT: a scalar conversion result carries its own signedness.
                operand.isUnsigned = operand.pointerDepth == 0 && selected.second.IsUnsignedInteger() != -1;
            };
            if (spaceshipPointerOperand_ && spaceshipPointerRightOperand_)
            {
                installPointer(left, *spaceshipPointerOperand_);
                installPointer(right, *spaceshipPointerRightOperand_);
            }
            else
            {
                const auto& selected = spaceshipPointerOperand_
                    ? *spaceshipPointerOperand_ : *spaceshipPointerRightOperand_;
                LLVMBackend::TypedValue& side = left.value->getType()->isStructTy() ? left : right;
                installPointer(side, selected);
                // SPENUM: the enum operand that stays as-is compares at its backing type.
                LLVMBackend::TypedValue& other = &side == &left ? right : left;
                std::string backing = SpaceshipEnumPromotedName(compiler, other.sourceTypeName);
                if (backing.empty()) backing = ScopedEnumBackingName(compiler, other.sourceTypeName);
                if (!backing.empty())
                {
                    LLVMBackend::TypeAndValue backingType;
                    backingType.TypeName = backing;
                    other.isUnsigned = backingType.IsUnsignedInteger() != -1;
                }
            }
            spaceshipPointerOperand_.reset();
            spaceshipPointerRightOperand_.reset();
        }

        if (ordering == nullptr && !classScalarSelected
            && left.value != nullptr && right.value != nullptr)
        {
            const bool leftScoped = compiler->IsScopedEnumTypeName(left.sourceTypeName);
            const bool rightScoped = compiler->IsScopedEnumTypeName(right.sourceTypeName);
            const std::string leftEnum = SpaceshipEnumTypeName(compiler, left.sourceTypeName, leftScoped);
            const std::string rightEnum = SpaceshipEnumTypeName(compiler, right.sourceTypeName, rightScoped);
            if (!leftEnum.empty() || !rightEnum.empty())
            {
                const std::string leftPromoted = SpaceshipEnumPromotedName(compiler, left.sourceTypeName);
                const std::string rightPromoted = SpaceshipEnumPromotedName(compiler, right.sourceTypeName);
                const std::string leftScalar = leftPromoted.empty()
                    ? (!left.sourceTypeName.get().empty() ? left.sourceTypeName.get()
                        : ScalarTypeNameForValue(left.value->getType())) : leftPromoted;
                const std::string rightScalar = rightPromoted.empty()
                    ? (!right.sourceTypeName.get().empty() ? right.sourceTypeName.get()
                        : ScalarTypeNameForValue(right.value->getType())) : rightPromoted;
                const bool bothEnums = !leftEnum.empty() && !rightEnum.empty();
                const bool sameEnum = bothEnums && leftEnum == rightEnum;
                bool compatible = leftScoped || rightScoped
                    ? sameEnum
                    : ((!bothEnums || sameEnum)
                        && (SpaceshipEnumScalarCompatible(compiler, leftScalar, rightScalar,
                                left.sourceTypeName, right.sourceTypeName)
                            || (!bothEnums && SpaceshipFixedEnumConstantOperand(compiler,
                                left.sourceTypeName, right.sourceTypeName,
                                leftEnum.empty() ? left.value : right.value))));
                if (!compatible)
                {
                    auto diagnosticOperandName = [&](const LLVMBackend::TypedValue& operand,
                                                     CFlatParser::ShiftExpressionContext* expression) {
                        if (!operand.sourceTypeName.empty()) return operand.sourceTypeName.get();
                        auto* postfix = SolePostfixExpressionShape(expression);
                        if (postfix != nullptr && postfix->children.size() == 1
                            && postfix->primaryExpression() != nullptr
                            && postfix->primaryExpression()->Constant() != nullptr)
                        {
                            const std::string literalType = LLVMBackend::LiteralIdentityForOverload(
                                postfix->primaryExpression()->Constant()->getText());
                            if (!literalType.empty()) return literalType;
                        }
                        return operand.value != nullptr
                            ? ScalarTypeNameForValue(operand.value->getType()) : std::string();
                    };
                    const std::string lhsName = diagnosticOperandName(left, operands[0]);
                    const std::string rhsName = diagnosticOperandName(right, operands[1]);
                    LogErrorContext(ctx, std::format(
                        "invalid operands to '<=>': '{}' and '{}'", lhsName, rhsName));
                    return {};
                }
            }
        }

        LLVMBackend::TypedValue result;
        if (ordering != nullptr)
        {
            if (lastRewriteWasReversed_)
            {
                llvm::Value* value = ordering;
                while (value->getType()->isStructTy() || value->getType()->isArrayTy())
                {
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(value->getType()))
                    {
                        if (st->getNumElements() != 1) break;
                    }
                    else if (llvm::cast<llvm::ArrayType>(value->getType())->getNumElements() != 1)
                        break;
                    value = compiler->builder->CreateExtractValue(value, { 0 }, "spaceship.reverse.value");
                }
                if (value->getType()->isIntegerTy())
                {
                    auto* less = compiler->builder->CreateICmpEQ(value,
                        llvm::ConstantInt::getSigned(value->getType(), -1), "spaceship.reverse.less");
                    auto* greater = compiler->builder->CreateICmpEQ(value,
                        llvm::ConstantInt::get(value->getType(), 1), "spaceship.reverse.greater");
                    value = compiler->builder->CreateSelect(less,
                        llvm::ConstantInt::get(value->getType(), 1),
                        compiler->builder->CreateSelect(greater,
                            llvm::ConstantInt::getSigned(value->getType(), -1), value,
                            "spaceship.reverse.gt"), "spaceship.reverse.lt");
                    // The mirrored code keeps the operator's category shape for the caller.
                    if (llvm::Value* wrapped = WrapOrderingCodeLike(*compiler->builder, value,
                                                                    ordering->getType()))
                        ordering = wrapped;
                }
            }
            // A C++ operator<=> returns its code as a bare i8 ABI value; the category is the struct.
            if (ordering->getType()->isIntegerTy() && IsOrderingCategoryName(
                    compiler->lastCallReturnType.Rare.get().DiagnosticTypeName.empty()
                        ? compiler->lastCallReturnType.TypeName
                        : compiler->lastCallReturnType.Rare.get().DiagnosticTypeName))
            {
                const std::string category = compiler->lastCallReturnType.Rare.get().DiagnosticTypeName.empty()
                    ? compiler->lastCallReturnType.TypeName
                    : compiler->lastCallReturnType.Rare.get().DiagnosticTypeName;
                if (llvm::StructType* shape = OrderingCategoryStruct(compiler, category))
                    if (llvm::Value* wrapped = WrapOrderingCodeLike(*compiler->builder, ordering, shape))
                        ordering = wrapped;
            }
            result.value = ordering;
            result.isRvalue = true;
            result.sourceTypeName = compiler->lastCallReturnType.Rare.get().DiagnosticTypeName.empty()
                ? compiler->lastCallReturnType.TypeName
                : compiler->lastCallReturnType.Rare.get().DiagnosticTypeName;
            result.sourceType = compiler->lastCallReturnType;
            if (!compiler->lastCallReturnType.Rare.get().DiagnosticTypeName.empty())
                result.sourceType.mut().TypeName = compiler->lastCallReturnType.Rare.get().DiagnosticTypeName;
            result.hasSourceType = !result.sourceTypeName.empty();
            return result;
        }

        const std::string orderingType = (left.value != nullptr && left.value->getType()->isFloatingPointTy())
            || (right.value != nullptr && right.value->getType()->isFloatingPointTy())
            ? "std.partial_ordering" : "std.strong_ordering";
        if (!OrderingCategoryAvailable(compiler, orderingType))
        {
            LogErrorContext(ctx, "'<=>' needs import \"compare\"");
            return {};
        }
        if (left.value == nullptr || right.value == nullptr)
        {
            LogErrorContext(ctx, "no builtin '<=>' is defined for these operands");
            return {};
        }

        llvm::Value* lhs = left.value;
        llvm::Value* rhs = right.value;
        llvm::Value* less = nullptr;
        llvm::Value* greater = nullptr;
        llvm::Value* unordered = nullptr;
        bool commonUnsigned = false;
        const bool pointerOperands = lhs->getType()->isPointerTy() && rhs->getType()->isPointerTy();
        if (lhs->getType()->isIntegerTy() || lhs->getType()->isFloatingPointTy())
        {
            if (!(rhs->getType()->isIntegerTy() || rhs->getType()->isFloatingPointTy()))
            {
                LogErrorContext(ctx, "no builtin '<=>' is defined for these operands");
                return {};
            }
            const bool lhsFloat = lhs->getType()->isFloatingPointTy();
            const bool rhsFloat = rhs->getType()->isFloatingPointTy();
            if (lhsFloat || rhsFloat)
            {
                llvm::Type* common = lhsFloat ? lhs->getType() : rhs->getType();
                if (lhsFloat && rhsFloat
                    && rhs->getType()->getScalarSizeInBits() > lhs->getType()->getScalarSizeInBits())
                    common = rhs->getType();
                lhs = compiler->Upconvert(lhs, common, left.isUnsigned);
                rhs = compiler->Upconvert(rhs, common, right.isUnsigned);
                less = compiler->builder->CreateFCmpOLT(lhs, rhs, "spaceship.lt");
                greater = compiler->builder->CreateFCmpOGT(lhs, rhs, "spaceship.gt");
                unordered = compiler->builder->CreateFCmpUNO(lhs, rhs, "spaceship.unordered");
            }
            else
            {
                unsigned lhsBits = lhs->getType()->getIntegerBitWidth();
                unsigned rhsBits = rhs->getType()->getIntegerBitWidth();
                bool lhsUnsigned = left.isUnsigned;
                bool rhsUnsigned = right.isUnsigned;
                const bool unsignedNarrowEnum = SpaceshipUnsignedNarrowEnum(
                    compiler, left.sourceTypeName)
                    || SpaceshipUnsignedNarrowEnum(compiler, right.sourceTypeName);
                if (lhsBits < 32) { lhs = compiler->Upconvert(lhs, compiler->builder->getInt32Ty(), lhsUnsigned); lhsBits = 32; lhsUnsigned = false; }
                if (rhsBits < 32) { rhs = compiler->Upconvert(rhs, compiler->builder->getInt32Ty(), rhsUnsigned); rhsBits = 32; rhsUnsigned = false; }
                unsigned commonBits = std::max(lhsBits, rhsBits);
                // A constant whose value the unsigned type represents is not narrowing (C++
                // [dcl.init.list]), so `1 <=> u` compares as unsigned.
                auto representableConstant = [](llvm::Value* value) {
                    auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value);
                    return constant != nullptr && !constant->isNegative();
                };
                if (lhsUnsigned == rhsUnsigned)
                    commonUnsigned = lhsUnsigned;
                else if (lhsUnsigned)
                {
                    if (lhsBits >= rhsBits)
                    {
                        if (!unsignedNarrowEnum && !representableConstant(rhs))
                        {
                            LogErrorContext(ctx, "builtin '<=>' would narrow a signed operand to unsigned");
                            return {};
                        }
                        commonUnsigned = true;
                    }
                }
                else
                {
                    if (rhsBits >= lhsBits)
                    {
                        if (!unsignedNarrowEnum && !representableConstant(lhs))
                        {
                            LogErrorContext(ctx, "builtin '<=>' would narrow a signed operand to unsigned");
                            return {};
                        }
                        commonUnsigned = true;
                    }
                }
                llvm::Type* common = llvm::IntegerType::get(*compiler->context, commonBits);
                lhs = compiler->Upconvert(lhs, common, lhsUnsigned);
                rhs = compiler->Upconvert(rhs, common, rhsUnsigned);
                less = commonUnsigned ? compiler->builder->CreateICmpULT(lhs, rhs, "spaceship.lt")
                                      : compiler->builder->CreateICmpSLT(lhs, rhs, "spaceship.lt");
                greater = commonUnsigned ? compiler->builder->CreateICmpUGT(lhs, rhs, "spaceship.gt")
                                         : compiler->builder->CreateICmpSGT(lhs, rhs, "spaceship.gt");
            }
        }
        else if (pointerOperands)
        {
            // C++ needs a composite pointer type: the same pointee, a void* side, or a class
            // pointer to its base. A bare nullptr is nullptr_t, not a pointer; `(int*)nullptr` is.
            const LLVMBackend::TypeAndValue lhsType = InferTernaryArmType(left);
            const LLVMBackend::TypeAndValue rhsType = InferTernaryArmType(right);
            const std::string lhsPointee = compiler->ResolveTypeAlias(lhsType.TypeName);
            const std::string rhsPointee = compiler->ResolveTypeAlias(rhsType.TypeName);
            const int lhsDepth = lhsType.ValuePointerDepth();
            const int rhsDepth = rhsType.ValuePointerDepth();
            const bool nullOperand = IsNullptrTypedExpressionTree(operands[0])
                || IsNullptrTypedExpressionTree(operands[1])
                || (left.hasSourceType && left.sourceType.get().IsCxxNullptrT)
                || (right.hasSourceType && right.sourceType.get().IsCxxNullptrT);
            const bool composite = !nullOperand && lhsDepth > 0 && rhsDepth > 0
                && ((lhsDepth == rhsDepth
                     && (LLVMBackend::CanonicalPointeeTypeName(lhsPointee)
                             == LLVMBackend::CanonicalPointeeTypeName(rhsPointee)
                         || (lhsDepth == 1 && (compiler->IsCxxBaseOf(lhsPointee, rhsPointee)
                                               || compiler->IsCxxBaseOf(rhsPointee, lhsPointee)))))
                    || (lhsDepth == 1 && lhsPointee == "void")
                    || (rhsDepth == 1 && rhsPointee == "void"));
            if (!composite)
            {
                LogErrorContext(ctx, std::format(
                    "builtin '<=>' needs pointers to the same type or void*, not '{}' and '{}'",
                    SpellType(*compiler, lhsType), SpellType(*compiler, rhsType)));
                return {};
            }
            // Derived-to-base first, so both addresses name the same subobject (C++ composite type).
            if (lhsDepth == 1 && rhsDepth == 1 && lhsPointee != rhsPointee)
            {
                bool refused = false;
                if (compiler->IsCxxBaseOf(rhsPointee, lhsPointee))
                    lhs = compiler->LowerCxxPointerToBase(lhsPointee, rhsPointee, false, lhs,
                        SpellType(*compiler, lhsType), SpellType(*compiler, rhsType),
                        "the '<=>' comparison", &refused);
                else if (compiler->IsCxxBaseOf(lhsPointee, rhsPointee))
                    rhs = compiler->LowerCxxPointerToBase(rhsPointee, lhsPointee, false, rhs,
                        SpellType(*compiler, rhsType), SpellType(*compiler, lhsType),
                        "the '<=>' comparison", &refused);
                if (refused) return {};
            }
            less = compiler->builder->CreateICmpULT(lhs, rhs, "spaceship.lt");
            greater = compiler->builder->CreateICmpUGT(lhs, rhs, "spaceship.gt");
        }
        else
        {
            LogErrorContext(ctx, "no builtin '<=>' is defined for these operands");
            return {};
        }

        llvm::Value* code = BuildSpaceshipOrdering(compiler, *compiler->builder, *compiler->context,
                                                   less, greater, unordered, orderingType);
        result.value = code;
        result.isRvalue = true;
        result.sourceTypeName = orderingType;
        result.sourceType.mut().TypeName = orderingType;
        result.sourceType.mut().Rare.mut().DiagnosticTypeName = orderingType;
        result.hasSourceType = true;
        compiler->lastCallReturnType = result.sourceType;
        return result;
}

std::string MainListener::TryGetSimpleIdentifier(antlr4::ParserRuleContext* ctx) {
        if (!ctx) return "";
        auto& children = ctx->children;
        if (children.size() == 1)
        {
            if (auto* term = TreeAs<antlr4::tree::TerminalNode>(children[0]))
            {
                if (term->getSymbol()->getType() == CFlatLexer::Identifier)
                    return term->getText();
            }
            if (auto* child = TreeAs<antlr4::ParserRuleContext>(children[0]))
                return TryGetSimpleIdentifier(child);
        }
        return "";
    }

llvm::Function* MainListener::FindStreamMethodFn(LLVMBackend* compiler, const std::string& methodName) {
        auto it = compiler->functionTable.find(methodName);
        if (it == compiler->functionTable.end()) return nullptr;
        for (const auto& sym : it->second)
        {
            if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == "stream")
                return sym.Function;
        }
        return nullptr;
    }

void MainListener::EmitProgramToStreamWire(const std::string& progName,
        llvm::Value* progStorage, llvm::Value* streamStorage,
        antlr4::ParserRuleContext* ctx) {
        auto* compiler = Compiler(ctx);
        auto* i8PtrTy  = cflat_llvm::PointerTo(compiler->builder->getInt8Ty());

        auto* writeBytesFn = FindStreamMethodFn(compiler, "write_bytes");
        if (!writeBytesFn)
        {
            LogErrorContext(ctx, "stream::write_bytes not found - import \"stream.cb\" before using >>.");
            return;
        }

        // Create/reuse __stream_write_shim(char* data, i32 len, i8* env) - casts env to stream*, calls write_bytes.
        // Env is the trailing param (closure ABI is env-last). The hook is non-owning: printf passes a
        // thread-local buffer; the shim copies it via write_bytes.
        llvm::Function* shim = compiler->module->getFunction("__stream_write_shim");
        if (!shim)
        {
            auto* charPtrTy = i8PtrTy;  // char* and i8* are the same in LLVM
            auto* i32Ty     = llvm::Type::getInt32Ty(*compiler->context);
            auto* shimTy    = llvm::FunctionType::get(
                compiler->builder->getVoidTy(), {charPtrTy, i32Ty, i8PtrTy}, false);
            shim = llvm::Function::Create(shimTy, llvm::Function::InternalLinkage,
                "__stream_write_shim", *compiler->module);
            auto* bb = llvm::BasicBlock::Create(*compiler->context, "entry", shim);
            llvm::IRBuilder<> b(bb);
            auto* streamTy = compiler->GetDataStructureType("stream");
            auto* selfPtr  = b.CreateBitCast(shim->getArg(2), cflat_llvm::PointerTo(streamTy), "stream_self");
            b.CreateCall(writeBytesFn->getFunctionType(), writeBytesFn,
                {selfPtr, shim->getArg(0), shim->getArg(1)});
            b.CreateRetVoid();
        }

        // Build fat closure {shim_i8*, stream_i8*} and store into prog.onStdout.
        auto* shimI8 = compiler->builder->CreateBitCast(shim, i8PtrTy, "write_shim_i8");
        auto* envI8  = compiler->builder->CreateBitCast(streamStorage, i8PtrTy, "stream_env_i8");
        auto* fatTy  = compiler->GetClosureFatPtrType();
        llvm::Value* fat = llvm::UndefValue::get(fatTy);
        fat = compiler->builder->CreateInsertValue(fat, shimI8, {0u});
        fat = compiler->builder->CreateInsertValue(fat, envI8,  {1u});

        auto& pd  = compiler->programTable[progName];
        auto* gep = compiler->builder->CreateStructGEP(
            pd.StructType, progStorage, pd.OnStdoutFieldIndex, "on_stdout_gep");
        compiler->builder->CreateStore(fat, gep);

        // Also store the stream pointer into _out so programs can call _out.write_bytes() directly.
        if (pd.OutFieldIndex != (unsigned)-1)
        {
            auto* outGep = compiler->builder->CreateStructGEP(
                pd.StructType, progStorage, pd.OutFieldIndex, "out_gep");
            compiler->builder->CreateStore(streamStorage, outGep);
        }
    }

void MainListener::EmitStreamToProgramWire(llvm::Value* streamStorage,
        const std::string& progName, llvm::Value* progStorage,
        antlr4::ParserRuleContext* ctx) {
        auto* compiler = Compiler(ctx);
        auto* i8PtrTy  = cflat_llvm::PointerTo(compiler->builder->getInt8Ty());

        auto* readFn = FindStreamMethodFn(compiler, "read");
        if (!readFn)
        {
            LogErrorContext(ctx, "stream::read not found - import \"stream.cb\" before using >>.");
            return;
        }

        // Create/reuse __stream_read_shim(i8* env) -> char* - casts env to stream*, calls read.
        llvm::Function* shim = compiler->module->getFunction("__stream_read_shim");
        if (!shim)
        {
            auto* charPtrTy = i8PtrTy;
            auto* shimTy    = llvm::FunctionType::get(charPtrTy, {i8PtrTy}, false);
            shim = llvm::Function::Create(shimTy, llvm::Function::InternalLinkage,
                "__stream_read_shim", *compiler->module);
            auto* bb = llvm::BasicBlock::Create(*compiler->context, "entry", shim);
            llvm::IRBuilder<> b(bb);
            auto* streamTy = compiler->GetDataStructureType("stream");
            auto* selfPtr  = b.CreateBitCast(shim->getArg(0), cflat_llvm::PointerTo(streamTy), "stream_self");
            auto* result   = b.CreateCall(readFn->getFunctionType(), readFn, {selfPtr}, "line");
            b.CreateRet(result);
        }

        auto* shimI8 = compiler->builder->CreateBitCast(shim, i8PtrTy, "read_shim_i8");
        auto* envI8  = compiler->builder->CreateBitCast(streamStorage, i8PtrTy, "stream_env_i8");
        auto* fatTy  = compiler->GetClosureFatPtrType();
        llvm::Value* fat = llvm::UndefValue::get(fatTy);
        fat = compiler->builder->CreateInsertValue(fat, shimI8, {0u});
        fat = compiler->builder->CreateInsertValue(fat, envI8,  {1u});

        auto& pd  = compiler->programTable[progName];
        auto* gep = compiler->builder->CreateStructGEP(
            pd.StructType, progStorage, pd.OnStdinFieldIndex, "on_stdin_gep");
        compiler->builder->CreateStore(fat, gep);

        // Wire return_buffer: when the consumer is done with a buffer, return it to the pool.
        auto* returnFn = FindStreamMethodFn(compiler, "return_buffer");
        if (returnFn)
        {
            // Create/reuse __stream_return_buffer_shim(char* buf, i8* env) - calls stream.return_buffer.
            // Env is the trailing param (closure ABI is env-last).
            llvm::Function* returnShim = compiler->module->getFunction("__stream_return_buffer_shim");
            if (!returnShim)
            {
                auto* charPtrTy = i8PtrTy;
                auto* shimTy    = llvm::FunctionType::get(
                    compiler->builder->getVoidTy(), {charPtrTy, i8PtrTy}, false);
                returnShim = llvm::Function::Create(shimTy, llvm::Function::InternalLinkage,
                    "__stream_return_buffer_shim", *compiler->module);
                auto* bb = llvm::BasicBlock::Create(*compiler->context, "entry", returnShim);
                llvm::IRBuilder<> b(bb);
                auto* streamTy = compiler->GetDataStructureType("stream");
                auto* selfPtr  = b.CreateBitCast(returnShim->getArg(1), cflat_llvm::PointerTo(streamTy), "stream_self");
                b.CreateCall(returnFn->getFunctionType(), returnFn, {selfPtr, returnShim->getArg(0)});
                b.CreateRetVoid();
            }

            auto* returnShimI8 = compiler->builder->CreateBitCast(returnShim, i8PtrTy, "return_shim_i8");
            auto* returnEnvI8  = compiler->builder->CreateBitCast(streamStorage, i8PtrTy, "stream_env_i8_ret");
            llvm::Value* returnFat = llvm::UndefValue::get(fatTy);
            returnFat = compiler->builder->CreateInsertValue(returnFat, returnShimI8, {0u});
            returnFat = compiler->builder->CreateInsertValue(returnFat, returnEnvI8,  {1u});

            auto* retGep = compiler->builder->CreateStructGEP(
                pd.StructType, progStorage, pd.OnStdinReturnFieldIndex, "on_stdin_return_gep");
            compiler->builder->CreateStore(returnFat, retGep);
        }

        // Also store the stream pointer into _in so programs can call _in.read_buf() directly.
        if (pd.InStreamFieldIndex != (unsigned)-1)
        {
            auto* inGep = compiler->builder->CreateStructGEP(
                pd.StructType, progStorage, pd.InStreamFieldIndex, "in_gep");
            compiler->builder->CreateStore(streamStorage, inGep);
        }
    }

llvm::Value* MainListener::EmitArenaChannelShellAlloc(LLVMBackend* compiler) {
        const std::string channelType = ArenaChannelTypeName(*compiler);
        auto dsIt = compiler->dataStructures.find(channelType);
        if (dsIt == compiler->dataStructures.end()) return nullptr;
        auto* arenaTy    = dsIt->second.StructType;
        auto* arenaPtrTy = cflat_llvm::PointerTo(arenaTy);
        auto* ctorFn     = compiler->GetFunction(channelType);
        auto* mallocFn   = compiler->GetFunction("malloc");
        if (!ctorFn || !mallocFn) return llvm::Constant::getNullValue(arenaPtrTy);

        auto* arenaSize = compiler->GetTypeSizeBytes(arenaTy);
        auto* arenaRaw  = compiler->builder->CreateCall(
            mallocFn->getFunctionType(), mallocFn, {arenaSize}, "arena_shell_raw");
        auto* arenaPtr  = compiler->builder->CreateBitCast(arenaRaw, arenaPtrTy, "arena_shell_ptr");
        CallNoArgCtorInto(compiler, ctorFn, arenaPtr, "arena_shell_zero");
        return arenaPtr;
    }

void MainListener::EmitProgramToProgramArenaWire(const std::string& producerName, llvm::Value* producerStorage,
        const std::string& consumerName, llvm::Value* consumerStorage,
        antlr4::ParserRuleContext* ctx) {
        auto* compiler = Compiler(ctx);
        auto& producerPd = compiler->programTable[producerName];
        auto& consumerPd = compiler->programTable[consumerName];

        if (consumerPd.InboxArenaFieldIndex == (unsigned)-1 || producerPd.OutboxFieldIndex == (unsigned)-1)
        {
            LogErrorContext(ctx,
                "program-to-program '>>' requires arena_channel (import \"arena_channel.cb\").");
            return;
        }

        const std::string channelType = ArenaChannelTypeName(*compiler);
        auto dsIt = compiler->dataStructures.find(channelType);
        if (dsIt == compiler->dataStructures.end())
        {
            LogErrorContext(ctx, "arena_channel type not found for program '>>'.");
            return;
        }
        auto* arenaTy    = dsIt->second.StructType;
        auto* arenaPtrTy = cflat_llvm::PointerTo(arenaTy);

        // Select the no-arg init() overload (idempotent; init(int, i64) also exists).
        llvm::Function* initFn = nullptr;
        if (auto it = compiler->functionTable.find("init"); it != compiler->functionTable.end())
            for (const auto& sym : it->second)
                if (sym.Parameters.size() == 1 && sym.Parameters[0].TypeName == channelType)
                    { initFn = sym.Function; break; }

        if (!initFn)
        {
            LogErrorContext(ctx, "arena_channel init not found for program '>>'.");
            return;
        }

        // The consumer's inbox is a non-null shell allocated in its ctor. init() upgrades it to a
        // live ring (no-op if a previous `>>` already wired it - the fan-in case).
        auto* inboxGep = compiler->builder->CreateStructGEP(
            consumerPd.StructType, consumerStorage, consumerPd.InboxArenaFieldIndex, "inbox_gep");
        auto* inboxPtr = compiler->builder->CreateLoad(arenaPtrTy, inboxGep, "inbox_ptr");
        compiler->builder->CreateCall(initFn->getFunctionType(), initFn, {inboxPtr});

        // Rebind producer.outbox (its own self-loopback shell) to the consumer's live inbox.
        auto* outboxGep = compiler->builder->CreateStructGEP(
            producerPd.StructType, producerStorage, producerPd.OutboxFieldIndex, "outbox_gep");
        compiler->builder->CreateStore(inboxPtr, outboxGep);
    }

void MainListener::EmitProgramToProgramStreamWire(const std::string& producerName, llvm::Value* producerStorage,
        const std::string& consumerName, llvm::Value* consumerStorage,
        antlr4::ParserRuleContext* ctx) {
        auto* compiler = Compiler(ctx);
        auto streamDsIt = compiler->dataStructures.find("stream");
        if (streamDsIt == compiler->dataStructures.end()) return;  // stream.cb not imported - arena-only
        auto& streamDs = streamDsIt->second;

        auto* streamTy = streamDs.StructType;
        auto* ctorFn   = compiler->GetFunction("stream");
        auto* initFn   = FindStreamMethodFn(compiler, "init");
        if (!ctorFn || !initFn)
        {
            LogErrorContext(ctx, "stream ctor/init not found for program>>program piping - import \"stream.cb\".");
            return;
        }

        // Hidden stream local: alloca at entry, default-construct, init().
        auto* streamStorage = compiler->AllocaAtEntry(streamTy, nullptr, "pipe_stream");
        CallNoArgCtorInto(compiler, ctorFn, streamStorage, "pipe_stream_zero");
        compiler->builder->CreateCall(initFn->getFunctionType(), initFn, {streamStorage});

        // Mark _autoClose = true so the producer trampoline closes it after main() returns.
        unsigned autoCloseIdx = (unsigned)-1;
        const auto& fields = streamDs.StructFields;
        for (unsigned i = 0; i < fields.size(); ++i)
            if (fields[i].VariableName == "_autoClose") { autoCloseIdx = i; break; }
        if (autoCloseIdx != (unsigned)-1)
        {
            auto* acGep    = compiler->builder->CreateStructGEP(streamTy, streamStorage, autoCloseIdx, "autoclose_gep");
            auto* acElemTy = streamTy->getStructElementType(autoCloseIdx);
            compiler->builder->CreateStore(llvm::ConstantInt::get(acElemTy, 1), acGep);
        }

        // Register the hidden stream for scope-exit destruction (frees both buffers + the CVs).
        if (!compiler->stackNamedVariable.empty())
        {
            LLVMBackend::NamedVariable nv;
            nv.TypeAndValue.TypeName = "stream";
            nv.TypeAndValue.Pointer  = false;
            nv.Storage               = streamStorage;
            compiler->SetStackVariable(
                "__pipe_stream_" + std::to_string(compiler->pipeStreamCounter++), nv);
        }

        // Reuse the explicit-form wiring for both directions.
        EmitProgramToStreamWire(producerName, producerStorage, streamStorage, ctx);
        EmitStreamToProgramWire(streamStorage, consumerName, consumerStorage, ctx);
    }

bool MainListener::HasOperatorOverloadForFirstParam(const std::string& opName, const std::string& typeName) {
        auto* compiler = Compiler();
        if (compiler->IsCxxRecord(typeName)) compiler->EnsureCxxMemberProjected(typeName, opName);
        auto it = compiler->functionTable.find(opName);
        if (it == compiler->functionTable.end()) return false;
        for (const auto& sym : it->second)
            if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == typeName)
                return true;
        return false;
    }


/*
 * Syntactic category of a call argument for C++ reference binding (NamedVariable::CxxLvalueKind):
 * 1 = lvalue designator (name, field, element, `*p`, parenthesised lvalue, `?:` of two lvalues),
 * 2 = call (an lvalue only through a `T&` result), 3 = assignment (plain or compound; refused
 * by ruling 2026-09-27), 0 = anything else: unary/binary arithmetic, casts, `x++`, literals,
 * `move`, `?.`.
 */
int8_t MainListener::CxxArgumentLvalueKind(antlr4::tree::ParseTree* tree)
{
        while (tree != nullptr)
        {
            if (auto* a = RuleAs<CFlatParser::AssignmentExpressionContext>(tree))
            {
                if (HasAssignmentOperator(a)) return 3;
                if (a->conditionalExpression() == nullptr) return 0;
                tree = a->conditionalExpression();
                continue;
            }
            if (auto* c = RuleAs<CFlatParser::ConditionalExpressionContext>(tree))
            {
                if (c->children.size() == 1) { tree = operatorlevel::FirstOperand(c); continue; }
                if (c->expression() == nullptr || c->conditionalExpression() == nullptr) return 0;
                return CxxArgumentLvalueKind(c->expression()) == 1
                    && CxxArgumentLvalueKind(c->conditionalExpression()) == 1 ? 1 : 0;
            }
            if (auto* e = RuleAs<CFlatParser::ExpressionContext>(tree))
            {
                tree = e->assignmentExpression();
                continue;
            }
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(tree))
            {
                if (cast->unaryExpression() == nullptr) return 0;
                tree = cast->unaryExpression();
                continue;
            }
            if (auto* u = RuleAs<CFlatParser::UnaryExpressionContext>(tree))
            {
                if (u->postfixExpression() != nullptr && u->children.size() == 1)
                {
                    tree = u->postfixExpression();
                    continue;
                }
                return u->unaryOperator() != nullptr && u->children.size() == 2
                    && u->unaryOperator()->getText() == "*" ? 1 : 0;
            }
            if (auto* p = RuleAs<CFlatParser::PostfixExpressionContext>(tree))
            {
                if (p->children.size() == 1) { tree = p->primaryExpression(); continue; }
                const std::string last = p->children.back()->getText();
                if (last == "++" || last == "--") return 0;
                if (last == "]") return 1;
                if (last == ")")
                    return p->children.size() >= 3
                        && p->children[p->children.size() - 3]->getText() == "~" ? 0 : 2;
                // A member access: the nearest accessor token decides ('?.' yields a value).
                for (auto it = p->children.rbegin(); it != p->children.rend(); ++it)
                    if (TreeAs<antlr4::tree::TerminalNode>(*it) != nullptr)
                        return (*it)->getText() == "?." ? 0 : 1;
                return 0;
            }
            if (auto* pr = RuleAs<CFlatParser::PrimaryExpressionContext>(tree))
            {
                if (pr->genericIdentifier() != nullptr && pr->children.size() == 1) return 1;
                // A call argument `(a, b)` is a C++ comma expression: its category is the last operand's.
                if (auto* tuple = pr->tupleExpression(); tuple != nullptr
                    && (IsDirectCallArgument(tuple) || IsCallArgumentThroughParens(tuple)))
                {
                    tree = tuple->tupleConstructEntry().back()->assignmentExpression();
                    continue;
                }
                if (pr->expression() != nullptr && pr->children.size() == 3
                    && pr->children.front()->getText() == "(")
                {
                    tree = pr->expression();
                    continue;
                }
                return 0;
            }
            // logicalOr ... multiplicative: an lvalue only as a lone operand.
            auto* rule = TreeAs<antlr4::ParserRuleContext>(tree);
            if (rule == nullptr || rule->children.size() != 1) return 0;
            tree = rule->children.front();
        }
        return 0;
}

bool MainListener::ReportCxxConstPointerOperatorFailure(
        LLVMBackend* compiler, antlr4::ParserRuleContext* ctx,
        const std::string& sourceName,
        const std::vector<LLVMBackend::NamedVariable>& arguments,
        const std::string& op, const std::string& lhsCxxName,
        const std::string& rhsCxxName,
        bool lhsPointeeConst, bool rhsPointeeConst)
{
        // Same request shape as the failed one (an infix operator, no adlCall wrapper).
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            const auto& source = arguments[i].TypeAndValue;
            const bool pointerArgument = source.Pointer
                || (arguments[i].Primary != nullptr
                    && arguments[i].Primary->getType()->isPointerTy());
            const bool pointeeConst = source.PointeeConstBit()
                || (i == 0 ? lhsPointeeConst : rhsPointeeConst);
            if (!pointerArgument || !pointeeConst) continue;
            std::vector<LLVMBackend::NamedVariable> retry = arguments;
            retry[i].TypeAndValue.Pointer = true;
            if (retry[i].TypeAndValue.PointerDepth == 0)
                retry[i].TypeAndValue.PointerDepth = 1;
            retry[i].TypeAndValue.SetPointeeConstBit(false);
            std::string retryName, retryError;
            if (!compiler->RequestCxxFreeFunction(sourceName, {}, retry, retryName,
                                                  retryError, op, lhsCxxName,
                                                  rhsCxxName)
                || retryName.empty())
                continue;
            const std::string argumentName = compiler->CxxRefusalArgumentText(
                arguments[i], source.VariableName);
            const size_t argumentIndex = i + (lhsCxxName.empty() ? 0 : 1) + 1;
            LogErrorContext(ctx, compiler->CxxConstPointerArgumentError(
                argumentIndex, argumentName, {}, true));
            return true;
        }
        return false;
}

// A scalar `?:` operand's value PHI and its storage PHI over the same blocks: the storage names
// the selected arm (`d << (b ? k : j)` binds the C++ `T&` operand to it, clang).
static bool SelectedArmStoragePhi(llvm::Value* value, llvm::Value* storage)
{
        auto* valuePhi = llvm::dyn_cast_or_null<llvm::PHINode>(value);
        auto* storagePhi = llvm::dyn_cast_or_null<llvm::PHINode>(storage);
        if (valuePhi == nullptr || storagePhi == nullptr || valuePhi->getParent() != storagePhi->getParent()
            || valuePhi->getNumIncomingValues() != storagePhi->getNumIncomingValues())
            return false;
        for (unsigned i = 0; i < valuePhi->getNumIncomingValues(); ++i)
            if (valuePhi->getIncomingBlock(i) != storagePhi->getIncomingBlock(i)) return false;
        return true;
}

/*
 * `a << b` / `a >> b` with a C++ class on the left is a C++ expression, so C++ resolves it: a
 * generated `decltype(auto) w(A& p0, B p1) { return p0 << p1; }` sees the members, the free
 * operator templates (`operator<<(basic_ostream<char, T>&, const char*)`), ADL candidates and
 * derived-to-base conversions. A scalar lvalue read by `>>` is passed as `T &` so the extraction
 * lands in the CFlat variable. nullptr -> no wrapper; the caller falls back to CFlat's resolution.
 */
llvm::Value* MainListener::TryCxxInfixShift(CFlatParser::ShiftExpressionContext* ctx,
                                            const std::string& op,
                                            const ShiftOperand& lhs, const std::string& lhsClass,
                                            llvm::Value* lhsStorage,
                                            const ShiftOperand& rhs, const std::string& rhsClass,
                                            llvm::Value* rhsStorage)
{
        auto* compiler = Compiler(ctx);
        if ((lhs.value.value == nullptr && lhs.cxxName.empty())
            || (rhs.value.value == nullptr && rhs.cxxName.empty()))
            return nullptr;
        const std::string& owner = !lhs.cxxName.empty() ? lhs.cxxName : lhsClass;
        const std::string base = owner.substr(0, owner.find('$'));
        const size_t dot = base.rfind('.');
        const std::string sourceName = (dot == std::string::npos ? std::string()
                                        : base.substr(0, dot) + ".") + "operator" + op;
        auto operand = [&](const ShiftOperand& o, const std::string& cls, llvm::Value* storage) {
            LLVMBackend::NamedVariable arg;
            arg.Primary = o.value.value;
            arg.BaseType = o.value.value->getType();
            // `s << z` of an `auto z = 65;` (an i8 here) prints the int C++ reads. `s >> z` refuses the
            // i8, which would store a character; an i16 takes a number as before.
            if (op != ">>" || arg.BaseType->isIntegerTy(8)) arg.CxxArithIdentity = o.value.cxxArithIdentity;
            if (compiler->MaterializeCxxInt(arg)) return arg;
            arg.CxxArithIdentity.clear();
            const bool isClass = !cls.empty() && compiler->IsCxxRecord(cls);
            auto* literal = llvm::dyn_cast<llvm::ConstantInt>(o.value.value);
            if (isClass) arg.TypeAndValue.TypeName = cls;
            else if (literal != nullptr && o.named.Storage == nullptr && !o.literalType.empty())
            {
                // A CFlat literal is narrowed to its smallest type; C++ reads `42` as int.
                arg.TypeAndValue.TypeName = o.literalType;
                LLVMBackend::TypeAndValue declared;
                declared.TypeName = o.literalType;
                llvm::Type* literalTy = compiler->GetType(declared, nullptr, false);
                if (literalTy != nullptr && literalTy->isIntegerTy())
                {
                    arg.Primary = llvm::ConstantInt::get(literalTy, literal->getSExtValue(), true);
                    arg.BaseType = literalTy;
                }
            }
            else if (o.named.Storage != nullptr && !o.named.TypeAndValue.TypeName.empty())
                arg.TypeAndValue = o.named.TypeAndValue;
            else if (arg.BaseType->isPointerTy() && !o.value.sourceTypeName.empty())
            {
                // An unnamed pointer (`s.c_str()`, `(void*)p`): the declared pointee is the
                // source type name; the pointer level must survive or `char*` reads as `char`.
                arg.TypeAndValue.TypeName = o.value.sourceTypeName;
                arg.TypeAndValue.Pointer = true;
                arg.TypeAndValue.ElemPointer = o.value.elemPointer || o.value.pointerDepth > 1;
                const int resultDepth = arg.TypeAndValue.ValuePointerDepth();
                int sourceDepth = o.value.pointerDepth;
                if (sourceDepth == 0 && o.value.hasSourceType && o.value.sourceType.get().Pointer)
                    sourceDepth = o.value.sourceType.get().ValuePointerDepth();
                if (sourceDepth == 0) sourceDepth = resultDepth;
                uint32_t sourceMask = o.value.cxxPointeeConstMask;
                if (o.value.cxxPointeeConst) sourceMask |= 1u;
                arg.TypeAndValue.ConstMask |= LLVMBackend::TypeAndValue::RebasePointeeConstMask(
                    sourceMask, sourceDepth, resultDepth);
            }
            else arg.InferSourceTypeName = o.value.sourceTypeName;
            if (!isClass && o.named.Storage == nullptr)
            {
                arg.CxxArithIdentity = o.value.cxxArithIdentity;
                if (arg.CxxArithIdentity.empty())
                    arg.CxxArithIdentity = CxxLiteralOperandIdentity(o.expr);
            }
            arg.TypeAndValue.VariableName.clear();
            arg.Storage = o.value.isRvalue && isClass ? nullptr : storage;
            if (!isClass && o.named.Storage == nullptr
                && !(!o.value.isRvalue && SelectedArmStoragePhi(o.value.value, storage)))
                arg.Storage = nullptr;
            arg.IsRvalue = isClass && arg.Storage == nullptr;
            arg.CxxLvalueKind = o.expr != nullptr ? CxxArgumentLvalueKind(o.expr) : -1;
            // A scalar lvalue designator that is no simple name (`h.f`, `a[1]`, `*p`): its
            // address is the slot this expression loaded from.
            if (!isClass && arg.CxxLvalueKind == 1 && arg.Storage == nullptr)
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(arg.Primary))
                    arg.Storage = load->getPointerOperand();
            if (arg.IsRvalue)
            {
                auto* temp = compiler->CreateAlloca(arg.BaseType);
                compiler->CreateAssignment(arg.Primary, temp);
                arg.Storage = temp;
            }
            return arg;
        };
        std::vector<LLVMBackend::NamedVariable> args;
        if (lhs.cxxName.empty()) args.push_back(operand(lhs, lhsClass, lhsStorage));
        // A named right operand's type name is its pointee: `s << p` passes the pointer, not the class.
        const bool rhsIsPointer = rhs.named.TypeAndValue.ValuePointerDepth() == 1;
        if (rhs.cxxName.empty())
            args.push_back(operand(rhs, rhsIsPointer ? std::string() : rhsClass, rhsStorage));
        std::string registeredName;
        std::string error;
        if (!compiler->RequestCxxFreeFunction(sourceName, {}, args, registeredName, error, op,
                                              lhs.cxxName, rhs.cxxName)
            || registeredName.empty())
        {
            if (!lhs.cxxName.empty() || !rhs.cxxName.empty())
            {
                auto shown = [&](const ShiftOperand& o, const std::string& cls) {
                    if (!o.cxxName.empty()) return o.cxxName;
                    if (!cls.empty())
                        return SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = cls });
                    return std::string("value");
                };
                LogErrorContext(ctx, std::format("C++ expression '{} {} {}' could not be bound ({})",
                                                 shown(lhs, lhsClass), op, shown(rhs, rhsClass),
                                                 error));
                return nullptr;
            }
            // The operands were stripped of their names for the request; the diagnostic shows them.
            std::vector<LLVMBackend::NamedVariable> namedArgs = args;
            if (rhs.cxxName.empty()) namedArgs.back().TypeAndValue.VariableName = rhs.name;
            if (lhs.cxxName.empty()) namedArgs.front().TypeAndValue.VariableName = lhs.name;
            if (ReportCxxConstPointerOperatorFailure(
                    compiler, ctx, sourceName, namedArgs, op, lhs.cxxName, rhs.cxxName))
                return nullptr;
            /*
             * The wrapper hands C++ a scalar temporary as an rvalue. When the SAME operands bind
             * once that temporary is an lvalue, the refusal was a non-const `T&` parameter.
             */
            for (size_t i = 0; i < args.size(); ++i)
            {
                const auto& a = args[i];
                if (a.TypeAndValue.Pointer || compiler->IsCxxRecord(a.TypeAndValue.TypeName)
                    || a.BaseType == nullptr || !compiler->IsCxxRvalueReferenceArgument(a))
                    continue;
                std::vector<LLVMBackend::NamedVariable> retry = args;
                auto* slot = compiler->CreateAlloca(a.BaseType);
                compiler->CreateAssignment(a.Primary, slot);
                retry[i].Storage = slot;
                retry[i].IsRvalue = false;
                retry[i].Primary = compiler->builder->CreateLoad(a.BaseType, slot);
                retry[i].CxxLvalueKind = 1;
                std::string retryName, retryError;
                if (!compiler->RequestCxxFreeFunction(sourceName, {}, retry, retryName, retryError,
                                                      op, lhs.cxxName, rhs.cxxName)
                    || retryName.empty())
                    continue;
                LogErrorContext(ctx, std::format(
                    "parameter '{}' of '{}' is a non-const lvalue reference and cannot bind an "
                    "rvalue; pass an lvalue", i == 1 ? "right operand" : "left operand",
                    sourceName));
                return nullptr;
            }
            return nullptr;
        }
        FlushCallPostfix();
        return compiler->CreateOverloadedFunctionCall(registeredName, args, true);
}

MainListener::ShiftPairResult MainListener::ParseShiftPair(
    const ShiftOperand& lhs, const ShiftOperand& rhs, const std::string& op,
    CFlatParser::ShiftExpressionContext* ctx, ResultUse use, bool moreOperands) {
        auto* compiler = Compiler(ctx);
        // Every overloaded '<<' / '>>' spelling (native, C++, TryBinaryOperatorOverload) lowers below.
        OperatorCallReinitScope reinitScope(compiler, ctx);
        const auto& lv = lhs.value;
        const auto& rv = rhs.value;
        const auto& lhsNV = lhs.named;
        const auto& rhsNV = rhs.named;
        const std::string& lhsName = lhs.name;
        const std::string& rhsName = rhs.name;
        const std::string& lhsType = lhsNV.TypeAndValue.TypeName;
        const std::string& rhsType = rhsNV.TypeAndValue.TypeName;

        auto pipeResult = [&]() {
            ShiftPairResult result;
            result.value = rv;
            result.named = rhsNV;
            result.name = rhsName;
            return result;
        };

        if (op == ">>")
        {
            llvm::Value* lhsStorage = lhsNV.Storage != nullptr ? lhsNV.Storage : lv.receiverStorage;
            llvm::Value* rhsStorage = rhsNV.Storage != nullptr ? rhsNV.Storage : rv.receiverStorage;

            bool lhsIsProgram = !lhsType.empty() && compiler->programTable.count(lhsType) > 0;
            bool rhsIsProgram = !rhsType.empty() && compiler->programTable.count(rhsType) > 0;
            bool lhsIsStream  = lhsType == "stream";
            bool rhsIsStream  = rhsType == "stream";

            if (lhsIsProgram && rhsIsProgram && lhsStorage && rhsStorage)
            {
                EmitProgramToProgramStreamWire(lhsType, lhsStorage, rhsType, rhsStorage, ctx);

                auto& lpd = compiler->programTable[lhsType];
                auto& rpd = compiler->programTable[rhsType];
                auto* i32Ty = llvm::Type::getInt32Ty(*compiler->context);
                auto* lUseGEP = compiler->builder->CreateStructGEP(
                    lpd.StructType, lhsStorage, lpd.UseChannelFieldIndex, "l_usechannel_gep");
                auto* rUseGEP = compiler->builder->CreateStructGEP(
                    rpd.StructType, rhsStorage, rpd.UseChannelFieldIndex, "r_usechannel_gep");
                auto* lOn = compiler->builder->CreateICmpNE(
                    compiler->builder->CreateLoad(i32Ty, lUseGEP, "l_usechannel"),
                    llvm::ConstantInt::get(i32Ty, 0), "l_usechannel_on");
                auto* rOn = compiler->builder->CreateICmpNE(
                    compiler->builder->CreateLoad(i32Ty, rUseGEP, "r_usechannel"),
                    llvm::ConstantInt::get(i32Ty, 0), "r_usechannel_on");
                auto* bothOn = compiler->builder->CreateAnd(lOn, rOn, "usechannel_both");

                auto* curFn   = compiler->builder->GetInsertBlock()->getParent();
                auto* wireBB  = llvm::BasicBlock::Create(*compiler->context, "arena_wire", curFn);
                auto* afterBB = llvm::BasicBlock::Create(*compiler->context, "arena_after", curFn);
                compiler->builder->CreateCondBr(bothOn, wireBB, afterBB);

                compiler->builder->SetInsertPoint(wireBB);
                EmitProgramToProgramArenaWire(lhsType, lhsStorage, rhsType, rhsStorage, ctx);
                compiler->builder->CreateBr(afterBB);

                compiler->builder->SetInsertPoint(afterBB);
                return pipeResult();
            }
            if (lhsIsProgram && rhsIsStream && lhsStorage && rhsStorage)
            {
                EmitProgramToStreamWire(lhsType, lhsStorage, rhsStorage, ctx);
                return pipeResult();
            }
            if (lhsIsStream && rhsIsProgram && rhsStorage)
            {
                llvm::Value* streamPtr = lhsStorage;
                if (!streamPtr)
                {
                    auto* streamTy = compiler->GetDataStructureType("stream");
                    streamPtr = compiler->AllocaAtEntry(streamTy, nullptr, "stream_spill");
                    compiler->builder->CreateStore(lv.value, streamPtr);
                }
                EmitStreamToProgramWire(streamPtr, rhsType, rhsStorage, ctx);
                return pipeResult();
            }
            if (lhs.accumulated && (lhsIsProgram || rhsIsProgram || lhsIsStream || rhsIsStream))
            {
                LogErrorContext(ctx, "chained '>>' piping is not supported; split the statement");
                return {};
            }
        }

        if (op == ">>" || op == "<<")
        {
            // A non-final operator result is a temporary, not the declaration's sret slot (as `+`).
            CxxFoldSretScope resultSret(compiler, moreOperands);
            // A chained operand (the reference a previous `<<` returned) has no named variable;
            // its class comes from the loaded value.
            auto className = [&](const std::string& declared, llvm::Value* value) {
                if (!declared.empty()) return declared;
                auto* st = value != nullptr ? llvm::dyn_cast<llvm::StructType>(value->getType())
                                            : nullptr;
                return st != nullptr && !st->isLiteral() && st->hasName()
                    ? st->getName().str() : std::string();
            };
            const std::string lhsClass = className(lhsType, lv.value);
            const std::string rhsClass = className(rhsType, rv.value);
            // No operator matched: an incomplete C++ class operand has no layout to shift (clang:
            // invalid operands). Logs and returns true; the poison value is never shifted.
            auto refuseIncompleteShift = [&]() {
                for (llvm::Value* operand : {lv.value, rv.value})
                {
                    if (operand == nullptr || !compiler->IsNeverCompletedImportedRecord(operand->getType()))
                        continue;
                    std::string shown = SpellType(*compiler, LLVMBackend::TypeAndValue{
                        .TypeName = llvm::cast<llvm::StructType>(operand->getType())->getName().str() });
                    LogErrorContext(ctx, std::format("no operator '{}' for incomplete type '{}': its layout "
                        "is not available at this point, so it has no value to shift", op, shown));
                    return true;
                }
                return false;
            };
            if (!lhs.cxxName.empty() || !rhs.cxxName.empty()
                || (!lhsClass.empty() && compiler->IsCxxRecord(lhsClass))
                || (!rhsClass.empty() && compiler->IsCxxRecord(rhsClass)))
            {
                llvm::Value* lhsStorage = lhsNV.Storage != nullptr ? lhsNV.Storage
                                                                  : lv.receiverStorage;
                llvm::Value* rhsStorage = rhsNV.Storage != nullptr ? rhsNV.Storage
                                                                  : rv.receiverStorage;
                llvm::Value* overload = nullptr;
                const bool namedOperand = !lhs.cxxName.empty() || !rhs.cxxName.empty();
                // A written `move` operand spells the infix wrapper's parameter as `T&&`, which hides a
                // `const T&` operator's borrow from the diagnostic; the operator path sees the real one.
                const bool movedOperand = (rhs.value.isExplicitMove && rhs.cxxName.empty())
                    || (lhs.value.isExplicitMove && lhs.cxxName.empty());
                // An owned C++ prvalue lhs goes straight to the operator, as `+` does: the infix
                // wrapper forwards it as an rvalue and the operator's by-value parameter moves it.
                LLVMBackend::NamedVariable ownedLhsProbe;
                ownedLhsProbe.IsRvalue = true;
                ownedLhsProbe.Storage = lhsStorage;
                const bool ownedClassLhs = lv.isRvalue && lhs.cxxName.empty() && rhs.cxxName.empty()
                    && !lhsClass.empty() && compiler->IsCxxRecord(lhsClass) && lhsStorage != nullptr
                    && compiler->IsOwnedCxxPrvalueArgument(ownedLhsProbe,
                        compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = lhsClass }));
                const bool defaultMemberShift = op == "<<"
                    && IsSameTypeCastOfDefault(rhs.expr, rhsClass)
                    && !lhsClass.empty()
                    && HasOperatorOverloadForFirstParam("operator" + op, lhsClass);
                if ((namedOperand || (!lhsClass.empty() && compiler->IsCxxRecord(lhsClass)))
                    && !movedOperand && !ownedClassLhs)
                    if (!defaultMemberShift)
                        overload = TryCxxInfixShift(ctx, op, lhs, lhsClass, lhsStorage,
                                                    rhs, rhsClass, rhsStorage);
                if (namedOperand && overload == nullptr)
                {
                    refuseIncompleteShift();
                    return {};
                }
                if (overload == nullptr)
                    overload = TryBinaryOperatorOverload(
                        lv.value, op, rv.value, ctx, lv.elemType, rv.pointerDepth,
                        rv.elemPointer, lhsStorage, rhsStorage, false, true,
                        lv.isRvalue, rv.isRvalue, lv.sourceTypeName, rv.sourceTypeName,
                        lv.pointerDepth, lv.elemPointer, {}, {}, false,
                        rv.sourceCallerName, {}, false, {}, {},
                        rv.cxxPointeeConst, lv.cxxArithIdentity, rv.cxxArithIdentity, rv.isExplicitMove, lv.isExplicitMove,
                        lv.hasSourceType && lv.sourceType.get().IsCxxNullptrT,
                        rv.hasSourceType && rv.sourceType.get().IsCxxNullptrT,
                        false, lv.cxxPointeeConst, lv.cxxObjectCv, rv.cxxObjectCv,
                        false, false, nullptr,
                        op == "<<" && !defaultMemberShift ? nullptr : rhs.expr,
                        rv.bitfieldStorage);
                if (overload != nullptr)
                {
                    LLVMBackend::NamedVariable resultNV;
                    resultNV.Primary = overload;
                    resultNV.TypeAndValue = compiler->lastCallReturnType;
                    if (compiler->lastCxxRetValue_ == overload)
                        resultNV.Storage = compiler->lastCxxRetTemp_;
                    PrepareAliasCallResult(ctx, resultNV, false);
                    DiagnoseVoidResultConsumed(ctx, resultNV, use,
                                               std::format("'operator{}'", op));
                    ShiftPairResult result;
                    llvm::Value* carriedValue = nullptr;
                    llvm::Value* carriedStorage = nullptr;
                    bool carriedIsRvalue = false;
                    llvm::Type* carriedRefType = nullptr;
                    std::string carriedSourceType;
                    CarryCxxOperatorResult(ctx, overload, moreOperands, carriedValue,
                        carriedStorage, carriedIsRvalue, carriedRefType, carriedSourceType);
                    result.value = { carriedValue,
                        resultNV.TypeAndValue.IsUnsignedInteger() != -1 };
                    result.value.receiverStorage = carriedStorage;
                    result.value.isRvalue = carriedIsRvalue;
                    result.value.cxxRefValueType = carriedRefType;
                    result.value.sourceTypeName = carriedSourceType;
                    result.value.isAlias = resultNV.TypeAndValue.IsAlias;
                    result.named = resultNV;
                    return result;
                }
            }
            std::string opName = "operator" + op;
            // A call-result lhs has no declared type: its class comes from the loaded struct value.
            const std::string nativeLhsType = lhsType.empty() ? lhsClass : lhsType;
            const std::string nativeRhsType = rhsType.empty() ? rhsClass : rhsType;
            const bool loweredHolderLhs = compiler->IsLoweredCFlatOnlyStruct(nativeLhsType)
                && compiler->HasForeignNontrivialCxxField(nativeLhsType);
            const bool loweredHolderRhs = compiler->IsLoweredCFlatOnlyStruct(nativeRhsType)
                && compiler->HasForeignNontrivialCxxField(nativeRhsType);
            const bool uniqueHolderLhs = compiler->HasTypeAnnotation(nativeLhsType, "unique");
            auto callLoweredHolderShift = [&]() -> ShiftPairResult {
                FlushCallPostfix();
                llvm::Value* overload = TryBinaryOperatorOverload(
                    lv.value, op, rv.value, ctx, lv.elemType, rv.pointerDepth,
                    rv.elemPointer, lhsNV.Storage != nullptr ? lhsNV.Storage : lv.receiverStorage,
                    rhsNV.Storage != nullptr ? rhsNV.Storage : rv.receiverStorage,
                    true, true, lv.isRvalue, rv.isRvalue,
                    lv.sourceTypeName, rv.sourceTypeName,
                    lv.pointerDepth, lv.elemPointer,
                    lv.sourceCallerName, lv.sourceFieldName, lv.sourceIsElementAccess,
                    rv.sourceCallerName, rv.sourceFieldName, rv.sourceIsElementAccess,
                    lv.conditionalMoveSources, rv.conditionalMoveSources,
                    rv.cxxPointeeConst, lv.cxxArithIdentity, rv.cxxArithIdentity,
                    rv.isExplicitMove, lv.isExplicitMove,
                    lv.hasSourceType && lv.sourceType.get().IsCxxNullptrT,
                    rv.hasSourceType && rv.sourceType.get().IsCxxNullptrT,
                    false, lv.cxxPointeeConst, lv.cxxObjectCv, rv.cxxObjectCv,
                    false, false, nullptr, rhs.expr, rv.bitfieldStorage,
                    nullptr, {}, nullptr, {}, OperandVolatileMask(lv), OperandVolatileMask(rv));
                if (overload == nullptr) return {};
                LLVMBackend::NamedVariable resultNV;
                resultNV.Primary = overload;
                resultNV.TypeAndValue = compiler->lastCallReturnType;
                if (compiler->lastCxxRetValue_ == overload)
                    resultNV.Storage = compiler->lastCxxRetTemp_;
                PrepareAliasCallResult(ctx, resultNV, false);
                DiagnoseVoidResultConsumed(ctx, resultNV, use,
                                           std::format("'operator{}'", op));
                llvm::Value* carriedValue = nullptr;
                llvm::Value* carriedStorage = nullptr;
                bool carriedIsRvalue = false;
                llvm::Type* carriedRefType = nullptr;
                std::string carriedSourceType;
                CarryCxxOperatorResult(ctx, overload, moreOperands, carriedValue,
                    carriedStorage, carriedIsRvalue, carriedRefType, carriedSourceType);
                ShiftPairResult result;
                result.value = { carriedValue,
                    resultNV.TypeAndValue.IsUnsignedInteger() != -1 };
                result.value.receiverStorage = carriedStorage;
                result.value.isRvalue = carriedIsRvalue;
                result.value.cxxRefValueType = carriedRefType;
                result.value.sourceTypeName = carriedSourceType;
                result.value.isAlias = resultNV.TypeAndValue.IsAlias;
                result.named = resultNV;
                return result;
            };
            const bool scalarLhs = lv.value != nullptr
                && (lv.value->getType()->isIntegerTy() || lv.value->getType()->isFloatingPointTy());
            auto typeNamespace = [](const std::string& typeName) {
                const std::string base = typeName.substr(0, typeName.find('$'));
                const size_t dot = base.rfind('.');
                return dot == std::string::npos ? std::string() : base.substr(0, dot);
            };
            auto hasByValueRhsOperator = [&](const std::string& name) {
                auto found = compiler->functionTable.find(name);
                if (found == compiler->functionTable.end()) return false;
                return std::any_of(found->second.begin(), found->second.end(), [&](const auto& candidate) {
                    if (candidate.IsCxx || candidate.IsMethod || candidate.Parameters.size() != 2)
                        return false;
                    const auto& param = candidate.Parameters[1];
                    // `alias T` / `T*` bind the operand as they bind a call argument.
                    return (!param.Pointer || (param.PointerDepth <= 1 && !param.IsMove))
                        && !param.IsCxxRef() && !param.IsRvalueRef
                        && compiler->ResolveTypeAlias(param.TypeName)
                            == compiler->ResolveTypeAlias(nativeRhsType);
                });
            };
            const std::string namespacedRhsOperator = typeNamespace(nativeRhsType).empty()
                ? std::string() : typeNamespace(nativeRhsType) + "." + opName;
            const bool nativeScalarRhsOperator = scalarLhs && !loweredHolderRhs
                && !nativeRhsType.empty() && !compiler->IsCxxRecord(nativeRhsType)
                && compiler->IsDataStructure(nativeRhsType)
                && (hasByValueRhsOperator(opName)
                    || (!namespacedRhsOperator.empty() && hasByValueRhsOperator(namespacedRhsOperator)));
            if (scalarLhs && (loweredHolderRhs || nativeScalarRhsOperator))
                return callLoweredHolderShift();
            const std::string namespacedLhsOperator = typeNamespace(nativeLhsType).empty()
                ? std::string() : typeNamespace(nativeLhsType) + "." + opName;
            const bool hasGlobalLhsOperator = HasOperatorOverloadForFirstParam(opName, nativeLhsType);
            const bool hasNamespacedLhsOperator = !namespacedLhsOperator.empty()
                && HasOperatorOverloadForFirstParam(namespacedLhsOperator, nativeLhsType);
            if (!nativeLhsType.empty() && compiler->IsDataStructure(nativeLhsType)
                && (hasGlobalLhsOperator || hasNamespacedLhsOperator))
            {
                LLVMBackend::NamedVariable la;
                la.TypeAndValue = lhsNV.TypeAndValue;
                la.TypeAndValue.TypeName = nativeLhsType;
                la.TypeAndValue.VariableName = "";
                la.Primary      = lv.value;
                la.BaseType     = lv.value ? lv.value->getType() : nullptr;
                la.CallerName   = lhsName;
                // OPSELF: a by-pointer receiver binds an lvalue's own storage, and a temporary's one owned slot.
                const std::string selectedLhsName = hasGlobalLhsOperator ? opName : namespacedLhsOperator;
                const auto lhsSelectedByPointer = [&]() {
                    auto found = compiler->functionTable.find(selectedLhsName);
                    return found != compiler->functionTable.end()
                        && std::any_of(found->second.begin(), found->second.end(), [&](const auto& candidate) {
                            return !candidate.Parameters.empty()
                                && candidate.Parameters[0].TypeName == nativeLhsType
                                && candidate.Parameters[0].Pointer;
                        });
                };
                const bool lhsByPointerOperator = lv.pointerDepth == 0 && lhsSelectedByPointer();
                if (lhsByPointerOperator && !lv.isRvalue)
                    la.Storage = lv.receiverStorage;
                else if (lhsByPointerOperator && !compiler->IsCxxRecord(nativeLhsType))
                {
                    la.Storage = compiler->RegisterBorrowedOwningStructTemp(la, true);
                    la.TernaryTempAlreadyRegistered = la.Storage != nullptr;
                }
                LLVMBackend::NamedVariable ra;
                ra.TypeAndValue = rhsNV.TypeAndValue;
                ra.TypeAndValue.TypeName = rhsType.empty() ? rhsClass : rhsType;
                ra.TypeAndValue.VariableName = "";
                ra.Primary      = rv.value;
                ra.BaseType     = rv.value ? rv.value->getType() : nullptr;
                ra.CallerName   = rhsName;
                StampOverloadLiteralIdentity(ra, rhs.expr);
                llvm::Value* res = nullptr;
                if (loweredHolderLhs && !uniqueHolderLhs) return callLoweredHolderShift();
                else
                {
                    FlushCallPostfix();
                    const std::string& selectedName = hasGlobalLhsOperator
                        ? opName : namespacedLhsOperator;
                    res = compiler->CreateOverloadedNativeOperatorCall(selectedName, { la, ra }, op);
                }
                if (res == nullptr) return {};
                LLVMBackend::NamedVariable resultNV;
                resultNV.Primary = res;
                resultNV.TypeAndValue = compiler->lastCallReturnType;
                PrepareAliasCallResult(ctx, resultNV, false);
                DiagnoseVoidResultConsumed(ctx, resultNV, use, std::format("'operator{}'", op));
                ShiftPairResult result;
                result.value = { res, resultNV.TypeAndValue.IsUnsignedInteger() != -1 };
                result.value.receiverStorage = resultNV.Storage;
                result.value.cxxRefValueType = CxxReferenceResultType(ctx, resultNV, res);
                // By value, not alias: a temporary for the next operator of a chain, as `+` carries it.
                result.value.isRvalue = res->getType()->isStructTy() && !resultNV.TypeAndValue.IsAlias
                    && !resultNV.TypeAndValue.Pointer && !resultNV.TypeAndValue.IsCxxRef();
                result.named = resultNV;
                return result;
            }
            if (refuseIncompleteShift()) return {};
            // A native struct lhs with no operator of this name: refuse here, not in the verifier.
            if (!nativeLhsType.empty() && compiler->IsDataStructure(nativeLhsType)
                && !compiler->IsCxxRecord(nativeLhsType) && lv.value != nullptr
                && lv.value->getType()->isStructTy())
            {
                std::string shown = SpellType(*compiler,
                    LLVMBackend::TypeAndValue{ .TypeName = nativeLhsType });
                if (shown.empty()) shown = nativeLhsType;
                LogErrorContext(ctx, std::format("no operator '{}' for type '{}'", op, shown));
                return {};
            }
        }
        // A struct / array operand reaching the builtin shift has no operator: refuse here, not in the verifier.
        auto aggregateOperand = [](const LLVMBackend::TypedValue& operand) {
            // Only aggregates are refused here; scalars, pointers and vectors keep CreateOperation's diagnostics.
            return operand.value == nullptr || !operand.value->getType()->isAggregateType();
        };
        if (!aggregateOperand(lv) || !aggregateOperand(rv))
        {
            const bool lhsBad = !aggregateOperand(lv);
            const LLVMBackend::TypedValue& badOperand = lhsBad ? lv : rv;
            std::string badType = lhsBad ? lhsType : rhsType;
            if (badType.empty() && badOperand.value != nullptr)
                if (auto* st = llvm::dyn_cast<llvm::StructType>(badOperand.value->getType());
                    st != nullptr && st->hasName())
                    badType = st->getName().str();
            std::string shown = SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = badType });
            if (shown.empty()) shown = badType;
            LogErrorContext(ctx, std::format("no operator '{}' for type '{}'", op, shown));
            return {};
        }

        // C 6.5.7: the result is the promoted LEFT operand, so a sub-int unsigned left is a signed int.
        const bool leftPromotedUnsigned = lv.isUnsigned && lv.value != nullptr
            && lv.value->getType()->isIntegerTy() && lv.value->getType()->getIntegerBitWidth() >= 32;
        ShiftPairResult result;
        result.value = { compiler->CreateOperation(op, lv, rv, lv.isUnsigned, rv.isUnsigned),
                         leftPromotedUnsigned };
        std::string leftIdentity = CxxScalarOperandIdentity(
            compiler, lv.cxxArithIdentity, lv.sourceTypeName, lv.value);
        if (leftIdentity.empty()) leftIdentity = lhs.literalType;
        if (!leftIdentity.empty() && result.value.value != nullptr)
            result.value.cxxArithIdentity = ScalarArithmeticResultName(
                compiler, leftIdentity, {}, result.value.value->getType());
        // C 6.5.7: the count is ignored; the result is a narrow int only for a runtime narrow left operand.
        if (lv.value != nullptr && !llvm::isa<llvm::Constant>(lv.value))
            result.value.arithNarrowWidth = static_cast<uint8_t>(LLVMBackend::ArithOperandNarrowWidth(lv));
        return result;
    }

LLVMBackend::TypedValue MainListener::ParseShiftExpression(CFlatParser::ShiftExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        const auto nextCtxs = operatorlevel::Operands(ctx);
        if (nextCtxs.empty())
        {
            LogErrorContext(ctx, "Shift expression has no operands.");
            return {};
        }
        if (nextCtxs.size() == 1)
            return ParseOperatorLevel(nextCtxs[0], use);

        std::vector<std::string> operators;
        for (size_t i = 0; i < ctx->children.size(); ++i)
        {
            auto* term = TreeAs<antlr4::tree::TerminalNode>(ctx->children[i]);
            if (term == nullptr) continue;
            if (term->getText() == "<<")
            {
                operators.push_back("<<");
            }
            else if (term->getText() == ">" && i + 1 < ctx->children.size())
            {
                auto* next = TreeAs<antlr4::tree::TerminalNode>(ctx->children[i + 1]);
                if (next != nullptr && next->getText() == ">")
                {
                    operators.push_back(">>");
                    ++i;
                }
            }
        }
        if (operators.size() + 1 != nextCtxs.size())
        {
            LogErrorContext(ctx, "Shift expression has unexpected operator count.");
            return {};
        }

        auto* compiler = Compiler(ctx);
        auto lookup = [&](const std::string& name) {
            if (name.empty()) return LLVMBackend::NamedVariable{};
            auto named = compiler->GetLocalVariable(name);
            if (named.Storage == nullptr) named = compiler->GetGlobalVariableNV(name);
            return named;
        };

        auto literalTypeOf = [](antlr4::ParserRuleContext* operand, const LLVMBackend::TypedValue& v) {
            auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(v.value);
            if (constant == nullptr || operand == nullptr) return std::string();
            const std::string text = operand->getText();
            if (text.size() >= 3 && text.front() == '\'' && text.back() == '\'') return std::string("char");
            size_t i = !text.empty() && text[0] == '-' ? 1 : 0;
            if (i >= text.size() || !std::isdigit((unsigned char)text[i])) return std::string();
            for (; i < text.size(); ++i)
                if (!std::isalnum((unsigned char)text[i]) && text[i] != '_') return std::string();
            const int64_t value = constant->getSExtValue();
            return std::string(value >= INT32_MIN && value <= INT32_MAX ? "int" : "long");
        };
        // `std.cout` / `std.endl`: a dotted name in an imported C++ namespace that names no
        // CFlat variable or type. A function (template) name such as a manipulator is spelled
        // into the C++ expression too, where C++ deduces it against the stream.
        auto cxxNameOf = [&](antlr4::ParserRuleContext* operand) -> std::string {
            std::string text = operand != nullptr ? operand->getText() : std::string();
            const size_t lastDot = text.rfind('.');
            if (lastDot == std::string::npos || lastDot == 0 || lastDot + 1 == text.size())
                return {};
            for (size_t i = 0; i < text.size(); ++i)
            {
                const char c = text[i];
                const bool start = i == 0 || text[i - 1] == '.';
                if (c == '.' ? start : !(std::isalpha((unsigned char)c) || c == '_'
                                         || (!start && std::isdigit((unsigned char)c))))
                    return {};
            }
            if (!compiler->IsCxxNamespace(text.substr(0, text.find('.')))
                || !compiler->IsCxxNamespace(text.substr(0, lastDot)))
                return {};
            if (lookup(text).Storage != nullptr || compiler->IsDataStructure(text)) return {};
            return text;
        };
        // The parsed operand knows the variable it read (parameter, field, static, shadowing local);
        // a second lookup by name took a same-named global instead.
        auto namedOf = [&](const std::string& name, const LLVMBackend::TypedValue& v) {
            LLVMBackend::NamedVariable named;
            if (name.empty() || !v.hasSourceType) return named;
            named.TypeAndValue = v.sourceType;
            named.Storage = v.receiverStorage;
            named.CallerName = name;
            return named;
        };
        ShiftOperand lhs;
        lhs.cxxName = cxxNameOf(nextCtxs[0]);
        if (lhs.cxxName.empty())
        {
            lhs.value = ParseCxxFoldOperand(compiler, [&] {
                return ParseOperatorLevel(nextCtxs[0], ResultUse::Value);
            });
            NormalizeCxxReferenceOperand(ctx, lhs.value);
            lhs.name = TryGetSimpleIdentifier(nextCtxs[0]);
            lhs.named = namedOf(lhs.name, lhs.value);
            lhs.literalType = literalTypeOf(nextCtxs[0], lhs.value);
            lhs.expr = nextCtxs[0];
        }
        // CXXCALL: a `move x` left operand of a C++ class moves at its position, before the right
        // operand runs; the operator call takes the slot only for a by-value parameter.
        llvm::Value* earlyMoveStorage = nullptr;
        if (lhs.cxxName.empty() && lhs.value.isExplicitMove
            && !IsCxxInertCallArgument(nextCtxs[1]))
        {
            llvm::Value* storage = lhs.named.Storage != nullptr ? lhs.named.Storage : lhs.value.receiverStorage;
            auto* structType = lhs.value.value != nullptr
                ? llvm::dyn_cast<llvm::StructType>(lhs.value.value->getType()) : nullptr;
            const std::string cls = !lhs.named.TypeAndValue.TypeName.empty() ? lhs.named.TypeAndValue.TypeName
                : (structType != nullptr && structType->hasName() ? structType->getName().str() : std::string());
            if (storage != nullptr && !cls.empty() && !lhs.named.TypeAndValue.Pointer
                && compiler->IsCxxRecord(cls)
                && compiler->IsForeignNontrivialCxxReturnClass(compiler->ResolveTypeAlias(cls)))
            {
                LLVMBackend::NamedVariable early;
                early.Storage = storage;
                early.IsExplicitMove = true;
                early.TypeAndValue.TypeName = cls;
                if (compiler->EmitCxxEarlyArgumentCopy(early, cls, true, false, true)
                    && early.RarePtrs.get().CxxEarlyCopySlot != nullptr)
                {
                    earlyMoveStorage = storage;
                    compiler->cxxOperatorEarlyMoves_[storage] = early;
                }
            }
        }
        for (size_t i = 1; i < nextCtxs.size(); ++i)
        {
            ShiftOperand rhs;
            rhs.cxxName = cxxNameOf(nextCtxs[i]);
            if (rhs.cxxName.empty())
            {
                const bool cxxOperatorArgument = inCxxCallArgument_
                    || ((!lhs.cxxName.empty())
                        || IsCxxOperatorClassOperand(compiler, lhs.value.value,
                            lhs.value.sourceTypeName))
                        && SoleTernaryExpression(nextCtxs[i]) != nullptr;
                rhs.value = [&] {
                    CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                    return ParseCxxFoldOperand(compiler, [&] {
                        return ParseOperatorLevel(nextCtxs[i], ResultUse::Value);
                    });
                }();
                NormalizeCxxReferenceOperand(ctx, rhs.value);
                rhs.name = TryGetSimpleIdentifier(nextCtxs[i]);
                rhs.named = namedOf(rhs.name, rhs.value);
                rhs.literalType = literalTypeOf(nextCtxs[i], rhs.value);
                rhs.expr = nextCtxs[i];
            }
            // A bit-field beside a scalar is a promoted int operand (C 6.3.1.1p2, clang).
            if (lhs.cxxName.empty() && rhs.cxxName.empty())
            {
                if (i == 1)
                    PromoteBitfieldOperand(compiler, lhs.value, rhs.value.value, rhs.value.sourceTypeName);
                PromoteBitfieldOperand(compiler, rhs.value, lhs.value.value, lhs.value.sourceTypeName);
            }
            auto pair = ParseShiftPair(lhs, rhs, operators[i - 1], ctx,
                                       i + 1 == nextCtxs.size() ? use : ResultUse::Value,
                                       i + 1 < nextCtxs.size());
            if (earlyMoveStorage != nullptr) compiler->cxxOperatorEarlyMoves_.erase(earlyMoveStorage);
            earlyMoveStorage = nullptr;
            if (pair.value.value == nullptr) return {};
            lhs.value = pair.value;
            lhs.named = pair.named;
            lhs.name = pair.name;
            lhs.accumulated = true;
            lhs.expr = nullptr;
            lhs.cxxName.clear();
            lhs.literalType.clear();
            // The pair returned a reference: reload the referenced object so the next operand
            // operates on it, not on the pointer (a chained `a << b << c`).
            if (i + 1 < nextCtxs.size() && lhs.value.cxxRefValueType != nullptr)
            {
                NormalizeCxxReferenceOperand(ctx, lhs.value);
                lhs.value.isAlias = true;
                lhs.named = {};
                lhs.name.clear();
            }
        }
        return lhs.value;
    }

// void has no size: `p + n`, `n + p` and `p - q` on a void* are refused before any GEP or
// element-size query (LLVM would assert sizing an unsized type).
void MainListener::LogVoidPointerArithmetic(antlr4::ParserRuleContext* ctx) {
        LogErrorContext(ctx, "pointer arithmetic on 'void*' is not allowed - 'void' has no size; "
            "cast to a typed pointer such as 'u8*' first");
    }

// A thin `T[]` view has no pointer arithmetic: `v + n`, `v += n` and enum-typed steps are refused.
void MainListener::LogArrayViewArithmetic(antlr4::ParserRuleContext* ctx) {
        LogErrorContext(ctx, "pointer arithmetic is not allowed on an array-view 'T[]' - index it with 'a[i]' instead "
            "(the view spans a whole allocation; arithmetic would create an aliasing pointer the noalias contract forbids)");
    }

bool MainListener::IsOpaquePointee(antlr4::ParserRuleContext* ctx, llvm::Type* pointee) {
        if (pointee == nullptr || pointee->isVoidTy()) return false;
        Compiler(ctx)->TouchWaitingLayout(pointee);
        return Compiler(ctx)->IsNeverCompletedImportedRecord(pointee);
    }

void MainListener::LogOpaquePointeeArithmetic(antlr4::ParserRuleContext* ctx) {
        LogErrorContext(ctx, "pointer arithmetic on a pointer to an incomplete type is not allowed - "
            "its layout is not available at this point, so it has no size and no stride to step by");
    }

LLVMBackend::TypedValue MainListener::ParseAdditiveExpression(CFlatParser::AdditiveExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        const auto nextCtxs = operatorlevel::Operands(ctx);

        if (nextCtxs.size() == 1)
        {
            return ParseOperatorLevel(nextCtxs[0], use);
        }
        else if (nextCtxs.size() > 1)
        {
            // Clear lastCallReturnsOwned before each operand: a preceding owned operator+ result would
            // otherwise leave the flag set and mis-register the next plain-variable operand (double-free).
            Compiler(ctx)->lastCallReturnsOwned = false;
            auto lv = ParseCxxFoldOperand(Compiler(ctx), [&] {
                return ParseOperatorLevel(nextCtxs[0], ResultUse::Value);
            });
            if (IsNullptrTypedExpressionTree(nextCtxs[0]))
            {
                lv.hasSourceType = true;
                lv.sourceType.mut().IsCxxNullptrT = true;
            }
            NormalizeCxxReferenceOperand(ctx, lv);
            llvm::Value* lvalue = lv.value;
            LLVMBackend::TypedValue arithRunning = lv;
            bool lhsCxxBraceInvalidConstant = lv.cxxBraceInvalidConstant;
            llvm::Value* lhsStorage = lv.receiverStorage;
            bool lhsIsRvalue = lv.isRvalue;
            bool lhsIsAlias = lv.isAlias;
            LLVMBackend::TypeAndValue lhsAliasType = lv.sourceType;
            llvm::Type* lhsRefType = nullptr;
            std::string lhsSourceTypeName = lv.sourceTypeName;
            std::string lhsArithIdentity = lv.cxxArithIdentity;
            if (lhsArithIdentity.empty())
                lhsArithIdentity = CxxScalarOperandIdentity(
                    Compiler(ctx), {}, lv.sourceTypeName, lv.value);
            std::string lhsNativeArithmeticTypeName;
            std::string leftLiteralIdentity = inCxxCallArgument_
                ? CxxArithmeticLiteralIdentity(nextCtxs[0])
                : CxxLiteralOperandIdentity(nextCtxs[0]);
            bool lu = lv.isUnsigned;
            llvm::Type* elemType = lv.elemType;
            bool unsignedStorage = false;
            bool fixedArrayPointerArithmetic = false;
            bool pointerToArrayArithmetic = false;
            // A decayed 2-D flexible member is a pointer to its row: step and divide by the row.
            auto IsPointerToRow = [](const auto& operand) {
                return operand.hasSourceType && operand.sourceType.get().Pointer
                    && !operand.sourceType.get().Rare.get().ConstInnerDimensions.empty();
            };
            auto PointerRowType = [&](const auto& operand) {
                auto rowType = operand.sourceType.get();
                rowType.Pointer = false;
                rowType.ElemPointer = false;
                rowType.PointerDepth = 0;
                rowType.ConstArraySize = rowType.Rare.get().ConstInnerDimensions.front();
                rowType.Rare.mut().ConstInnerDimensions.erase(rowType.Rare.get().ConstInnerDimensions.begin());
                return Compiler(ctx)->GetType(rowType);
            };
            LLVMBackend::TypeAndValue pointerArithmeticSourceType = lv.sourceType.get();
            LLVMBackend::TypeAndValue operatorResultType;
            bool hasOperatorResultType = false;
            int pointerArithmeticDepth = lv.pointerDepth;
            bool hasPointerArithmeticResultType = false;
            bool hasPointerOperatorResultType = false;
            TrackOwnedStringOperatorResult(Compiler(ctx), lvalue);
            // String concat (+) only borrows its operands: a plain (non-move) string-returning
            // call leaves lastCallReturnsOwned false, so TrackOwnedStringOperatorResult skips it.
            // Register call-result string operands directly so they are freed at end-of-statement.
            RegisterBorrowedStringOperandTemp(Compiler(ctx), lvalue);

            for (size_t i = 1; i < nextCtxs.size(); i++)
            {
                hasOperatorResultType = false;
                Compiler(ctx)->lastCallReturnsOwned = false;
                auto parseRightOperand = [&] {
                    return ParseCxxFoldOperand(Compiler(ctx), [&] {
                        return ParseOperatorLevel(nextCtxs[i], ResultUse::Value);
                    });
                };
                const bool cxxOperatorArgument = inCxxCallArgument_
                    || (IsCxxOperatorClassOperand(Compiler(ctx), lvalue, lhsSourceTypeName)
                        && SoleTernaryExpression(nextCtxs[i]) != nullptr);
                auto rv = [&] {
                    CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                    LLVMBackend::TypedValue parsed;
                    if (ParseTreeContainsDefault(nextCtxs[i]))
                    {
                        CxxCallArgumentParseStateScope argumentState(Compiler(ctx));
                        parsed = parseRightOperand();
                        auto* temp = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                            Compiler(ctx)->lastCxxRetTemp_);
                        auto* resultType = llvm::dyn_cast_or_null<llvm::StructType>(
                            parsed.value != nullptr ? parsed.value->getType() : nullptr);
                        if (temp != nullptr && parsed.value == Compiler(ctx)->lastCxxRetValue_
                            && resultType != nullptr && resultType->hasName()
                            && Compiler(ctx)->IsForeignNontrivialCxxClass(resultType->getName().str())
                            && temp->getAllocatedType() == resultType)
                        {
                            parsed.receiverStorage = temp;
                            parsed.isRvalue = true;
                            LLVMBackend::NamedVariable tempProbe;
                            tempProbe.Primary = parsed.value;
                            tempProbe.Storage = temp;
                            tempProbe.BaseType = resultType;
                            tempProbe.TypeAndValue.TypeName = resultType->getName().str();
                            if (!Compiler(ctx)->IsOwnedTempValue(tempProbe))
                                Compiler(ctx)->RegisterOwnedStructTemp(temp,
                                    resultType->getName().str());
                        }
                    }
                    else
                        parsed = parseRightOperand();
                    if (IsNullptrTypedExpressionTree(nextCtxs[i]))
                    {
                        parsed.hasSourceType = true;
                        parsed.sourceType.mut().IsCxxNullptrT = true;
                    }
                    return parsed;
                }();
                NormalizeCxxReferenceOperand(ctx, rv);
                // A bit-field beside a scalar is a promoted int operand (C 6.3.1.1p2, clang).
                if (i == 1 && PromoteBitfieldOperand(Compiler(ctx), lv, rv.value, rv.sourceTypeName))
                {
                    lvalue = lv.value;
                    lu = lv.isUnsigned;
                    arithRunning = lv;
                    lhsSourceTypeName = lv.sourceTypeName;
                    lhsArithIdentity = lv.cxxArithIdentity;
                    lhsStorage = nullptr;
                    lhsIsRvalue = true;
                }
                PromoteBitfieldOperand(Compiler(ctx), rv, lvalue, lhsSourceTypeName);
                llvm::Value* rvalue = rv.value;
                bool ru = rv.isUnsigned;
                TrackOwnedStringOperatorResult(Compiler(ctx), rvalue);
                RegisterBorrowedStringOperandTemp(Compiler(ctx), rvalue);
                std::string op = ctx->children[i * 2 - 1]->getText();
                // `"n=" + 5` is pointer arithmetic: joined to a string or another C string it would read the
                // bytes past the text, so the offset is refused there (R5). A constant offset inside the literal stays legal.
                if (op == "+" && ((Compiler(ctx)->IsStringLiteralOffset(lvalue)
                        && (rvalue->getType()->isPointerTy() || rv.sourceType.get().TypeName == "string"))
                    || (Compiler(ctx)->IsStringLiteralOffset(rvalue)
                        && (lvalue->getType()->isPointerTy() || lhsSourceTypeName == "string"))))
                    LogErrorContext(ctx, "cannot concatenate a string literal plus an integer: '+' is pointer "
                        "arithmetic here, not concatenation; use \"n=\" + toString(5) or an interpolated string");
                const size_t operatorIndex = i * 2 - 1;
                bool isPointerDifference = false;
                // Set again only by the built-in arithmetic arm below.
                // A literal lhs keeps its own spelling identity (2.5f float, 2.5 double).
                const std::string leftArith = !leftLiteralIdentity.empty() ? leftLiteralIdentity : lhsArithIdentity;
                const std::string leftIdentity = !leftLiteralIdentity.empty() ? leftLiteralIdentity
                    : !lhsArithIdentity.empty() ? lhsArithIdentity : lhsSourceTypeName;
                const std::string leftNativeIdentity = !lhsNativeArithmeticTypeName.empty()
                    ? lhsNativeArithmeticTypeName
                    : !lhsSourceTypeName.empty() ? lhsSourceTypeName
                    : InferTernaryArmType(lv).TypeName;
                leftLiteralIdentity.clear();
                lhsArithIdentity.clear();

                // `"xyz" + n` / `n + "xyz"` / `"xyz" - n`: an untyped narrow literal (or a join of
                // them) beside an integer is C pointer arithmetic on a `(const char)*`.
                auto typeLiteralPointer = [&](LLVMBackend::TypedValue& operand, llvm::Value* value,
                                              llvm::Value* other) {
                    if (operand.elemType != nullptr || !operand.sourceType.get().TypeName.empty()
                        || !operand.sourceTypeName.empty() || value == nullptr || other == nullptr
                        || !value->getType()->isPointerTy() || !other->getType()->isIntegerTy()
                        || (!Compiler(ctx)->IsStringLiteralGlobal(value)
                            && !Compiler(ctx)->JoinIsCharPointer(value, true)))
                        return false;
                    operand.elemType = Compiler(ctx)->builder->getInt8Ty();
                    operand.sourceType = {};
                    operand.sourceType.mut().TypeName = "char";
                    operand.sourceType.mut().Pointer = true;
                    operand.sourceType.mut().ConstMask = 1;
                    operand.hasSourceType = true;
                    operand.pointerDepth = 1;
                    return true;
                };
                if (i == 1 && !hasPointerArithmeticResultType && (op == "+" || op == "-")
                    && typeLiteralPointer(lv, lvalue, rvalue))
                {
                    elemType = lv.elemType;
                    pointerArithmeticSourceType = lv.sourceType;
                    pointerArithmeticDepth = 1;
                }
                if (op == "+") typeLiteralPointer(rv, rvalue, lvalue);

                if (lvalue->getType()->isPointerTy() && rvalue->getType()->isPointerTy() && op == "-")
                {
                    isPointerDifference = true;
                    // ptr - ptr -> element count (C ptrdiff_t semantics)
                    if ((elemType && elemType->isVoidTy()) || (rv.elemType && rv.elemType->isVoidTy()))
                    {
                        LogVoidPointerArithmetic(ctx);
                        elemType = nullptr;
                    }
                    if (elemType && IsPointerToRow(rv))
                        elemType = PointerRowType(rv);
                    auto* i64Ty = Compiler(ctx)->builder->getInt64Ty();
                    auto* byteDiff = Compiler(ctx)->builder->CreateSub(
                        Compiler(ctx)->builder->CreatePtrToInt(lvalue, i64Ty),
                        Compiler(ctx)->builder->CreatePtrToInt(rvalue, i64Ty),
                        "ptrdiff");
                    if (elemType)
                    {
                        Compiler(ctx)->TouchWaitingLayout(elemType);
                        // A CFlat struct defined later in the file is unsized here: its size resolves
                        // at module end, as the GEP of `p + n` does. Never-completed shells still refuse.
                        const bool sizeDeferred = !elemType->isSized() && !IsOpaquePointee(ctx, elemType)
                            && Compiler(ctx)->IsDefinedLaterCFlatStruct(elemType);
                        // An unsized or zero-size element has no stride: dividing by it traps at run time.
                        if (!sizeDeferred
                            && (!elemType->isSized()
                                || Compiler(ctx)->module->getDataLayout().getTypeAllocSize(elemType) == 0))
                            LogErrorContext(ctx, "pointer difference: the element type has no size, "
                                                 "so there is no element count to divide by. Cast both "
                                                 "pointers to a typed pointer first.");
                        llvm::Value* elemSize = sizeDeferred
                            ? static_cast<llvm::Value*>(llvm::ConstantExpr::getSizeOf(elemType))
                            : Compiler(ctx)->GetTypeSizeBytes(elemType);
                        // The zero-size check for a deferred element runs once its body is set.
                        if (sizeDeferred && ctx != nullptr)
                            Compiler(ctx)->RecordDeferredPtrDiffElement(elemType, Compiler(ctx)->sourceFileName,
                                (size_t)ctx->getStart()->getLine(), (size_t)ctx->getStart()->getCharPositionInLine());
                        lvalue = Compiler(ctx)->builder->CreateSDiv(byteDiff, elemSize, "ptrdiff_elem");
                    }
                    else
                    {
                        lvalue = byteDiff;
                    }
                    elemType = nullptr;
                    fixedArrayPointerArithmetic = false;
                    hasPointerArithmeticResultType = false;
                    // ptrdiff_t is signed: the target long where long is 64-bit, else long long (i64).
                    lhsSourceTypeName = PtrdiffTypeName(Compiler(ctx));
                    lhsNativeArithmeticTypeName = lhsSourceTypeName;
                    // The difference is a ptrdiff_t prvalue: overload ranking and `auto` see its C identity.
                    lhsArithIdentity = lhsSourceTypeName;
                    lu = false;
                }
                else if (elemType && lvalue->getType()->isPointerTy()
                    && rvalue && rvalue->getType()->isIntegerTy()
                    && (op == "+" || op == "-")
                    && CxxImportedEnumKey(Compiler(ctx), rv.sourceTypeName,
                                          rv.pointerDepth, rvalue).empty())
                {
                    if (lv.isArrayView || rv.isArrayView)
                        LogArrayViewArithmetic(ctx);
                    // Pointer arithmetic: ptr + int / ptr - int -> GEP
                    if (elemType->isVoidTy())
                    {
                        LogVoidPointerArithmetic(ctx);
                        continue;
                    }
                    if (IsOpaquePointee(ctx, elemType))
                    {
                        LogOpaquePointeeArithmetic(ctx);
                        continue;
                    }
                    // Widen by the operand's own signedness before any negation: `p - u8` negates at 64 bits.
                    rvalue = Compiler(ctx)->Upconvert(rvalue, Compiler(ctx)->builder->getInt64Ty(), ru);
                    if (op == "-")
                        rvalue = Compiler(ctx)->builder->CreateNeg(rvalue, "neg");
                    pointerToArrayArithmetic = IsPointerToRow(lv);
                    if (pointerToArrayArithmetic)
                        elemType = PointerRowType(lv);
                    lvalue = Compiler(ctx)->CreateGEP(elemType, lvalue, rvalue, "ptrarith");
                    lhsStorage = nullptr;
                    lhsIsRvalue = true;
                    lhsIsAlias = false;
                    lhsAliasType = {};
                    lhsRefType = nullptr;
                    lhsNativeArithmeticTypeName.clear();
                    // A chained `1 + p + n` keeps the type the earlier step produced; only the
                    // first step on the original left operand reads lv.
                    const bool firstStepOnLeft = !hasPointerArithmeticResultType
                        && !hasPointerOperatorResultType;
                    hasPointerArithmeticResultType = true;
                    if (firstStepOnLeft)
                    {
                        pointerArithmeticSourceType = lv.sourceType;
                        pointerArithmeticDepth = lv.pointerDepth;
                    }
                    if (firstStepOnLeft && !fixedArrayPointerArithmetic && lv.hasSourceType
                        && !pointerToArrayArithmetic
                        && (lv.sourceType.get().ConstArraySize != 0
                            || !lv.sourceType.get().Rare.get().ConstInnerDimensions.empty())
                        && !lv.sourceType.get().IsArrayView)
                    {
                        fixedArrayPointerArithmetic = true;
                        pointerArithmeticSourceType = lv.sourceType;
                    }
                    // elemType stays the same - result is still a pointer to the same element type
                }
                else if (op == "+" && rv.elemType != nullptr && rvalue->getType()->isPointerTy()
                    && lvalue->getType()->isIntegerTy()
                    && CxxImportedEnumKey(Compiler(ctx), lv.sourceTypeName,
                                          lv.pointerDepth, lvalue).empty())
                {
                    if (rv.elemType->isVoidTy())
                    {
                        LogVoidPointerArithmetic(ctx);
                        lvalue = rvalue;
                        elemType = nullptr;
                        continue;
                    }
                    if (IsOpaquePointee(ctx, rv.elemType))
                    {
                        LogOpaquePointeeArithmetic(ctx);
                        lvalue = rvalue;
                        elemType = nullptr;
                        continue;
                    }
                    lvalue = Compiler(ctx)->Upconvert(lvalue, Compiler(ctx)->builder->getInt64Ty(), lu);
                    auto* stepType = IsPointerToRow(rv) ? PointerRowType(rv) : rv.elemType;
                    lvalue = Compiler(ctx)->CreateGEP(stepType, rvalue, lvalue, "ptrarith");
                    lhsStorage = nullptr;
                    lhsIsRvalue = true;
                    lhsIsAlias = false;
                    lhsAliasType = {};
                    lhsRefType = nullptr;
                    lhsNativeArithmeticTypeName.clear();
                    lhsSourceTypeName.clear();
                    elemType = IsPointerToRow(rv) ? PointerRowType(rv) : rv.elemType;
                    hasPointerArithmeticResultType = true;
                    pointerArithmeticSourceType = rv.sourceType;
                    pointerArithmeticDepth = rv.pointerDepth;
                    fixedArrayPointerArithmetic = rv.hasSourceType && !IsPointerToRow(rv)
                        && (rv.sourceType.get().ConstArraySize != 0
                            || !rv.sourceType.get().Rare.get().ConstInnerDimensions.empty())
                        && !rv.sourceType.get().IsArrayView;
                    if (fixedArrayPointerArithmetic)
                    {
                        pointerArithmeticSourceType = rv.sourceType;
                        pointerArithmeticDepth = rv.pointerDepth;
                    }
                }
                else
                {
                    unsigned leftBits = BinaryOperandBits(lvalue);
                    unsigned rightBits = BinaryOperandBits(rvalue);
                    CxxFoldSretScope foldSret(Compiler(ctx), i + 1 < nextCtxs.size());
                    overloadOperandDecay_ = { lvalue == lv.value ? lv.sourceType.get().DecayedPointerDepth() : 0,
                        rv.sourceType.get().DecayedPointerDepth() };
                    auto* overload = TryBinaryOperatorOverload(lvalue, op, rvalue, ctx, nullptr,
                                                               rv.pointerDepth, rv.elemPointer,
                                                               lhsStorage, rv.receiverStorage,
                                                               true, true, lhsIsRvalue, rv.isRvalue,
                                                               lvalue == lv.value
                                                                   ? lv.sourceTypeName.get() : lhsSourceTypeName,
                                                               rv.sourceTypeName,
                                                               lvalue == lv.value ? lv.pointerDepth : pointerArithmeticDepth,
                                                               lvalue == lv.value ? lv.elemPointer
                                                                   : pointerArithmeticSourceType.ElemPointer,
                                                               lvalue == lv.value ? lv.sourceCallerName.get() : std::string(),
                                                               lvalue == lv.value ? lv.sourceFieldName.get() : std::string(),
                                                               lvalue == lv.value && lv.sourceIsElementAccess,
                                                               rv.sourceCallerName, rv.sourceFieldName,
                                                               rv.sourceIsElementAccess,
                                                               lvalue == lv.value ? lv.conditionalMoveSources.get()
                                                                                   : std::vector<LLVMBackend::ConditionalMoveSource>{},
                                                               rv.conditionalMoveSources,
                                                               rv.cxxPointeeConst,
                                                               leftArith,
                                                               rv.cxxArithIdentity, rv.isExplicitMove, lvalue == lv.value && lv.isExplicitMove,
                                                               lvalue == lv.value && lv.hasSourceType && lv.sourceType.get().IsCxxNullptrT,
                                                               rv.hasSourceType && rv.sourceType.get().IsCxxNullptrT,
                                                               false, lvalue == lv.value && lv.cxxPointeeConst,
                                                               lvalue == lv.value ? lv.cxxObjectCv : 0,
                                                               rv.cxxObjectCv,
                                                               lhsIsAlias, false, nullptr, nextCtxs[i],
                                                               rv.bitfieldStorage, nullptr, {}, nullptr, {},
                                                               lvalue == lv.value ? OperandVolatileMask(lv)
                                                                   : pointerArithmeticSourceType.CxxVolatileMask,
                                                               OperandVolatileMask(rv));

                    auto markLoweredOperatorMove = [&](const LLVMBackend::TypedValue& operand) {
                        if (!operand.isExplicitMove || !operand.hasSourceType
                            || !operand.sourceType.get().IsMove || operand.receiverStorage == nullptr
                            || operand.sourceCallerName.empty())
                            return;
                        const std::string typeName = Compiler(ctx)->ResolveTypeAlias(
                            operand.sourceTypeName.get().empty() ? operand.sourceType.get().TypeName
                                                           : operand.sourceTypeName.get());
                        if (Compiler(ctx)->IsLoweredCFlatOnlyStruct(typeName)
                            && Compiler(ctx)->HasForeignNontrivialCxxField(typeName))
                            Compiler(ctx)->MarkVariableMoved(operand.sourceCallerName);
                    };
                    if (overload != nullptr)
                    {
                        if (i == 1 && lvalue == lv.value) markLoweredOperatorMove(lv);
                        markLoweredOperatorMove(rv);
                    }

                    std::string enumPointerKey;
                    llvm::Value* enumPointerValue = nullptr;
                    bool enumIsPointerLeft = false;
                    if (lvalue->getType()->isPointerTy() && rvalue->getType()->isIntegerTy())
                    {
                        enumPointerKey = CxxImportedEnumKey(Compiler(ctx), rv.sourceTypeName,
                                                            rv.pointerDepth, rvalue);
                        enumPointerValue = lvalue;
                        enumIsPointerLeft = true;
                    }
                    else if (lvalue->getType()->isIntegerTy() && rvalue->getType()->isPointerTy())
                    {
                        const bool originalLeft = lvalue == lv.value;
                        enumPointerKey = CxxImportedEnumKey(Compiler(ctx),
                            originalLeft ? lv.sourceTypeName.get() : lhsSourceTypeName,
                            originalLeft ? lv.pointerDepth : pointerArithmeticDepth, lvalue);
                        enumPointerValue = rvalue;
                    }
                    bool enumPointerBuiltin = false;
                    if (overload == nullptr && !enumPointerKey.empty())
                    {
                        const bool scopedEnum = Compiler(ctx)->IsScopedEnumTypeName(enumPointerKey);
                        const bool nullPointerLiteral = enumIsPointerLeft
                            ? lvalue == lv.value && lv.hasSourceType && lv.sourceType.get().IsCxxNullptrT
                            : rv.hasSourceType && rv.sourceType.get().IsCxxNullptrT;
                        const bool builtinPointerArithmetic = !scopedEnum && !nullPointerLiteral
                            && (op == "+" || (op == "-" && enumIsPointerLeft));
                        if (!builtinPointerArithmetic)
                            LogErrorContext(ctx, std::format(
                                "no viable C++ operator '{}' for imported enum and pointer operands",
                                "operator" + op));
                        if (enumIsPointerLeft)
                        {
                            if (lv.isArrayView || rv.isArrayView)
                                LogArrayViewArithmetic(ctx);
                            llvm::Type* pointerElement = elemType != nullptr ? elemType : lv.elemType;
                            if (pointerElement == nullptr || pointerElement->isVoidTy())
                                LogVoidPointerArithmetic(ctx);
                            llvm::Value* index = rvalue;
                            if (index->getType()->isIntegerTy(1))
                                index = Compiler(ctx)->builder->CreateZExt(
                                    index, Compiler(ctx)->builder->getInt64Ty(), "bool_index");
                            if (op == "-")
                                index = Compiler(ctx)->builder->CreateNeg(index, "neg");
                            pointerToArrayArithmetic = IsPointerToRow(lv);
                            if (pointerToArrayArithmetic)
                                pointerElement = PointerRowType(lv);
                            lvalue = Compiler(ctx)->CreateGEP(pointerElement, lvalue, index, "ptrarith");
                            lhsStorage = nullptr;
                            lhsIsRvalue = true;
                            lhsIsAlias = false;
                            lhsAliasType = {};
                            lhsRefType = nullptr;
                            lhsNativeArithmeticTypeName.clear();
                            const bool firstStepOnLeft = !hasPointerArithmeticResultType
                                && !hasPointerOperatorResultType;
                            hasPointerArithmeticResultType = true;
                            if (firstStepOnLeft)
                            {
                                pointerArithmeticSourceType = lv.sourceType;
                                pointerArithmeticDepth = lv.pointerDepth;
                            }
                            if (firstStepOnLeft && !fixedArrayPointerArithmetic && lv.hasSourceType
                                && !pointerToArrayArithmetic
                                && (lv.sourceType.get().ConstArraySize != 0
                                    || !lv.sourceType.get().Rare.get().ConstInnerDimensions.empty())
                                && !lv.sourceType.get().IsArrayView)
                            {
                                fixedArrayPointerArithmetic = true;
                                pointerArithmeticSourceType = lv.sourceType;
                            }
                        }
                        else
                        {
                            llvm::Type* pointerElement = IsPointerToRow(rv)
                                ? PointerRowType(rv) : rv.elemType;
                            if (pointerElement == nullptr || pointerElement->isVoidTy())
                                LogVoidPointerArithmetic(ctx);
                            lvalue = Compiler(ctx)->CreateGEP(pointerElement, rvalue, lvalue, "ptrarith");
                            lhsStorage = nullptr;
                            lhsIsRvalue = true;
                            lhsIsAlias = false;
                            lhsAliasType = {};
                            lhsRefType = nullptr;
                            lhsNativeArithmeticTypeName.clear();
                            lhsSourceTypeName.clear();
                            elemType = pointerElement;
                            hasPointerArithmeticResultType = true;
                            pointerArithmeticSourceType = rv.sourceType;
                            pointerArithmeticDepth = rv.pointerDepth;
                            fixedArrayPointerArithmetic = rv.hasSourceType && !IsPointerToRow(rv)
                                && (rv.sourceType.get().ConstArraySize != 0
                                    || !rv.sourceType.get().Rare.get().ConstInnerDimensions.empty())
                                && !rv.sourceType.get().IsArrayView;
                        }
                        enumPointerBuiltin = true;
                    }

                // char* + char* concatenation: TryBinaryOperatorOverload dispatches off a struct lvalue
                    // and can't reach raw i8*; both must qualify as c-strings so int* + int* still errors.
                    auto isCStr = [&](llvm::Value* v, llvm::Type* et) -> bool {
                        if (et && et->isIntegerTy(8)) return true;
                        if (auto* c = llvm::dyn_cast<llvm::Constant>(v))
                            return Compiler(ctx)->stringLiteralLenByPtr.count(c) > 0;
                        return false;
                    };
                    if (overload == nullptr && !enumPointerBuiltin && op == "+"
                        && lvalue->getType()->isPointerTy() && rvalue->getType()->isPointerTy()
                        && isCStr(lvalue, elemType) && isCStr(rvalue, rv.elemType))
                    {
                        LLVMBackend::NamedVariable leftNV;
                        leftNV.Primary  = lvalue;
                        leftNV.BaseType = lvalue->getType();
                        leftNV.TypeAndValue.TypeName = "char";
                        leftNV.TypeAndValue.Pointer  = true;
                        LLVMBackend::NamedVariable rightNV;
                        rightNV.Primary  = rvalue;
                        rightNV.BaseType = rvalue->getType();
                        rightNV.TypeAndValue.TypeName = "char";
                        rightNV.TypeAndValue.Pointer  = true;
                        FlushCallPostfix();
                        overload = Compiler(ctx)->CreateOverloadedFunctionCall("operator+", { leftNV, rightNV });
                        // Owned result: track it as an end-of-expression temporary so a
                        // bare `a + b` or a chained intermediate is freed (it is unregistered
                        // when bound to a named local / moved). See string-concat-temp-flush.md.
                        TrackOwnedStringOperatorResult(Compiler(ctx), overload);
                    }

                    if (overload)
                    {
                        LLVMBackend::NamedVariable resultNV;
                        resultNV.Primary = overload;
                        resultNV.TypeAndValue = Compiler(ctx)->lastCallReturnType;
                        DiagnoseVoidResultConsumed(ctx, resultNV, use, std::format("'operator{}'", op));
                    }
                    bool pointerOperatorResult = false;
                    if (overload != nullptr)
                    {
                        lhsCxxBraceInvalidConstant = lhsCxxBraceInvalidConstant
                            || rv.cxxBraceInvalidConstant;
                        lhsNativeArithmeticTypeName.clear();
                        CarryCxxOperatorResult(ctx, overload, i + 1 < nextCtxs.size(), lvalue,
                                               lhsStorage, lhsIsRvalue, lhsRefType,
                                               lhsSourceTypeName);
                        const auto& returnType = Compiler(ctx)->lastCallReturnType;
                        operatorResultType = returnType;
                        hasOperatorResultType = true;
                        const int returnPointerDepth = returnType.PointerDepth > 0
                            ? returnType.PointerDepth : returnType.ElemPointer ? 2 : 1;
                        pointerOperatorResult = returnType.Pointer
                            && !returnType.IsAlias && lvalue != nullptr
                            && lvalue->getType()->isPointerTy();
                        if (pointerOperatorResult)
                        {
                            lhsSourceTypeName = returnType.TypeName;
                            auto pointerElementType = returnType;
                            pointerElementType.Pointer = returnPointerDepth > 1;
                            pointerElementType.ElemPointer = false;
                            pointerElementType.PointerDepth = std::max(returnPointerDepth - 1, 0);
                            elemType = Compiler(ctx)->GetType(pointerElementType);
                            pointerArithmeticSourceType = returnType;
                            pointerArithmeticDepth = returnPointerDepth;
                            fixedArrayPointerArithmetic = false;
                            hasPointerOperatorResultType = true;
                        }
                        lhsNativeArithmeticTypeName = FloatingOperatorReturnName(returnType);
                        if (lhsNativeArithmeticTypeName == "longdouble") lhsArithIdentity = "longdouble";
                        lhsIsAlias = returnType.IsAlias && !returnType.Pointer
                            && !Compiler(ctx)->IsCxxRecord(returnType.TypeName);
                        if (lhsIsAlias)
                        {
                            lhsAliasType = returnType;
                            lhsStorage = overload;
                            lhsIsRvalue = false;
                            lhsRefType = nullptr;
                            lhsSourceTypeName = returnType.TypeName;
                            if (lvalue != nullptr && lvalue->getType()->isPointerTy())
                            {
                                auto* aliasValueType = Compiler(ctx)->GetType(returnType);
                                if (aliasValueType != nullptr && aliasValueType->isStructTy())
                                    lvalue = Compiler(ctx)->CreateLoad(aliasValueType, overload);
                            }
                        }
                        else
                            lhsAliasType = {};
                    }
                    else if (!enumPointerBuiltin)
                    {
                        LLVMBackend::TypedValue arithLhs = ArithRunningOperand(arithRunning, lvalue);
                        arithLhs.isUnsigned = lu;
                        arithLhs.cxxBraceInvalidConstant = lhsCxxBraceInvalidConstant;
                        const bool operationUnsigned = BinaryJoinIsUnsigned(lu, leftBits, ru, rightBits);
                        lvalue = Compiler(ctx)->CreateOperation(op, lvalue, rvalue, lu, ru);
                        const bool operationOverflow = CxxBraceSignedOperationOverflow(
                            op, arithLhs, rv, operationUnsigned, lvalue);
                        MarkCxxBraceBinaryUnsignedness(lvalue, operationUnsigned);
                        lhsCxxBraceInvalidConstant = lhsCxxBraceInvalidConstant
                            || rv.cxxBraceInvalidConstant || operationOverflow;
                        arithRunning = ArithComputedOperand(lvalue,
                            LLVMBackend::ArithResultNarrowWidth(arithLhs, rv));
                        arithRunning.cxxBraceInvalidConstant = lhsCxxBraceInvalidConstant;
                        lhsStorage = nullptr;
                        lhsIsRvalue = true;
                        lhsIsAlias = false;
                        lhsAliasType = {};
                        lhsRefType = nullptr;
                        lhsSourceTypeName.clear();
                        lhsNativeArithmeticTypeName = lvalue != nullptr
                            ? ScalarArithmeticResultName(Compiler(ctx), leftNativeIdentity,
                                InferTernaryArmType(rv).TypeName, lvalue->getType())
                            : std::string();
                        lhsSourceTypeName = lhsNativeArithmeticTypeName;
                        if (lvalue != nullptr)
                        {
                    std::string rightIdentity = inCxxCallArgument_
                        ? CxxArithmeticLiteralIdentity(nextCtxs[i])
                        : CxxLiteralOperandIdentity(nextCtxs[i]);
                    if (rightIdentity.empty()) rightIdentity = rv.cxxArithIdentity;
                            if (rightIdentity.empty()) rightIdentity = rv.sourceTypeName;
                            lhsArithIdentity = ScalarArithmeticResultName(Compiler(ctx), leftIdentity,
                                rightIdentity, lvalue->getType());
                        }
                    }
                    if (!enumPointerBuiltin && !pointerOperatorResult)
                    {
                        unsignedStorage = !overload && lvalue != nullptr && lvalue->getType()->isIntegerTy()
                            && lvalue->getType()->getIntegerBitWidth() < 32 && (lu || ru);
                        // An overload's signedness is its RETURN type, not the operands' flags.
                        lu = overload ? Compiler(ctx)->lastCallReturnType.IsUnsignedInteger() != -1
                                      : BinaryJoinIsUnsigned(lu, leftBits, ru, rightBits);
                        elemType = nullptr;
                        hasPointerArithmeticResultType = false;
                        hasPointerOperatorResultType = false;
                    }
                }

                // Pointer arithmetic can precede the real difference in a flat left-associative chain.
                // Retain only temps consumed by the emitted pointer-minus-pointer operation; an owner in a
                // sibling argument of the same call keeps its own classification.
                if (isPointerDifference)
                    for (auto& temp : arrowOwnedTemps_)
                        if (temp.Origin != nullptr && IsParseTreeAncestor(ctx, temp.Origin)
                            && IsCallArgumentContaining(temp.PendingCallResult,
                                temp.PendingCallParen, ctx))
                        {
                            temp.PendingCallResult = nullptr;
                            temp.PendingCallValue = nullptr;
                            temp.PendingCallReturnType = {};
                            temp.PendingCallParen = nullptr;
                            temp.ArgumentIndex = SIZE_MAX;
                            temp.NamedArgument = false;
                            temp.HasPendingCallValue = false;
                        }
                for (auto& temp : arrowOwnedTemps_)
                {
                    if (temp.PendingPointerDifference != ctx
                        || temp.PointerDifferenceOperatorIndex != operatorIndex)
                        continue;
                    if (!isPointerDifference)
                    {
                        size_t nextMinus = SIZE_MAX;
                        if (lvalue != nullptr && lvalue->getType()->isPointerTy())
                        {
                            for (size_t candidate = operatorIndex + 2;
                                 candidate + 1 < ctx->children.size(); candidate += 2)
                            {
                                auto* terminal = TreeAs<antlr4::tree::TerminalNode>(
                                    ctx->children[candidate]);
                                if (terminal != nullptr
                                    && terminal->getSymbol()->getType() == CFlatParser::Minus)
                                {
                                    nextMinus = candidate;
                                    break;
                                }
                            }
                        }
                        if (nextMinus != SIZE_MAX)
                        {
                            temp.PointerDifferenceOperatorIndex = nextMinus;
                            continue;
                        }
                        if (temp.PendingCallResult == nullptr)
                            Compiler(ctx)->UnregisterOwnedStructTemp(temp.Storage);
                    }
                    else
                    {
                        temp.PendingCallResult = nullptr;
                        temp.PendingCallValue = nullptr;
                        temp.PendingCallReturnType = {};
                        temp.PendingCallParen = nullptr;
                        temp.ArgumentIndex = SIZE_MAX;
                        temp.NamedArgument = false;
                        temp.HasPendingCallValue = false;
                    }
                    temp.PendingPointerDifference = nullptr;
                    temp.PointerDifferenceOperatorIndex = SIZE_MAX;
                }
            }

            LLVMBackend::TypedValue result{ lvalue, lu };
            result.arithNarrowWidth = ArithRunningOperand(arithRunning, lvalue).arithNarrowWidth;
            result.isRvalue = lhsIsRvalue;
            result.isPointerArithmeticResult = hasPointerArithmeticResultType;
            result.receiverStorage = lhsStorage;
            result.cxxRefValueType = lhsRefType;
            result.isAlias = lhsIsAlias || (lhsRefType != nullptr && !lhsSourceTypeName.empty());
            result.storage = result.isAlias ? lhsStorage : nullptr;
            result.sourceTypeName = lhsSourceTypeName;
            if (lhsIsAlias)
            {
                result.sourceType = lhsAliasType;
                result.hasSourceType = true;
            }
            result.cxxArithIdentity = lhsArithIdentity;
            result.cxxBraceInvalidConstant = lhsCxxBraceInvalidConstant;
            if (!lhsNativeArithmeticTypeName.empty())
            {
                result.sourceType.mut().TypeName = lhsNativeArithmeticTypeName;
                result.hasSourceType = true;
            }
            if ((hasPointerArithmeticResultType || hasPointerOperatorResultType)
                && (pointerArithmeticSourceType.Pointer || fixedArrayPointerArithmetic
                    || !pointerArithmeticSourceType.TypeName.empty()
                    || !lhsSourceTypeName.empty() || elemType != nullptr))
            {
                result.sourceType = pointerArithmeticSourceType;
                if (result.sourceType.get().TypeName.empty())
                    result.sourceType.mut().TypeName = !lhsSourceTypeName.empty()
                        ? lhsSourceTypeName : LLVMTypeToTypeName(elemType);
                if (fixedArrayPointerArithmetic)
                    result.sourceType.mut().PointerDepth = pointerArithmeticDepth > 0 ? pointerArithmeticDepth : 1;
                else if (result.sourceType.get().PointerDepth == 0)
                    result.sourceType.mut().PointerDepth = pointerArithmeticDepth > 0 ? pointerArithmeticDepth : 1;
                if (fixedArrayPointerArithmetic)
                    result.sourceType.mut().ElemPointer = result.sourceType.get().ElemPointer
                        || result.sourceType.get().Pointer;
                result.sourceType.mut().Pointer = true;
                if (fixedArrayPointerArithmetic)
                {
                    result.sourceType.mut().ConstArraySize = 0;
                    if (result.sourceType.get().Rare.engaged())
                        result.sourceType.mut().Rare.mut().ConstInnerDimensions.clear();
                    result.sourceType.mut().IsArrayView = false;
                }
                result.sourceTypeName = result.sourceType.get().TypeName;
                result.hasSourceType = true;
            }
            if (hasOperatorResultType)
            {
                result.sourceType = operatorResultType;
                result.hasSourceType = true;
            }
            result.isUnsignedStorage = unsignedStorage;
            result.elemType = elemType;
            return result;
        }

        LogErrorContext(ctx, "Additive expression has no operands.");
        return {};
    }

void MainListener::VerifyFuncPtrAssignmentMoveFlags(const std::string& funcName,
                                          const LLVMBackend::TypeAndValue& funcPtrType,
                                          antlr4::ParserRuleContext* ctx) {
        if (!funcPtrType.IsFunctionPointer) return;
        // No move modifiers anywhere -> nothing to enforce.
        bool anyMove = false;
        for (const auto& p : funcPtrType.Rare.get().FuncPtrParams) if (p.IsMove) { anyMove = true; break; }
        if (!anyMove)
        {
            // Even when destination has no move flags, reject if every overload only has move params.
            // We only flag when the function table has *no* matching all-borrow overload.
        }
        if (!Compiler(ctx)->HasFunctionWithMoveFlags(funcName, funcPtrType.Rare.get().FuncPtrParams))
        {
            std::string expected;
            for (size_t i = 0; i < funcPtrType.Rare.get().FuncPtrParams.size(); i++)
            {
                if (i) expected += ", ";
                if (funcPtrType.Rare.get().FuncPtrParams[i].IsMove) expected += "move ";
                LLVMBackend::TypeAndValue parameterType;
                parameterType.TypeName = funcPtrType.Rare.get().FuncPtrParams[i].TypeName;
                parameterType.Pointer = funcPtrType.Rare.get().FuncPtrParams[i].Pointer;
                parameterType.PointerDepth = funcPtrType.Rare.get().FuncPtrParams[i].PointerDepth;
                expected += SpellType(*Compiler(ctx), parameterType);
            }
            Compiler(ctx)->LogError(std::format(
                "function '{}' has no overload matching the 'move' modifiers of function pointer signature ({}) - 'move' is part of the function-pointer type and must agree on both sides",
                funcName, expected));
        }
    }

llvm::Value* MainListener::TagViewElementAccess(llvm::Value* loaded, const LLVMBackend::NamedVariable& namedVar) {
        if (namedVar.TypeAndValue.NoaliasScopeId >= 0)
            if (auto* inst = llvm::dyn_cast_or_null<llvm::Instruction>(loaded))
                Compiler()->AttachViewNoalias(inst, namedVar.TypeAndValue.NoaliasScopeId);
        return loaded;
    }

LLVMBackend::NamedVariable MainListener::LowerSpanElementAccess(
        antlr4::ParserRuleContext* ctx,
        const LLVMBackend::NamedVariable& structVar,
        llvm::Value* indexValue) {
        LLVMBackend::NamedVariable elem;
        if (indexValue == nullptr || structVar.Storage == nullptr
            || structVar.TypeAndValue.Pointer
            || !structVar.BaseType || !structVar.BaseType->isStructTy())
            return elem;

        auto* compiler = Compiler(ctx);
        int bufIndex = compiler->ArrayViewBufferFieldIndex(structVar.TypeAndValue.TypeName);
        if (bufIndex < 0)
            return elem;

        // Load the `_ptr` array-view field (the T* buffer).
        const auto& spanDS = compiler->GetDataStructure(structVar.TypeAndValue.TypeName);
        auto* bufGEP = compiler->CreateStructGEP(structVar.BaseType, structVar.Storage, (uint32_t)bufIndex);
        llvm::Value* bufPtr = compiler->CreateLoad(bufGEP);

        // Element TypeAndValue = the array-view field with the view-ness dropped (an indexed element
        // is a single slot, never a whole-allocation view), mirroring the IsArrayView subscript
        // branch in ParsePostfix. Key the alias scope to the receiver origin so distinct spans land
        // in distinct scopes; an unnamed (temporary) receiver yields scope -1 = no metadata.
        LLVMBackend::TypeAndValue elementTV = spanDS.StructFields[bufIndex];
        std::string originKey = structVar.TypeAndValue.VariableName;
        if (originKey.empty()) originKey = structVar.CallerName;
        int scopeId = compiler->GetOrMintViewScope(originKey);
        elementTV.IsArrayView = false;
        if (elementTV.ElemPointer)
            elementTV.ElemPointer = false;
        else
        {
            elementTV.Pointer = false;
            elementTV.IsInterfacePointer = false;
        }
        auto* elementType = compiler->GetType(elementTV);
        elementTV.NoaliasScopeId = scopeId;

        elem.Storage = compiler->CreateGEP(elementType, bufPtr, indexValue);
        elem.BaseType = elementType;
        elem.TypeAndValue = elementTV;
        // The buffer field IS a user `T[]` view, so its slots are live - same provenance the plain
        // `v[i]` subscript records. Today's sole caller (the span get/set fast path) reads only
        // Storage/BaseType, so no ownership arm consumes it yet; recording it keeps a future
        // caller from inheriting a FALSE negative, which is the unsound direction here.
        elem.IsViewElement = true;
        return elem;
    }

// A dereference or member use of a receiver is never exempt: `a[0]->next` reads through the moved value.
void MainListener::CheckMovedReceiver(const LLVMBackend::NamedVariable& receiver)
{
        CheckMovedUse(receiver, nullptr, nullptr, true);
    }

void MainListener::CheckMovedValueRead(const LLVMBackend::NamedVariable& nv, llvm::Value* readValue)
{
        CheckMovedUse(nv, deferredMovedReads_, readValue);
    }

void MainListener::CheckMovedUse(const LLVMBackend::NamedVariable& receiver,
                                 std::vector<DeferredMovedRead>* deferred, llvm::Value* readValue, bool asReceiver)
{
        Compiler()->NoteAliasOriginRead(receiver, asReceiver, readValue);
        const std::string movePath = LLVMBackend::FieldMoveKey(receiver);
        if (receiver.IdentifierLine > 0
            && (!receiver.IsElementAccess || !LLVMBackend::FieldMoveKey(receiver).empty()))
        {
            Compiler()->RecordMoveUse(receiver.CallerName, movePath,
                                      receiver.IdentifierLine, receiver.IdentifierColumn);
            if (auto moved = Compiler()->MovedUseSubject(receiver); !moved.empty())
            {
                const bool pointeeMove = moved == receiver.CallerName && IsPointeeMoveUse(receiver);
                if (deferred != nullptr)
                {
                    // Moved callables remain readable as null; other whole moved values keep the diagnostic.
                    const auto* encodedClosure = Compiler()->GetEncodedClosureType(
                        receiver.TypeAndValue.TypeName);
                    const bool callableValue = receiver.TypeAndValue.IsFunctionPointer
                        || encodedClosure != nullptr;
                    const bool ownSlot = callableValue
                        || (receiver.MovePathKey.find(']') != std::string::npos
                            && !movePath.empty()
                            && moved == movedf::DisplayPath(receiver.CallerName, movePath));
                    deferred->push_back({ readValue, moved,
                                          receiver.IdentifierLine, receiver.IdentifierColumn, ownSlot,
                                          pointeeMove });
                    return;
                }
                LogMovedUse(moved, receiver.IdentifierLine, receiver.IdentifierColumn,
                            pointeeMove,
                            receiver.IsExplicitMove && !receiver.FieldPathHasPointerDereference);
            }
        }
    }

bool MainListener::IsPointeeMoveUse(const LLVMBackend::NamedVariable& source)
{
        if (source.PointeeMove) return true;
        if (source.Storage != nullptr)
            if (const auto* binding = Compiler()->FindVariableByStorage(source.Storage))
                return binding->PointeeMove;
        if (!source.FieldName.empty() || !source.OwningStructName.empty()
            || source.CallerName.empty())
            return false;
        if (const auto* binding = Compiler()->FindLiveNamedVariable(source.CallerName))
            return binding->PointeeMove;
        return false;
    }

void MainListener::LogMovedUse(const std::string& subject, int line, int column, bool pointeeMove,
                               bool nonDerefUse)
{
        // No recorded identifier position: keep the ambient one, as the plain LogError did.
        if (line > 0)
        {
            Compiler()->currentLine = line;
            Compiler()->currentColumn = column;
        }
        Compiler()->LogError(MovedUseMessage(subject, pointeeMove, nonDerefUse));
    }

void MainListener::LogMovedUse(antlr4::ParserRuleContext* ctx, const std::string& subject, bool pointeeMove,
                               bool nonDerefUse)
{
        LogErrorContext(ctx, MovedUseMessage(subject, pointeeMove, nonDerefUse));
    }

std::string MainListener::MovedUseMessage(const std::string& subject, bool pointeeMove, bool nonDerefUse)
{
        if (!pointeeMove)
        {
            const auto* source = Compiler()->FindScopedLocalOrArgumentNV(subject);
            if (source == nullptr || !source->MovedByLeavingClosure || !source->IsMoved)
                return std::format("use of moved variable '{}'", subject);
            // The move is not spelled in the source: name it, and the way to keep the variable.
            if (source->TypeAndValue.TypeName == "string")
                return std::format("use of moved variable '{0}': a closure that outlives this scope took it; "
                    "let the closure capture a copy ('string c = {0}.copy();')", subject);
            return std::format("use of moved variable '{}': a closure that outlives this scope took it", subject);
        }
        auto message = std::format("pointee of '{}' was moved", subject);
        if (nonDerefUse)
            message += std::format("; reassign '{}' before using it", subject);
        return message;
    }

llvm::Value* MainListener::LoadNamedVariable(LLVMBackend::NamedVariable& namedVar) {
        auto* compiler = Compiler();
        const bool storedPointerJoinOwner = compiler->ApplyStoredPointerJoinOwner(namedVar);
        llvm::Value* result = LoadNamedVariableImpl(namedVar);
        compiler->NoteOperandSource(result, namedVar);
        if (storedPointerJoinOwner && result != nullptr)
            compiler->RegisterStoredPointerJoinOwnerValue(result, namedVar);
        else if (result != nullptr && !namedVar.TypeAndValue.IsMove && !namedVar.IsExplicitMove
            && (namedVar.IsUniqueFieldAlias || !namedVar.RareFields.get().BorrowedUniqueField.empty()))
        {
            LLVMBackend::NamedVariable fieldOwner = namedVar;
            fieldOwner.JoinKeepsOwner = true;
            const std::string ownerSource = !namedVar.RareFields.get().BorrowedUniqueField.empty()
                ? namedVar.RareFields.get().BorrowedUniqueField
                : namedVar.OwningStructName + "." + namedVar.FieldName;
            if (!ownerSource.empty()) fieldOwner.RareFields.mut().JoinKeepsOwnerSource = ownerSource;
            else if (fieldOwner.RareFields.engaged()) fieldOwner.RareFields.mut().JoinKeepsOwnerSource.clear();
            fieldOwner.RareFields.mut().JoinKeepsOwnerSlots = { result };
            compiler->RegisterStoredPointerJoinOwnerValue(result, fieldOwner);
        }
        // The moved check sees the value the read produced: a cast or comparison operand matches by identity.
        CheckMovedValueRead(namedVar, result);
        if (result != nullptr && namedVar.TypeAndValue.IsFatInterfaceValue()
            && !namedVar.TypeAndValue.Pointer)
            compiler->RegisterFatInterfaceValueTypeName(result, namedVar.TypeAndValue.TypeName);
        // Ledger a CODE value by the same value identity (see codeValues_). Synchronous check:
        // namedVar is not a stamped argument, so ask under the ambient occurrence.
        if (result != nullptr && compiler->ArgumentIsCodeValue(namedVar, compiler->CurrentCastOccurrence()))
            compiler->RegisterCodeValue(result);
        // Mirror ledger for the closure-widen gate, which asks the opposite question: a join of
        // values PROVEN to be data must not widen into a fat closure's code slot (see dataValues_).
        if (result != nullptr && compiler->ArgumentIsDataValue(namedVar))
            compiler->RegisterDataValue(result);
        const bool rawArrayBinding = namedVar.Storage != nullptr
            && (llvm::isa<llvm::AllocaInst>(namedVar.Storage)
                || llvm::isa<llvm::GlobalVariable>(namedVar.Storage))
            && namedVar.FieldName.empty() && !namedVar.IsElementAccess;
        if (result != nullptr && namedVar.AllocatedByRawNewArray && rawArrayBinding)
        {
            if (auto* count = compiler->LoadRawArrayLength(namedVar))
                compiler->RegisterRawArrayResult(result, count, namedVar.AllocAlignment, false);
        }
        return result;
    }

llvm::Value* MainListener::LoadNamedVariableImpl(LLVMBackend::NamedVariable& namedVar) {
        auto* compiler = Compiler();
        // Every value read of a named local. A dereference site records its Deref event BEFORE
        // calling this, so the read below cannot swallow its own check (see RecordNullRead).
        compiler->RecordNullRead(namedVar.CallerName, namedVar.Storage, namedVar.Primary);
        // A consumed `unique` field path reads as null; the read is a guard for its null state.
        if (std::string key = compiler->UniqueFieldNullKey(namedVar); !key.empty())
            compiler->RecordNullRead(key, namedVar.Storage, namedVar.Primary);
        if (namedVar.CxxFunctionReferenceStorageIsCode && namedVar.Storage != nullptr)
            return namedVar.Storage;
        if (namedVar.TypeAndValue.Pointer)
        {
            if (namedVar.Primary != nullptr)
                return namedVar.Primary;
            if (namedVar.Storage != nullptr)
            {
                // Pointer array decay: char*[3] used as char** -> GEP to first element.
                // Must check before the alloca load path below.
                if (namedVar.BaseType && llvm::isa<llvm::ArrayType>(namedVar.BaseType))
                {
                    auto* arrTy = llvm::cast<llvm::ArrayType>(namedVar.BaseType);
                    auto* zero = compiler->builder->getInt64(0);
                    return compiler->builder->CreateGEP(arrTy, namedVar.Storage, {zero, zero}, "arrptr");
                }
                if (llvm::isa<llvm::AllocaInst>(namedVar.Storage) ||
                    llvm::isa<llvm::GlobalVariable>(namedVar.Storage) ||
                    llvm::isa<llvm::GetElementPtrInst>(namedVar.Storage))
                    return TagViewElementAccess(compiler->CreateLoad(namedVar.Storage), namedVar);
                // Through-pointer dereference of a pointer type (e.g. *pp where pp is char**):
                // Storage is a raw loaded address - load again to get the pointer value.
                if (namedVar.BaseType && namedVar.BaseType->isPointerTy())
                    return TagViewElementAccess(compiler->CreateLoad(namedVar.BaseType, namedVar.Storage), namedVar);
                return namedVar.Storage;
            }
            return nullptr;
        }
        else
        {
            if (namedVar.Primary != nullptr)
                return namedVar.Primary;

            if (namedVar.Storage != nullptr)
            {
                // Array-to-pointer decay: fixed-size array used as a value decays to pointer to first element
                if (namedVar.BaseType && llvm::isa<llvm::ArrayType>(namedVar.BaseType))
                {
                    auto* arrTy = llvm::cast<llvm::ArrayType>(namedVar.BaseType);
                    auto* zero = compiler->builder->getInt64(0);
                    return compiler->builder->CreateGEP(arrTy, namedVar.Storage, {zero, zero}, "arrptr");
                }
                // An opaque C++ class (a layout cflat refused, e.g. virtual inheritance) has no
                // value to load: only its address binds (a reference), so the read stays poison.
                compiler->TouchWaitingLayout(namedVar.BaseType);
                if (namedVar.BaseType && namedVar.BaseType->isStructTy()
                    && !namedVar.BaseType->isSized())
                    return llvm::PoisonValue::get(namedVar.BaseType);
                // For through-pointer dereferences (Storage is a raw loaded ptr, not an alloca/gep/global),
                // use BaseType to emit the correctly-typed load (opaque pointers carry no type info).
                if (namedVar.BaseType
                    && !llvm::isa<llvm::AllocaInst>(namedVar.Storage)
                    && !llvm::isa<llvm::GlobalVariable>(namedVar.Storage)
                    && !llvm::isa<llvm::GetElementPtrInst>(namedVar.Storage))
                    return TagViewElementAccess(compiler->CreateLoad(namedVar.BaseType, namedVar.Storage), namedVar);
                // `"xyz"[0]`: the element GEP folds to the literal global itself; read the element.
                if (namedVar.BaseType && namedVar.BaseType->isIntegerTy()
                    && compiler->IsStringLiteralGlobal(namedVar.Storage))
                    return TagViewElementAccess(compiler->CreateLoad(namedVar.BaseType, namedVar.Storage), namedVar);
                return TagViewElementAccess(compiler->CreateLoad(namedVar.Storage), namedVar);
            }
        }

        // namedVar is empty - caller's block was already terminated (e.g. by a return-block inline).
        return nullptr;
    }

// C integer promotion for unary '-' / '~': an i8/i16/u8/u16 operand becomes a SIGNED i32
// before the operation, so `-(u8)128` is -128 and `~(u8)128` is -129 exactly as C computes them.
// A SIGNED narrow CONSTANT is left alone: cflat types a bare literal narrow on purpose, and the
// constant path below already folds it into the smallest fitting signed type.


MainListener::OperatorCallReinitScope::OperatorCallReinitScope(LLVMBackend* backend,
        antlr4::ParserRuleContext* ctx) : compiler(backend) {
        if (compiler == nullptr || ctx == nullptr || !compiler->builder) return;
        mark = compiler->ExpressionEntrySeq(ctx->getStart());
        anchor = compiler->InsertAnchor();
    }

MainListener::OperatorCallReinitScope::~OperatorCallReinitScope() {
        if (!mark || anchor.first == nullptr || std::uncaught_exceptions() > 0 || !compiler->builder
            || !compiler->HasPendingIndirectNullSets()) return;
        llvm::BasicBlock* current = compiler->builder->GetInsertBlock();
        if (current == nullptr || current->getParent() != anchor.first->getParent()) return;
        // Was a real call emitted since entry? Blocks after the anchor's are the operator's own.
        bool emittedCall = false;
        for (auto bi = anchor.first->getIterator(), be = current->getParent()->end(); bi != be; ++bi)
        {
            llvm::BasicBlock& block = *bi;
            auto it = &block == anchor.first && anchor.second != nullptr
                ? std::next(anchor.second->getIterator()) : block.begin();
            for (; it != block.end() && !emittedCall; ++it)
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&*it); call != nullptr && !llvm::isa<llvm::IntrinsicInst>(call))
                    emittedCall = true;
            if (emittedCall || &block == current) break;
        }
        if (emittedCall) compiler->DropIndirectNullSetsBefore(*mark, anchor);
    }

llvm::Value* MainListener::TryUnaryOperatorOverload(
        llvm::Value* operand, const std::string& op,
        antlr4::ParserRuleContext* ctx, llvm::Value* operandStorage,
        const LLVMBackend::NamedVariable* operandSource, bool operandIsConst) {
        if (!operand) return nullptr;
        const bool operandExplicitMove = operandSource != nullptr && operandSource->IsExplicitMove;
        auto* compiler = Compiler(ctx);
        OperatorCallReinitScope reinitScope(compiler, ctx);

        static const std::set<std::string> enumUnaryOperators = { "~", "-", "+", "!" };
        if (nativeConstantFoldDepth_ == 0 && operandSource != nullptr
            && enumUnaryOperators.count(op) != 0)
        {
            const std::string enumKey = CxxImportedEnumKey(compiler,
                operandSource->TypeAndValue.TypeName,
                operandSource->TypeAndValue.Pointer ? 1 : 0, operand);
            if (!enumKey.empty())
                if (llvm::Value* overloaded = TryUnaryFreeOperatorOverload(
                        operand, op, ctx, operandStorage, operandIsConst,
                        operandExplicitMove, false, false, false, false, enumKey))
                    return overloaded;
        }

        auto* ty = operand->getType();
        if (!ty->isStructTy()) return nullptr;
        auto* structTy = llvm::cast<llvm::StructType>(ty);
        if (structTy->isLiteral() || !structTy->hasName()) return nullptr;
        std::string typeName = structTy->getName().str();
        if (typeName == "__iface_fat_ptr") return nullptr;

        // The operand's own slot, only when the operand IS a plain load of it: a C++ operator
        // taking `this` / a non-const reference then mutates the object itself, not a copy.
        if (operandStorage != nullptr)
        {
            auto* load = llvm::dyn_cast<llvm::LoadInst>(operand);
            auto* valuePhi = llvm::dyn_cast<llvm::PHINode>(operand);
            auto* storagePhi = llvm::dyn_cast<llvm::PHINode>(operandStorage);
            bool parallelStorageJoin = valuePhi != nullptr && storagePhi != nullptr
                && valuePhi->getParent() == storagePhi->getParent()
                && valuePhi->getNumIncomingValues() == storagePhi->getNumIncomingValues();
            for (unsigned i = 0; parallelStorageJoin && i < valuePhi->getNumIncomingValues(); ++i)
                parallelStorageJoin = valuePhi->getIncomingBlock(i) == storagePhi->getIncomingBlock(i);
            // An incomplete class has no loaded value to copy: its storage is the only operand.
            const bool opaqueOperand = llvm::isa<llvm::PoisonValue>(operand)
                && compiler->IsNeverCompletedImportedRecord(ty);
            if ((load == nullptr || load->getPointerOperand() != operandStorage)
                && !parallelStorageJoin && !opaqueOperand)
                operandStorage = nullptr;
        }
        // Read-only objects (const C++ global, const& result) keep the copy: a non-const operator would write them.
        llvm::Value* readOnlyStorage = nullptr;
        bool constOperand = operandIsConst;
        // A C++ `volatile T&` result keeps its volatile into receiver cv ranking.
        bool volatileOperand = operandSource != nullptr
            && operandSource->TypeAndValue.IsCxxPointeeVolatile;
        // Only a `volatile T&` result (an alias) is a volatile LVALUE; a by-value cv result is a
        // prvalue, which elides into a by-value parameter. The call category does not tell them apart.
        const bool lvalueRefResult = operandSource != nullptr && operandSource->TypeAndValue.IsAlias
            && !operandSource->TypeAndValue.IsRvalueRef;
        const bool volatileLvalueOperand = volatileOperand && lvalueRefResult;
        // A `T&` call result is the object its load reads: that address is the operand's storage.
        if (operandStorage == nullptr && lvalueRefResult)
            if (auto* callLoad = llvm::dyn_cast_or_null<llvm::LoadInst>(operand))
                operandStorage = callLoad->getPointerOperand();
        if (operandStorage != nullptr)
        {
            auto* constGlobal = llvm::dyn_cast<llvm::GlobalVariable>(llvm::getUnderlyingObject(operandStorage));
            constOperand = constOperand || compiler->IsCxxConstReferent(operandStorage)
                || (constGlobal != nullptr && !compiler->IsCxxMutableFieldAccess(operandStorage)
                    && (constGlobal->isConstant()
                    || compiler->IsConstHeaderGlobal(constGlobal)));
            if (constOperand)
            {
                readOnlyStorage = operandStorage;
                operandStorage = nullptr;
            }
        }
        const bool mutableFieldReceiver = operandStorage != nullptr
            && compiler->IsCxxMutableFieldAccess(operandStorage);

        // A by-value cv C++ call result is a cv prvalue: rvalue, never a mutable target.
        int prvalueCv = 0;
        if (auto* callCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
            callCtx != nullptr && callCtx->castExpression() != nullptr
            && CxxArgumentLvalueKind(callCtx->castExpression()) == 2)
            prvalueCv = compiler->lastCallReturnValueCv_;
        const bool constPrvalue = (prvalueCv & 1) != 0;
        volatileOperand = volatileOperand || (prvalueCv & 2) != 0;
        std::string opName = "operator" + op;
        const std::string cxxBase = typeName.substr(0, typeName.find('$'));
        const size_t cxxDot = cxxBase.rfind('.');
        const std::string cxxFreeSourceName = cxxDot == std::string::npos
            ? opName : cxxBase.substr(0, cxxDot) + "." + opName;
        // A global-namespace class's member is named plain `operator-`, the same as its free
        // spelling (cxxFreeSourceName), so membership is IsMethod alone.
        // A CFlat free operator takes a C++ operand by lookup, beside the C++ members (`-a` with CFlat int operator-(RN)).
        auto isMemberReceiver = [&](const LLVMBackend::FunctionSymbol& candidate) {
            return !compiler->IsCxxRecord(typeName) || candidate.IsMethod || !candidate.IsCxx;
        };
        llvm::Value* freeOperandStorage = operandStorage != nullptr ? operandStorage : readOnlyStorage;
        if (compiler->IsCxxRecord(typeName))
            compiler->EnsureCxxMemberProjected(typeName, opName);
        if (compiler->IsCxxRecord(typeName) && !UseCxxIncrementalRequests())
            compiler->TryBindRefusedCxxMember(typeName, opName);
        if (!compiler->GetFunction(opName))
            return TryUnaryFreeOperatorOverload(operand, op, ctx, freeOperandStorage,
                                                constOperand || constPrvalue,
                                                operandSource != nullptr && operandSource->IsExplicitMove,
                                                constPrvalue, volatileOperand, volatileLvalueOperand, lvalueRefResult);

        bool receiverFound = false;
        bool receiverConsumes = false;
        bool receiverSinkConsumes = false;
        // A FREE operator's only parameter is bound to the operand, so a written `move` is checked as
        // a call's argument; a member receiver is not a parameter (receiver move is out of scope).
        bool receiverIsFreeParam = false;
        // Is there any unary candidate for this operand? Decides whether binary ones are filtered out.
        const bool anyUnaryCandidate = [&] {
            auto found = compiler->functionTable.find(opName);
            return found != compiler->functionTable.end()
                && std::any_of(found->second.begin(), found->second.end(),
                       [&](const LLVMBackend::FunctionSymbol& c) {
                           return c.Parameters.size() == 1 && isMemberReceiver(c)
                               && (c.Parameters[0].TypeName == typeName
                                   || CflatBaseParamTakesDerived(compiler, c, typeName));
                       });
        }();
        if (auto it = compiler->functionTable.find(opName); it != compiler->functionTable.end())
            for (const auto& candidate : it->second)
                // With a unary candidate present, binary ones (a member's Parameters[0] is its self) must
                // not hide it; with none, binary candidates keep the diagnostic route they always had.
                if (!candidate.Parameters.empty() && (!anyUnaryCandidate || candidate.Parameters.size() == 1)
                    && isMemberReceiver(candidate)
                    && (candidate.Parameters[0].TypeName == typeName
                        || CflatBaseParamTakesDerived(compiler, candidate, typeName)))
                {
                    receiverFound = true;
                    receiverIsFreeParam = receiverIsFreeParam || !candidate.IsMethod;
                    const auto& param = candidate.Parameters[0];
                    // A native binary overload takes nothing from a unary operand.
                    if (!candidate.IsCxx && candidate.Parameters.size() != 1) continue;
                    if (!param.Pointer && param.IsMove) receiverConsumes = true;
                    const bool aliasReturnSlot = !candidate.IsCxx
                        && compiler->ParamIsAliasReturnSlot(candidate.ReturnType, param);
                    LLVMBackend::NamedVariable receiverArg = operandSource != nullptr
                        ? *operandSource : LLVMBackend::NamedVariable{};
                    receiverArg.Primary = operand;
                    receiverArg.BaseType = structTy;
                    receiverArg.TypeAndValue.TypeName = typeName;
                    receiverArg.TypeAndValue.Pointer = false;
                    const bool sinkConsumes = aliasReturnSlot
                        ? compiler->BorrowedOwningStructTempQualifies(receiverArg)
                        : compiler->OwningSinkConsumesConcrete(param);
                    if (!param.Pointer && sinkConsumes
                        && compiler->IsOwningValueType(param.TypeName))
                        receiverSinkConsumes = true;
                }
        if (!receiverFound)
            return TryUnaryFreeOperatorOverload(operand, op, ctx, freeOperandStorage,
                                                constOperand || constPrvalue,
                                                operandSource != nullptr && operandSource->IsExplicitMove,
                                                constPrvalue, volatileOperand, volatileLvalueOperand, lvalueRefResult);
        // The viable members that beat every free candidate; the member call is dispatched over these only.
        std::vector<std::string> cxxPinnedMembers;
        if (compiler->IsCxxRecord(typeName))
        {
            compiler->TryBindCxxFunction(cxxFreeSourceName);
            bool operandIsRvalue = operandSource != nullptr && operandSource->IsRvalue;
            if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
                unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
            {
                const int lvalueKind = CxxArgumentLvalueKind(unaryCtx->castExpression());
                // A call (kind 2) is an rvalue unless it yields a reference (an lvalue): a const or a `T&` result.
                if (lvalueKind >= 0)
                    operandIsRvalue = lvalueKind == 2 ? (operandIsRvalue && !constOperand && !lvalueRefResult)
                                                      : lvalueKind != 1;
            }
            constOperand = constOperand || constPrvalue;
            const int receiverCv = (constOperand ? 1 : 0) | (volatileOperand ? 2 : 0);
            LLVMBackend::NamedVariable objectArg;
            objectArg.Primary = operand;
            objectArg.BaseType = structTy;
            objectArg.TypeAndValue.TypeName = typeName;
            objectArg.TypeAndValue.SetCxxConstRef(constOperand);
            objectArg.TypeAndValue.IsCxxPointeeVolatile = volatileOperand;
            objectArg.IsRvalue = operandIsRvalue;
            objectArg.CxxLvalueKind = operandIsRvalue ? 0 : 1;
            /*
             * Every zero-argument member of the class, the const twin of a pair included. Each is
             * judged by the one implicit-object rule (CxxImplicitObjectViable); an inherited member
             * binds through a derived-to-base conversion, so any viable exact free outranks it.
             */
            const std::string constTwinName = LLVMBackend::CxxConstTwinName(opName);
            bool memberNamed = false;
            bool membersInherited = false;
            std::vector<const LLVMBackend::FunctionSymbol*> zeroArgMembers;
            std::set<std::string> seenMembers;
            for (const std::string& tableName : { opName, constTwinName })
                if (const auto functions = compiler->functionTable.find(tableName);
                    functions != compiler->functionTable.end())
                    for (const auto& candidate : functions->second)
                    {
                        if (!candidate.IsMethod || candidate.Parameters.size() != 1
                            || candidate.Parameters[0].TypeName != typeName) continue;
                        memberNamed = true;
                        if (!seenMembers.insert(candidate.UniqueName).second
                            || !compiler->CxxImplicitObjectViable(receiverCv, operandIsRvalue, candidate))
                            continue;
                        zeroArgMembers.push_back(&candidate);
                        membersInherited = membersInherited
                            || (!candidate.CxxInheritedOwner.empty()
                                && candidate.CxxInheritedOwner != typeName);
                    }
            const bool memberReachable = !zeroArgMembers.empty();
            std::vector<const LLVMBackend::FunctionSymbol*> constFreeReferences;
            // By-value free overloads: an identity conversion, indistinguishable from any
            // viable member's implicit object binding (clang: ambiguous).
            std::set<const LLVMBackend::FunctionSymbol*> byValueFrees;
            // Rvalue-reference free overloads with their cv bits (const = 1, volatile = 2).
            std::map<const LLVMBackend::FunctionSymbol*, int> rvalueRefFrees;
            if (const auto functions = compiler->functionTable.find(opName);
                functions != compiler->functionTable.end())
                for (const auto& candidate : functions->second)
                {
                    if (candidate.IsMethod || !candidate.IsCxx || candidate.Parameters.size() != 1
                        || candidate.Parameters[0].TypeName != typeName) continue;
                    if (auto signatures = compiler->cxxFunctionSignatures_.find(cxxFreeSourceName);
                        signatures != compiler->cxxFunctionSignatures_.end())
                        for (const auto& raw : signatures->second)
                            if (raw.linkageName == candidate.UniqueName && !raw.paramSpellings.empty())
                            {
                                // Only a free overload this operand can bind ties: `S&` needs a
                                // mutable lvalue, `S&&` a mutable rvalue; `const S&` binds any.
                                const auto& spelling = raw.paramSpellings[0];
                                const bool rvalueRef = spelling.find("&&") != std::string::npos;
                                const bool lvalueRef = !rvalueRef && spelling.find('&') != std::string::npos;
                                const bool constSpelled = spelling.find("const") != std::string::npos;
                                const bool volatileSpelled = spelling.find("volatile") != std::string::npos;
                                bool bindable = true;
                                if (lvalueRef && !constSpelled) bindable = !operandIsRvalue && !constOperand;
                                else if (rvalueRef && !constSpelled) bindable = operandIsRvalue && !constOperand;
                                else if (rvalueRef) bindable = operandIsRvalue;
                                // A volatile operand binds only a volatile reference.
                                if (volatileOperand && (lvalueRef || rvalueRef) && !volatileSpelled)
                                    bindable = false;
                                // clang: a volatile prvalue binds no plain reference, a volatile lvalue no `&&`.
                                if (volatileOperand && lvalueRef && !volatileLvalueOperand)
                                    bindable = false;
                                if (volatileLvalueOperand && rvalueRef)
                                    bindable = false;
                                if (!bindable) continue;
                                constFreeReferences.push_back(&candidate);
                                if (!lvalueRef && !rvalueRef) byValueFrees.insert(&candidate);
                                if (rvalueRef)
                                    rvalueRefFrees[&candidate] = (constSpelled ? 1 : 0)
                                        | (volatileSpelled ? 2 : 0);
                            }
                }
            // An inherited member's derived-to-base binding loses to any viable exact free.
            if (membersInherited && !constFreeReferences.empty())
                return TryUnaryFreeOperatorOverload(operand, op, ctx, freeOperandStorage,
                                                    constOperand,
                                                    operandSource != nullptr && operandSource->IsExplicitMove,
                                                    constPrvalue, volatileOperand, volatileLvalueOperand, lvalueRefResult);
            std::vector<const LLVMBackend::FunctionSymbol*> tiedFreeCandidates;
            for (const auto* member : zeroArgMembers)
            {
                auto memberRanks = compiler->RankCxxConversionSequences({ objectArg }, *member);
                if (memberRanks.size() != 1 || memberRanks[0].rank != -2) continue;
                for (const auto* freeCandidate : constFreeReferences)
                {
                    auto freeRanks = compiler->RankCxxConversionSequences({ objectArg }, *freeCandidate);
                    if (freeRanks.size() != 1 || freeRanks[0].rank < 0) continue;
                    bool crossing = false;
                    if (byValueFrees.count(freeCandidate) != 0
                        || (compiler->CompareCxxConversionRanks(memberRanks, freeRanks, crossing) == 0
                            && !crossing))
                        tiedFreeCandidates.push_back(freeCandidate);
                }
            }
            bool ambiguousMemberFreeTie = false;
            for (const auto* tiedFree : tiedFreeCandidates)
            {
                bool memberBeatsFree = false;
                auto freeRanks = compiler->RankCxxConversionSequences({ objectArg }, *tiedFree);
                if (freeRanks.size() != 1 || freeRanks[0].rank < 0) continue;
                for (const auto* member : zeroArgMembers)
                {
                    auto memberRanks = compiler->RankCxxConversionSequences({ objectArg }, *member);
                    if (memberRanks.size() != 1 || memberRanks[0].rank != -2) continue;
                    bool crossing = false;
                    if (compiler->CompareCxxConversionRanks(memberRanks, freeRanks, crossing) == -1
                        && !crossing)
                        memberBeatsFree = true;
                }
                if (!memberBeatsFree) ambiguousMemberFreeTie = true;
            }
            if (ambiguousMemberFreeTie)
            {
                LogErrorContext(ctx, std::format(
                    "ambiguous C++ unary operator '{}': a member and a free overload are both viable and rank equally",
                    opName));
                return nullptr;
            }
            // No viable member: TryUnaryFreeOperatorOverload decides. A bindable free that strictly
            // outranks every viable member (clang: `const&` beats `const volatile`) is the pick.
            bool freeOutranksMembers = false;
            for (const auto* freeCandidate : constFreeReferences)
            {
                if (zeroArgMembers.empty()) break;
                auto freeRanks = compiler->RankCxxConversionSequences({ objectArg }, *freeCandidate);
                if (freeRanks.size() != 1 || freeRanks[0].rank < 0) continue;
                bool outranksAll = true;
                for (const auto* member : zeroArgMembers)
                {
                    auto memberRanks = compiler->RankCxxConversionSequences({ objectArg }, *member);
                    bool crossing = false;
                    if (memberRanks.size() != 1 || memberRanks[0].rank != -2
                        || compiler->CompareCxxConversionRanks(memberRanks, freeRanks, crossing) != 1
                        || crossing)
                        outranksAll = false;
                }
                freeOutranksMembers = freeOutranksMembers || outranksAll;
            }
            // An `S&&` free is unranked against a class object: compare by cv alone (a non-ref-qualified
            // member is exempt from [over.ics.rank] 3.2.3, leaving 3.2.6).
            bool rvalueRefTie = false;
            for (const auto& [freeCandidate, freeCvBits] : rvalueRefFrees)
            {
                const int freeCv = freeCvBits;
                bool tied = false;
                bool beaten = false;
                bool outranksAll = !zeroArgMembers.empty();
                for (const auto* member : zeroArgMembers)
                {
                    auto memberRanks = compiler->RankCxxConversionSequences({ objectArg }, *member);
                    if (memberRanks.size() != 1 || memberRanks[0].rank != -2) { outranksAll = false; continue; }
                    // 3.2.3 applies to an lvalue-ref-qualified member: the rvalue-ref free binding wins.
                    if (member->CxxRefQualifier == cflat_cinterop::CxxRefQualifierLValue) continue;
                    const int memberCv = memberRanks[0].second;
                    if (memberCv == freeCv) tied = true;
                    else if ((memberCv & freeCv) == memberCv) beaten = true;
                    if (!((freeCv & memberCv) == freeCv && freeCv != memberCv)) outranksAll = false;
                }
                if (tied && !beaten) rvalueRefTie = true;
                freeOutranksMembers = freeOutranksMembers || outranksAll;
            }
            if (rvalueRefTie)
            {
                LogErrorContext(ctx, std::format(
                    "ambiguous C++ unary operator '{}': a member and a free overload are both viable and rank equally",
                    opName));
                return nullptr;
            }
            if (memberNamed && (!memberReachable || freeOutranksMembers))
                return TryUnaryFreeOperatorOverload(operand, op, ctx, freeOperandStorage,
                                                    constOperand,
                                                    operandSource != nullptr && operandSource->IsExplicitMove,
                                                    constPrvalue, volatileOperand, volatileLvalueOperand, lvalueRefResult);
            // Member wins over every free: the member call must not re-rank the free candidates by name.
            for (const auto* member : zeroArgMembers)
                cxxPinnedMembers.push_back(member->UniqueName);
        }

        // Determine whether to pass the operand by pointer or by value.
        bool usePointer = false;
        {
            auto funcSym = compiler->functionTable.find(opName);
            if (funcSym != compiler->functionTable.end())
            {
                for (const auto& candidate : funcSym->second)
                {
                    if (!candidate.Parameters.empty()
                        && (!anyUnaryCandidate || candidate.Parameters.size() == 1)
                        && candidate.Parameters[0].TypeName == typeName
                        && isMemberReceiver(candidate)
                        && candidate.Parameters[0].Pointer)
                    {
                        usePointer = true;
                        break;
                    }
                }
            }
        }

        // Only the BY-POINTER receiver leaks: the by-value receiver is already registered by the
        // call-argument lowering, and registering it here too would destruct the temp twice.
        // The owned slot is the receiver: one object, mutated in place and destroyed once.
        llvm::Value* registeredReceiverTemp = usePointer && operandStorage == nullptr
            ? compiler->FindOperandHome(operand) : nullptr;
        bool receiverArmsAlreadyRegistered = inCallArgument_ && llvm::isa<llvm::PHINode>(operand);
        bool receiverTempAlreadyRegistered = receiverArmsAlreadyRegistered || registeredReceiverTemp != nullptr;
        if (usePointer && !receiverConsumes && !receiverArmsAlreadyRegistered && registeredReceiverTemp == nullptr
            && !IsOperatorReceiverJoin(operandStorage))
        {
            LLVMBackend::NamedVariable receiverNV;
            receiverNV.Primary = operand;
            receiverNV.BaseType = structTy;
            receiverNV.TypeAndValue.TypeName = typeName;
            registeredReceiverTemp = compiler->RegisterBorrowedOwningStructTemp(receiverNV, true);
            receiverTempAlreadyRegistered = true;
        }

        if (usePointer)
        {
            const bool cxxClass = compiler->IsCxxRecord(typeName)
                || compiler->generatedCxxRecords_.count(typeName) != 0;
            llvm::Value* tempAlloca = operandStorage != nullptr ? operandStorage : nullptr;
            // A read-only object whose class has a const twin of the operator calls that const
            // overload on the object itself (clang's pick); CreateOverloadedFunctionCall redirects.
                if (tempAlloca == nullptr && readOnlyStorage != nullptr && cxxClass)
                if (auto twin = compiler->functionTable.find(LLVMBackend::CxxConstTwinName(opName));
                    twin != compiler->functionTable.end()
                    && std::any_of(twin->second.begin(), twin->second.end(),
                           [&](const LLVMBackend::FunctionSymbol& c) {
                               return c.IsMethod && !c.Parameters.empty()
                                   && c.Parameters[0].TypeName == typeName;
                           }))
                    operandStorage = tempAlloca = readOnlyStorage;
            // An owning temp that was registered above is the one object: its own storage is a copy.
            if (registeredReceiverTemp != nullptr) tempAlloca = registeredReceiverTemp;
            if (tempAlloca == nullptr)
            {
                tempAlloca = compiler->CreateAlloca(structTy);
                compiler->CreateAssignment(operand, tempAlloca);
            }

            LLVMBackend::NamedVariable thisNV;
            thisNV.TypeAndValue.TypeName = typeName;
            thisNV.TypeAndValue.Pointer  = true;
            thisNV.TypeAndValue.IsCxxMutableField = mutableFieldReceiver;
            thisNV.TypeAndValue.SetPointeeConstBit(constOperand);
            thisNV.TypeAndValue.IsCxxPointeeVolatile = volatileOperand;
            thisNV.IsCxxUnaryOperatorReceiver = true;
            if (!cxxPinnedMembers.empty())
                thisNV.RareFields.mut().CxxPinnedMemberNames = cxxPinnedMembers;
            if (operandSource != nullptr && operandSource->CallerName == "this")
            {
                thisNV.CallerName = operandSource->CallerName;
                thisNV.FieldName = operandSource->FieldName;
            }
            if (operandSource != nullptr && !operandSource->IsRvalue)
                thisNV.ConstReceiverText = operandSource->CallerName.empty()
                    ? operandSource->TypeAndValue.VariableName : operandSource->CallerName.get();
            thisNV.Primary = tempAlloca;
            // An lvalue receiver lets C++ pick the non-const overload.
            if (tempAlloca == operandStorage) thisNV.Storage = operandStorage;
            if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
                unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
            {
                thisNV.CxxLvalueKind = CxxArgumentLvalueKind(unaryCtx->castExpression());
                // A call result (kind 2) is an rvalue unless it yields a const reference.
                if (thisNV.CxxLvalueKind == 2)
                    thisNV.IsRvalue = operandSource != nullptr && operandSource->IsRvalue && !constOperand && !lvalueRefResult;
                else
                    thisNV.IsRvalue = thisNV.CxxLvalueKind >= 0
                        ? thisNV.CxxLvalueKind != 1
                        : (operandSource != nullptr && operandSource->IsRvalue);
            }
            thisNV.CxxLvalueReceiver = (tempAlloca == operandStorage && operandStorage != nullptr
                && thisNV.CxxLvalueKind == 1)
                || (lvalueRefResult && thisNV.CxxLvalueKind == 2);
            thisNV.TernaryTempAlreadyRegistered = receiverTempAlreadyRegistered;
            // A CFlat member receiver borrows: `move` into it is refused, as a method call's is.
            thisNV.IsExplicitMove = operandExplicitMove
                && (receiverIsFreeParam || compiler->IsNativeOperandStruct(typeName));

            FlushCallPostfix();
            return compiler->CreateOverloadedFunctionCall(opName, { thisNV });
        }
        else
        {
            LLVMBackend::NamedVariable thisNV;
            thisNV.TypeAndValue.TypeName = typeName;
            thisNV.TypeAndValue.Pointer  = false;
            thisNV.TypeAndValue.IsCxxMutableField = mutableFieldReceiver;
            thisNV.TypeAndValue.SetCxxConstRef(constOperand);
            thisNV.TypeAndValue.IsCxxPointeeVolatile = volatileOperand;
            thisNV.Primary  = operand;
            thisNV.BaseType = structTy;
            thisNV.IsCxxUnaryOperatorReceiver = true;
            if (!cxxPinnedMembers.empty())
                thisNV.RareFields.mut().CxxPinnedMemberNames = cxxPinnedMembers;
            thisNV.TernaryTempAlreadyRegistered = receiverTempAlreadyRegistered;
            // A CFlat member receiver borrows: `move` into it is refused, as a method call's is.
            thisNV.IsExplicitMove = operandExplicitMove
                && (receiverIsFreeParam || compiler->IsNativeOperandStruct(typeName));
            // The receiver's value category decides which C++ overload binds (`S&` vs `S&&`).
            if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
                unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
            {
                thisNV.CxxLvalueKind = CxxArgumentLvalueKind(unaryCtx->castExpression());
                if (thisNV.CxxLvalueKind == 2)
                    thisNV.IsRvalue = operandSource != nullptr && operandSource->IsRvalue && !constOperand && !lvalueRefResult;
                else if (thisNV.CxxLvalueKind >= 0)
                    thisNV.IsRvalue = thisNV.CxxLvalueKind != 1;
            }
            if (operandSource != nullptr)
            {
                thisNV.CallerName = !operandSource->FieldName.empty()
                    ? operandSource->TypeAndValue.Rare.get().ParentVariableName
                    : operandSource->CallerName.get();
                thisNV.FieldName = operandSource->FieldName;
                thisNV.MovePathKey = operandSource->MovePathKey;
                thisNV.MovePathHasDynamicIndex = operandSource->MovePathHasDynamicIndex;
                thisNV.OwningStructName = operandSource->OwningStructName;
                thisNV.IsElementAccess = operandSource->IsElementAccess;
                thisNV.ConditionalMoveSources = operandSource->ConditionalMoveSources;
                thisNV.IsOwning = operandSource->IsOwning || operandSource->IsOwningStruct;
            }
            std::string consumedSource;
            if (receiverSinkConsumes && operandStorage != nullptr
                && !llvm::isa<llvm::PHINode>(operand) && !compiler->IsCxxRecord(typeName))
            {
                if (thisNV.FieldName.empty())
                    consumedSource = compiler->FindVariableNameByStorage(operandStorage);
                if (consumedSource.empty()) consumedSource = thisNV.CallerName;
                if (!consumedSource.empty())
                {
                    thisNV.Storage = operandStorage;
                    thisNV.CallerName = consumedSource;
                    thisNV.DeferMovedMark = true;
                    thisNV.ForceOperatorConsume = receiverSinkConsumes;
                    if (const auto* source = compiler->FindVariableByStorage(operandStorage))
                        thisNV.IsOwning = source->IsOwning || source->IsOwningStruct;
                }
            }
            FlushCallPostfix();
            llvm::Value* result = compiler->CreateOverloadedFunctionCall(opName, { thisNV });
            // Keep call lowering from retiring the source while it is still constructing the
            // operator argument; retire it as soon as the operator call has been emitted.
            if (!consumedSource.empty())
            {
                if (!thisNV.FieldName.empty())
                    compiler->MarkVariableFieldMoved(consumedSource, LLVMBackend::FieldMoveKey(thisNV));
                else if (!thisNV.IsElementAccess)
                    compiler->MarkVariableMoved(consumedSource);
            }
            return result;
        }
    }

// Unary `- + ! ~` on imported C++ classes and enums with a FREE operator. Mirrors the binary
// free-operator lookup: bind a namespace candidate lazily, then call the one-parameter overload.
// Anything without such a candidate answers nullptr and keeps the old fallbacks.
llvm::Value* MainListener::TryUnaryFreeOperatorOverload(
        llvm::Value* operand, const std::string& op,
        antlr4::ParserRuleContext* ctx, llvm::Value* operandStorage, bool operandIsConst, bool operandExplicitMove,
        bool operandIsConstPrvalue, bool operandIsVolatile, bool operandIsVolatileLvalue,
        bool operandIsLvalueRefResult, std::string importedEnumKey) {
        auto* compiler = Compiler(ctx);
        OperatorCallReinitScope reinitScope(compiler, ctx);
        if (operand != nullptr && !importedEnumKey.empty()
            && compiler->importedEnumTypes_.count(importedEnumKey) != 0
            && operand->getType()->isIntegerTy()
            && nativeConstantFoldDepth_ == 0)
        {
            static const std::set<std::string> enumUnaryOperators = {
                "~", "-", "+", "!"
            };
            if (enumUnaryOperators.count(op) == 0) return nullptr;
            const std::string opName = "operator" + op;
            const std::string base = importedEnumKey.substr(0, importedEnumKey.find('$'));
            const size_t dot = base.rfind('.');
            const std::string ns = dot == std::string::npos ? std::string() : base.substr(0, dot);
            auto hasUnboundEnumCandidate = [&](const std::string& sourceName) {
                auto signatures = compiler->cxxFunctionSignatures_.find(sourceName);
                if (signatures == compiler->cxxFunctionSignatures_.end()) return false;
                return std::any_of(signatures->second.begin(), signatures->second.end(),
                    [&](const LLVMBackend::CSigEntry& signature) {
                        if (!signature.isCxx || signature.params.size() != 1
                            || signature.paramSpellings.size() != 1
                            || compiler->ResolveEnumTypeName(
                                signature.params[0].TypeName) != importedEnumKey)
                            return false;
                        return true;
                    });
            };
            auto hasBoundEnumCandidate = [&](const std::string& tableName,
                                             const std::string& sourceName) {
                auto functions = compiler->functionTable.find(tableName);
                if (functions == compiler->functionTable.end()) return false;
                return std::any_of(functions->second.begin(), functions->second.end(),
                    [&](const LLVMBackend::FunctionSymbol& candidate) {
                        if (!candidate.IsCxx || candidate.IsMethod
                            || candidate.SourceName != sourceName
                            || candidate.Parameters.size() != 1
                            || compiler->ResolveEnumTypeName(
                                candidate.Parameters[0].TypeName) != importedEnumKey)
                            return false;
                        return true;
                    });
            };
            bool candidateFound = false;
            const std::vector<std::string> namespaces = ns.empty()
                ? std::vector<std::string>{ std::string() }
                : std::vector<std::string>{ ns, std::string() };
            for (const std::string& candidateNamespace : namespaces)
            {
                const std::string candidateSource = candidateNamespace.empty()
                    ? opName : candidateNamespace + "." + opName;
                if (!hasUnboundEnumCandidate(candidateSource)) continue;
                compiler->TryBindCxxFunction(candidateSource);
                const std::string candidateTable = candidateNamespace.empty()
                    ? "__cxx_free." + opName : candidateSource;
                if (hasBoundEnumCandidate(candidateTable, candidateSource))
                    candidateFound = true;
            }
            if (!candidateFound) return nullptr;

            const std::string requestName = (ns.empty()
                ? std::string("__cxx_free") : ns) + "." + opName;
            LLVMBackend::NamedVariable argument;
            argument.Primary = operand;
            argument.Storage = operandStorage;
            argument.BaseType = operand->getType();
            argument.TypeAndValue.TypeName = importedEnumKey;
            argument.TypeAndValue.IsScopedEnum = compiler->IsScopedEnumTypeName(importedEnumKey);
            argument.TypeAndValue.Rare.assign(&LLVMBackend::TypeAndValue::RareFieldGroup::EnumBacking,
                compiler->GetEnumBackingType(importedEnumKey));
            argument.TypeAndValue.SetCxxConstRef(operandIsConst);
            argument.IsRvalue = operandStorage == nullptr;
            argument.IsExplicitMove = operandExplicitMove;
            std::vector<LLVMBackend::NamedVariable> arguments{ argument };
            std::string registeredName;
            std::string requestError;
            if (compiler->RequestCxxFreeFunction(requestName, {}, arguments,
                    registeredName, requestError, op)
                && !registeredName.empty())
            {
                FlushCallPostfix();
                const std::string lookupName = ns.empty()
                    ? "__cxx_free." + opName : requestName;
                llvm::Value* result = CallOperatorWithoutExcluded(compiler->functionTable, compiler,
                    lookupName, registeredName, arguments, {});
                if (result != nullptr) RecordFileScopeIntegerCppOperatorSelection();
                return result;
            }
            if (compiler->LastCxxRequestClangRejected()
                && !compiler->LastCxxRequestNoViableAtRequest() && !requestError.empty())
            {
                LogErrorContext(ctx, requestError.starts_with("clang: ")
                    ? requestError : "clang: " + requestError);
                return nullptr;
            }
            return nullptr;
        }
        if (operand == nullptr || !operand->getType()->isStructTy()) return nullptr;
        auto* structTy = llvm::cast<llvm::StructType>(operand->getType());
        if (structTy->isLiteral() || !structTy->hasName()) return nullptr;
        const std::string typeName = structTy->getName().str();
        if (!compiler->IsCxxRecord(typeName)
            && compiler->generatedCxxRecords_.count(typeName) == 0)
            return nullptr;

        const std::string opName = "operator" + op;
        // Template arguments follow the first '$' and carry their own dots; the namespace
        // comes from the base name.
        const std::string base = typeName.substr(0, typeName.find('$'));
        const size_t dot = base.rfind('.');
        const std::string ns = dot == std::string::npos ? std::string() : base.substr(0, dot);
        const std::string sourceName = ns.empty() ? opName : ns + "." + opName;
        const std::string lookupName = ns.empty() ? "__cxx_free." + opName : sourceName;
        compiler->TryBindCxxFunction(sourceName);

        // The operand's own storage when it has one; a copy in a temporary otherwise.
        bool operandIsRvalue = operandStorage == nullptr;
        if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
            unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
        {
            const int8_t category = CxxArgumentLvalueKind(unaryCtx->castExpression());
            // A `T&` call result is an lvalue (clang); the call category alone reads it as an rvalue.
            if (category >= 0)
                operandIsRvalue = category != 1 && !(category == 2 && operandIsLvalueRefResult);
        }
        if (operandIsConst && !operandIsConstPrvalue)
            operandIsRvalue = false;
        // The address of a `T&` call result is the object its load reads (the call returns it).
        llvm::Value* lvalueSource = operandStorage;
        if (lvalueSource == nullptr && operandIsLvalueRefResult)
            if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(operand))
                lvalueSource = load->getPointerOperand();
        auto storageFor = [&]() -> llvm::Value* {
            if (lvalueSource != nullptr) return lvalueSource;
            auto* temp = compiler->CreateAlloca(structTy);
            compiler->CreateAssignment(operand, temp);
            return temp;
        };

        // A member operator template (any access) beside a free unary candidate taking this class
        // or a base: clang ranks the joint set, and an access or selected-body error is final.
        if (compiler->HasCxxMemberOperatorTemplateAnyAccess(typeName, opName))
        {
            if (!ns.empty()) compiler->TryBindCxxFunction(opName);
            auto hasFreeUnary = [&](const std::string& tableName, const std::string& source) {
                auto found = compiler->functionTable.find(tableName);
                if (found == compiler->functionTable.end()) return false;
                return std::any_of(found->second.begin(), found->second.end(), [&](const auto& candidate) {
                    return candidate.IsCxx && !candidate.IsMethod
                        && candidate.SourceName == source && candidate.Parameters.size() == 1
                        && (candidate.Parameters[0].TypeName == typeName
                            || compiler->IsCxxBaseOf(candidate.Parameters[0].TypeName, typeName));
                });
            };
            if (hasFreeUnary(lookupName, sourceName)
                || (!ns.empty() && hasFreeUnary("__cxx_free." + opName, opName)))
            {
                LLVMBackend::NamedVariable argument;
                argument.Primary = operand;
                argument.Storage = operandStorage;
                argument.BaseType = operand->getType();
                argument.TypeAndValue.TypeName = typeName;
                argument.TypeAndValue.SetCxxConstRef(operandIsConst);
                argument.TypeAndValue.IsCxxPointeeVolatile = operandIsVolatile;
                argument.IsRvalue = operandIsRvalue;
                argument.IsExplicitMove = operandExplicitMove;
                if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
                    unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
                    argument.CxxLvalueKind = CxxArgumentLvalueKind(unaryCtx->castExpression());
                std::vector<LLVMBackend::NamedVariable> arguments{ argument };
                std::string registeredName;
                std::string requestError;
                if (compiler->RequestCxxFreeFunction(sourceName, {}, arguments,
                        registeredName, requestError, op) && !registeredName.empty())
                {
                    FlushCallPostfix();
                    if (llvm::Value* selected = CallOperatorWithoutExcluded(
                            compiler->functionTable, compiler, lookupName,
                            registeredName, arguments, {}))
                        return selected;
                }
                else if (compiler->LastCxxRequestClangRejected()
                    && !compiler->LastCxxRequestNoViableAtRequest()
                    && !requestError.empty())
                {
                    LogErrorContext(ctx, requestError.starts_with("clang: ")
                        ? requestError : "clang: " + requestError);
                    return nullptr;
                }
            }
        }

        if (!ns.empty())
        {
            compiler->TryBindCxxFunction(opName);
            auto hasExactFree = [&](const std::string& tableName, const std::string& source) {
                auto found = compiler->functionTable.find(tableName);
                if (found == compiler->functionTable.end()) return false;
                return std::any_of(found->second.begin(), found->second.end(), [&](const auto& candidate) {
                    return candidate.IsCxx && !candidate.IsMethod
                        && candidate.SourceName == source && candidate.Parameters.size() == 1
                        && candidate.Parameters[0].TypeName == typeName;
                });
            };
            if (hasExactFree(lookupName, sourceName)
                && hasExactFree("__cxx_free." + opName, opName))
            {
                LLVMBackend::NamedVariable argument;
                argument.Primary = operand;
                argument.Storage = operandStorage;
                argument.BaseType = operand->getType();
                argument.TypeAndValue.TypeName = typeName;
                argument.TypeAndValue.SetCxxConstRef(operandIsConst);
                argument.TypeAndValue.IsCxxPointeeVolatile = operandIsVolatile;
                argument.IsRvalue = operandIsRvalue;
                argument.IsExplicitMove = operandExplicitMove;
                if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
                    unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
                    argument.CxxLvalueKind = CxxArgumentLvalueKind(unaryCtx->castExpression());
                std::vector<LLVMBackend::NamedVariable> arguments{ argument };
                std::string registeredName;
                std::string requestError;
                if (compiler->RequestCxxFreeFunction(sourceName, {}, arguments,
                        registeredName, requestError, op) && !registeredName.empty())
                {
                    FlushCallPostfix();
                    if (llvm::Value* selected = CallOperatorWithoutExcluded(
                            compiler->functionTable, compiler, lookupName,
                            registeredName, arguments, {}))
                        return selected;
                }
                else if (compiler->LastCxxRequestClangRejected()
                    && !compiler->LastCxxRequestNoViableAtRequest()
                    && !requestError.empty())
                {
                    LogErrorContext(ctx, requestError.starts_with("clang: ")
                        ? requestError : "clang: " + requestError);
                    return nullptr;
                }
            }
        }

        // HJLEFT: no free candidate takes this class, but one takes another C++ class this
        // operand converts to (`operator T&() &` / `operator T() &&`): clang picks the conversion.
        if (compiler->HasImplicitClassConversionOperator(typeName))
        {
            bool ownClassCandidate = false;
            bool otherClassCandidate = false;
            if (auto found = compiler->functionTable.find(lookupName); found != compiler->functionTable.end())
                for (const auto& candidate : found->second)
                {
                    if (!candidate.IsCxx || candidate.IsMethod || candidate.SourceName != sourceName
                        || candidate.Parameters.size() != 1) continue;
                    const std::string& param = candidate.Parameters[0].TypeName;
                    if (param == typeName || compiler->IsCxxBaseOf(param, typeName)) ownClassCandidate = true;
                    else if (compiler->IsCxxRecord(param)) otherClassCandidate = true;
                }
            if (!ownClassCandidate && otherClassCandidate)
            {
                LLVMBackend::NamedVariable argument;
                argument.Primary = operand;
                argument.Storage = operandStorage;
                argument.BaseType = operand->getType();
                argument.TypeAndValue.TypeName = typeName;
                argument.TypeAndValue.SetCxxConstRef(operandIsConst);
                argument.TypeAndValue.IsCxxPointeeVolatile = operandIsVolatile;
                argument.IsRvalue = operandIsRvalue;
                argument.IsExplicitMove = operandExplicitMove;
                if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
                    unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
                    argument.CxxLvalueKind = CxxArgumentLvalueKind(unaryCtx->castExpression());
                std::vector<LLVMBackend::NamedVariable> arguments{ argument };
                std::string registeredName;
                std::string requestError;
                if (compiler->RequestCxxFreeFunction(sourceName, {}, arguments,
                        registeredName, requestError, op) && !registeredName.empty())
                {
                    FlushCallPostfix();
                    if (llvm::Value* selected = CallOperatorWithoutExcluded(
                            compiler->functionTable, compiler, lookupName,
                            registeredName, arguments, {}))
                        return selected;
                }
                else if (compiler->LastCxxRequestClangRejected()
                    && !compiler->LastCxxRequestNoViableAtRequest()
                    && !requestError.empty())
                {
                    LogErrorContext(ctx, requestError.starts_with("clang: ")
                        ? requestError : "clang: " + requestError);
                    return nullptr;
                }
            }
        }

        bool candidateFound = false;
        bool reference = false;
        bool mutableReference = false;
        bool bindsRvalue = false;
        bool byValueCandidate = false;
        bool constLvalueReferenceCandidate = false;
        std::set<std::string> mutableReferenceLinkages;
        // A cv-qualified operand: the free overloads clang would refuse for the cv mismatch are dropped.
        std::set<std::string> cvRejectedLinkages;
        bool cvViable = false;
        // By-value copy of a volatile LVALUE: clang's copy-initialization decides. Only a refusal
        // with no viable constructor drops the candidate; other refusals stay for the call.
        llvm::Value* volatileCopySource = lvalueSource;
        std::optional<bool> volatileCopyViable;
        auto volatileLvalueCopyViable = [&]() -> bool {
            if (volatileCopyViable.has_value()) return *volatileCopyViable;
            LLVMBackend::NamedVariable probe;
            probe.Primary = operand;
            probe.Storage = volatileCopySource;
            probe.BaseType = structTy;
            probe.TypeAndValue.TypeName = typeName;
            probe.TypeAndValue.IsCxxPointeeVolatile = true;
            probe.TypeAndValue.SetCxxConstRef(operandIsConst);
            probe.IsRvalue = false;
            std::string wrapperName;
            std::string wrapperError;
            bool noViableCandidate = false;
            const bool hasViableCandidate = compiler->RequestCxxVariadicConstructor(typeName,
                { probe }, wrapperName, wrapperError, /*copyInit*/ true, &noViableCandidate)
                || !noViableCandidate;
            volatileCopyViable = hasViableCandidate;
            return hasViableCandidate;
        };
        if (auto fit = compiler->functionTable.find(lookupName);
            fit != compiler->functionTable.end())
        {
            for (const auto& candidate : fit->second)
            {
                if (candidate.IsMethod || candidate.Parameters.size() != 1
                    || candidate.SourceName != sourceName
                    || candidate.Parameters[0].TypeName != typeName) continue;
                candidateFound = true;
                bool rawReference = false;
                bool rawMutable = false;
                bool rawConstReference = false;
                bool rawVolatile = false;
                bool rawRvalueRef = false;
                bool rawConst = false;
                bool rawSeen = false;
                if (auto rawIt = compiler->cxxFunctionSignatures_.find(candidate.SourceName);
                    rawIt != compiler->cxxFunctionSignatures_.end())
                    for (const auto& raw : rawIt->second)
                        if (raw.linkageName == candidate.UniqueName && !raw.paramSpellings.empty())
                        {
                            const auto& spelling = raw.paramSpellings[0];
                            rawSeen = true;
                            rawReference = spelling.find('&') != std::string::npos;
                            rawVolatile = spelling.find("volatile") != std::string::npos;
                            rawRvalueRef = spelling.find("&&") != std::string::npos;
                            rawConst = spelling.find("const") != std::string::npos;
                            rawMutable = rawReference && !rawRvalueRef && !rawConst;
                            rawConstReference = rawReference && !rawRvalueRef && rawConst;
                        }
                if (operandIsVolatile || operandIsConst)
                {
                    // clang: a volatile operand binds only a volatile reference; a by-value copy of
                    // a volatile lvalue needs a constructor that accepts it (a prvalue elides).
                    const bool byValueParam = !rawReference && !candidate.Parameters[0].Pointer;
                    // clang: a volatile lvalue binds only a volatile `&`; a volatile prvalue binds
                    // only a volatile `&&` (`const volatile S&` refuses it), never a plain reference.
                    const bool volatileRefBinds = rawVolatile
                        && (operandIsVolatileLvalue ? !rawRvalueRef : rawRvalueRef);
                    const bool volatileRefused = operandIsVolatile
                        && ((rawSeen && rawReference && !volatileRefBinds)
                            || (byValueParam && operandIsVolatileLvalue && volatileCopySource != nullptr
                                && !volatileLvalueCopyViable()));
                    // clang: a const operand never binds a non-const `T&&` (the cv would be dropped).
                    const bool constRvalueRefused = operandIsConst && rawSeen && rawRvalueRef && !rawConst;
                    if (volatileRefused || constRvalueRefused)
                    {
                        cvRejectedLinkages.insert(candidate.UniqueName);
                        continue;
                    }
                    cvViable = true;
                }
                reference = reference || rawReference || candidate.Parameters[0].Pointer;
                byValueCandidate = byValueCandidate || (rawSeen
                    ? !rawReference : !candidate.Parameters[0].Pointer);
                constLvalueReferenceCandidate = constLvalueReferenceCandidate || (rawSeen
                    ? rawConstReference
                    : candidate.Parameters[0].CxxConstRef()
                        && !candidate.Parameters[0].IsRvalueRef);
                // No recorded spelling: the mapped alias flags decide, as in the binary path.
                if (!rawSeen)
                    rawMutable = candidate.IsCxx && candidate.Parameters[0].IsAlias
                        && !candidate.Parameters[0].CxxConstRef()
                        && !candidate.Parameters[0].IsRvalueRef
                        && !candidate.Parameters[0].IsCxxRefToPointer;
                if (rawMutable)
                {
                    mutableReference = true;
                    mutableReferenceLinkages.insert(candidate.UniqueName);
                }
                else bindsRvalue = true;
            }
        }

        if (byValueCandidate && constLvalueReferenceCandidate)
            LogErrorContext(ctx, std::format(
                "ambiguous C++ unary operator '{}': by-value and const-reference overloads are equally viable",
                opName));
        // A refused non-template free must not win the call: the function TEMPLATE decides with
        // those frees excluded from the overload set (clang: `const T&` deduces the cv it needs).
        std::set<std::string> excludedLinkages = cvRejectedLinkages;
        if (operandIsConst || operandIsRvalue)
            excludedLinkages.insert(mutableReferenceLinkages.begin(), mutableReferenceLinkages.end());
        // The namespace may still declare the operator as a function TEMPLATE over the operand's
        // class template: instantiate one for THIS operand through the same generated-wrapper path
        // an ordinary C++ template call uses. nullptr = no template binds (nothing was emitted).
        auto tryFunctionTemplate = [&]() -> llvm::Value* {
            if (!compiler->HasCxxFunctionTemplate(sourceName)) return nullptr;
            LLVMBackend::NamedVariable arg;
            arg.Primary = operand;
            arg.Storage = storageFor();
            arg.BaseType = operand->getType();
            arg.TypeAndValue.TypeName = typeName;
            arg.TypeAndValue.SetCxxConstRef(operandIsConst);
            arg.TypeAndValue.IsCxxPointeeVolatile = operandIsVolatile;
            arg.IsRvalue = operandIsRvalue;
            arg.IsExplicitMove = operandExplicitMove;
            if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
                unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
                arg.CxxLvalueKind = CxxArgumentLvalueKind(unaryCtx->castExpression());
            if (ctx != nullptr)
                for (auto* child : ctx->children)
                    if (auto* rule = TreeAs<antlr4::ParserRuleContext>(child))
                        arg.CxxLvalueKind = CxxArgumentLvalueKind(rule);
            std::vector<LLVMBackend::NamedVariable> templateArgs{ arg };
            std::string registeredName;
            std::string templateError;
            if (!compiler->RequestCxxFunctionTemplate(sourceName, {}, {}, templateArgs, {},
                                                     registeredName, templateError)
                || registeredName.empty())
                return nullptr;
            FlushCallPostfix();
            llvm::Value* result = CallOperatorWithoutExcluded(compiler->functionTable, compiler, lookupName, registeredName, templateArgs, excludedLinkages);
            if (result != nullptr) TrackOwnedStringOperatorResult(compiler, result);
            return result;
        };

        // Every non-template free was cv-refused: the template is the only candidate left.
        if ((operandIsVolatile || operandIsConst) && candidateFound && !cvViable)
        {
            if (llvm::Value* viaTemplate = tryFunctionTemplate()) return viaTemplate;
            LogErrorContext(ctx, std::format(
                "C++ '{}' has no viable overload: the cv-qualified operand binds no free overload",
                opName));
        }

        if (!candidateFound) return tryFunctionTemplate();

        if (mutableReference && !bindsRvalue && (operandIsConst || operandIsRvalue))
        {
            // A const or rvalue operand cannot bind the mutable reference: a template may still bind.
            if (llvm::Value* viaTemplate = tryFunctionTemplate()) return viaTemplate;
            const std::string reason = operandIsConst ? "the operand is const"
                                                       : "the operand is an rvalue";
            LogErrorContext(ctx, std::format(
                "C++ '{}' has no viable overload: '{}' was rejected because {} and requires a non-const lvalue reference",
                opName, opName + "(" + typeName + "&)", reason));
        }

        LLVMBackend::NamedVariable arg;
        arg.Primary = operand;
        arg.Storage = operandStorage;
        arg.BaseType = operand->getType();
        arg.TypeAndValue.TypeName = typeName;
        arg.TypeAndValue.Pointer = reference;
        arg.TypeAndValue.SetCxxConstRef(operandIsConst);
        arg.IsRvalue = operandIsRvalue;
        arg.IsExplicitMove = operandExplicitMove;
        if (auto* unaryCtx = RuleAs<CFlatParser::UnaryExpressionContext>(ctx);
            unaryCtx != nullptr && unaryCtx->castExpression() != nullptr)
            arg.CxxLvalueKind = CxxArgumentLvalueKind(unaryCtx->castExpression());
        if (reference)
        {
            // The argument IS the address for a reference parameter.
            arg.Primary = storageFor();
            arg.Storage = arg.Primary;
            arg.BaseType = structTy;
        }
        FlushCallPostfix();
        llvm::Value* result = nullptr;
        if (excludedLinkages.empty() || compiler->functionTable.count(lookupName) != 0)
            result = CallOperatorWithoutExcluded(compiler->functionTable, compiler, lookupName, lookupName, { arg }, excludedLinkages);
        if (result != nullptr) TrackOwnedStringOperatorResult(compiler, result);
        return result;
    }

bool MainListener::TryImportedEnumPostfixOperator(
        const LLVMBackend::NamedVariable& operandSource, llvm::Value* operandStorage,
        const std::string& op, antlr4::ParserRuleContext* ctx)
{
        if (nativeConstantFoldDepth_ != 0 || operandStorage == nullptr
            || (op != "++" && op != "--"))
            return false;

        auto* compiler = Compiler(ctx);
        const std::string enumKey = CxxImportedEnumKey(compiler,
            operandSource.TypeAndValue.TypeName,
            operandSource.TypeAndValue.Pointer ? 1 : 0, nullptr);
        if (enumKey.empty()) return false;

        const std::string opName = "operator" + op;
        const std::string base = enumKey.substr(0, enumKey.find('$'));
        const size_t dot = base.rfind('.');
        const std::string ns = dot == std::string::npos ? std::string() : base.substr(0, dot);
        const std::vector<std::string> namespaces = ns.empty()
            ? std::vector<std::string>{ std::string() }
            : std::vector<std::string>{ ns, std::string() };
        bool candidateFound = false;
        for (const std::string& candidateNamespace : namespaces)
        {
            const std::string sourceName = candidateNamespace.empty()
                ? opName : candidateNamespace + "." + opName;
            auto signatures = compiler->cxxFunctionSignatures_.find(sourceName);
            if (signatures == compiler->cxxFunctionSignatures_.end()) continue;
            candidateFound = std::any_of(signatures->second.begin(), signatures->second.end(),
                [&](const LLVMBackend::CSigEntry& signature) {
                    return signature.isCxx && signature.params.size() == 1
                        && signature.params[0].IsAlias && signature.params[0].Pointer
                        && signature.params[0].PointerDepth == 0
                        && !signature.params[0].IsRvalueRef
                        && !signature.params[0].CxxConstRef()
                        && compiler->ResolveEnumTypeName(signature.params[0].TypeName) == enumKey;
                });
            if (candidateFound) break;
        }
        if (!candidateFound) return false;

        LLVMBackend::NamedVariable lvalueSource = operandSource;
        lvalueSource.Primary = nullptr;
        lvalueSource.Storage = operandStorage;
        llvm::Value* operand = LoadNamedVariable(lvalueSource);
        if (operand == nullptr || operand->getType()->isPointerTy())
            return false;

        LLVMBackend::NamedVariable argument;
        argument.Primary = operand;
        argument.Storage = operandStorage;
        argument.BaseType = operand->getType();
        argument.TypeAndValue = operandSource.TypeAndValue;
        argument.TypeAndValue.TypeName = enumKey;
        argument.TypeAndValue.VariableName.clear();
        argument.TypeAndValue.Pointer = false;
        argument.TypeAndValue.ElemPointer = false;
        argument.TypeAndValue.PointerDepth = 0;
        argument.TypeAndValue.IsScopedEnum = compiler->IsScopedEnumTypeName(enumKey);
        argument.TypeAndValue.Rare.assign(&LLVMBackend::TypeAndValue::RareFieldGroup::EnumBacking,
            compiler->GetEnumBackingType(enumKey));
        argument.CxxLvalueKind = argument.TypeAndValue.IsAlias
                && !argument.TypeAndValue.IsRvalueRef ? 2
            : operandSource.IsRvalue ? 0 : 1;
        argument.IsRvalue = argument.CxxLvalueKind == 0;
        argument.IsExplicitMove = operandSource.IsExplicitMove;

        std::vector<LLVMBackend::NamedVariable> arguments{ argument };

        const std::string requestName = (ns.empty() ? "__cxx_free" : ns) + "." + opName;
        std::string registeredName;
        std::string requestError;
        if (compiler->RequestCxxFreeFunction(requestName, {}, arguments,
                registeredName, requestError, op)
            && !registeredName.empty())
        {
            FlushCallPostfix();
            const std::string lookupName = ns.empty() ? "__cxx_free." + opName : requestName;
            CallOperatorWithoutExcluded(compiler->functionTable, compiler,
                lookupName, registeredName, arguments, {});
            return true;
        }
        if (requestError.empty())
            requestError = std::format("C++ prefix operator '{}' could not be bound", opName);
        LogErrorContext(ctx, requestError.starts_with("clang: ")
            ? requestError : "clang: " + requestError);
        return true;
    }

// Built-in unary `- + ~ !` on an imported C++ class reaches its operand through ONE implicit
// conversion function to an arithmetic type, exactly like C++: the operand becomes that value
// (integral promotion applied for `- + ~`) and the caller continues on the scalar. Runs after
// operator lookup, so a real member / free operator always wins; explicit conversion functions
// never take part. Returns 0 = not applicable, 1 = converted, 2 = an error was reported.
int MainListener::ConvertUnaryOperandViaImplicitConversion(
        llvm::Value*& value, LLVMBackend::NamedVariable& namedVar, const std::string& op,
        antlr4::ParserRuleContext* ctx) {
        auto* compiler = Compiler(ctx);
        if (value == nullptr || !value->getType()->isStructTy()) return 0;
        auto* structTy = llvm::cast<llvm::StructType>(value->getType());
        if (structTy->isLiteral() || !structTy->hasName()) return 0;
        const std::string typeName = structTy->getName().str();
        if (!compiler->IsCxxRecord(typeName)
            && compiler->generatedCxxRecords_.count(typeName) == 0)
            return 0;
        compiler->EnsureCxxConversionOperatorsProjected(typeName);
        const auto* info = compiler->GetCxxClassInfo(typeName);
        if (info == nullptr) return 0;
        std::vector<std::string> names;
        std::vector<std::string> projectedNames;
        LLVMBackend::TypeAndValue target;
        bool targetIsReferenceResult = false;
        std::set<std::string> visited;
        auto collect = [&](auto&& self, const std::string& owner) -> void {
            if (!visited.insert(owner).second) return;
            if (auto record = compiler->cxxRecordEntries_.find(owner);
                record != compiler->cxxRecordEntries_.end())
            {
                for (const auto& member : Pin(record->second.members))
                {
                    LLVMBackend::TypeAndValue returnType;
                    if (!member.isConversion || member.isExplicit || member.isDeleted
                        || !member.bindRefusal.empty()
                        || !compiler->MapCTypeToTypeAndValue(
                            member.retType, returnType, /*cxxBoundary*/ true))
                        continue;
                    const bool referenceResult = member.retType.find('&') != std::string::npos;
                    const bool scalarResult = returnType.IsPrimitive()
                        && (!returnType.Pointer || (returnType.IsAlias && referenceResult));
                    const bool pointerResult = op == "+" && returnType.Pointer
                        && !returnType.ElemPointer && !returnType.IsFunctionPointer;
                    if (!scalarResult && !pointerResult)
                        continue;
                    std::string spelling = returnType.IsPrimitive() && !returnType.Pointer
                        ? CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(returnType.TypeName))
                        : SpellType(*compiler, returnType);
                    const std::string projectedName = spelling.empty()
                        ? member.name : "operator " + spelling;
                    if (std::find(names.begin(), names.end(), member.name) == names.end())
                    {
                        names.push_back(member.name);
                        projectedNames.push_back(projectedName);
                        target = returnType;
                        targetIsReferenceResult = referenceResult;
                    }
                }
                for (const auto& base : record->second.bases)
                {
                    const std::string baseName = compiler->ResolveCxxBaseRecordName(base);
                    if (!baseName.empty()) self(self, baseName);
                }
            }
        };
        collect(collect, typeName);
        if (names.empty())
            return 0;
        if (names.size() > 1)
        {
            std::sort(names.begin(), names.end());
            std::string candidates;
            for (const auto& name : names)
                candidates += (candidates.empty() ? std::string() : std::string(" and "))
                    + "'" + name + "'";
            LogErrorContext(ctx, std::format(
                "ambiguous implicit conversion for built-in operator '{}': {} "
                "are viable conversion functions", op, candidates));
            return 2;
        }
        if (target.Pointer && targetIsReferenceResult)
        {
            target.DropCxxRef();
            target.Pointer = false;
            target.IsAlias = false;
        }
        target.VariableName.clear();
        // `~` has no floating-point built-in.
        if (op == "~" && target.IsFloatingPoint() != -1) return 0;
        LLVMBackend::NamedVariable conversionArg;
        conversionArg.Primary = value;
        conversionArg.Storage = compiler->StorageOfLoadedCxxObject(value);
        conversionArg.BaseType = value->getType();
        conversionArg.TypeAndValue.TypeName = typeName;
        // HJBUILT: a prvalue operand takes its `operator T&&() &&`, as in the binary path.
        conversionArg.IsRvalue = namedVar.IsRvalue;
        std::string conversionName;
        std::set<std::string> visitedConversionOwners;
        auto findConversionFunction = [&](auto&& self, const std::string& owner) -> void {
            if (!visitedConversionOwners.insert(owner).second) return;
            auto record = compiler->cxxRecordEntries_.find(owner);
            if (record == compiler->cxxRecordEntries_.end()) return;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion) continue;
                LLVMBackend::TypeAndValue ret;
                if (!compiler->MapCTypeToTypeAndValue(member.retType, ret, true)) continue;
                const bool isReference = member.retType.find('&') != std::string::npos;
                if (ret.TypeName != target.TypeName || isReference != targetIsReferenceResult
                    || (!isReference && ret.Pointer != target.Pointer)) continue;
                std::string projectedName = member.name;
                std::string spelling = ret.IsPrimitive() && !ret.Pointer
                    ? CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(ret.TypeName))
                    : SpellType(*compiler, ret);
                if (!spelling.empty()) projectedName = "operator " + spelling;
                for (const std::string& name : { projectedName, member.name })
                    for (const std::string& candidateName : { owner + "." + name, name })
                        if (compiler->GetFunction(candidateName))
                        {
                            conversionName = candidateName;
                            return;
                        }
            }
            for (const auto& base : record->second.bases)
            {
                const std::string baseName = compiler->ResolveCxxBaseRecordName(base);
                if (!baseName.empty()) self(self, baseName);
                if (!conversionName.empty()) return;
            }
        };
        findConversionFunction(findConversionFunction, typeName);
        if (conversionName.empty()) conversionName = projectedNames.front();
        if (!compiler->GetFunction(conversionName))
        {
            const std::string qualifiedName = typeName + "." + conversionName;
            if (!compiler->GetFunction(qualifiedName))
                return 0;
            conversionName = qualifiedName;
        }
        const auto savedReturnType = compiler->lastCallReturnType;
        const bool savedReturnsOwned = compiler->lastCallReturnsOwned;
        const bool savedOwningResult = compiler->lastOwningResult;
        llvm::Value* converted = nullptr;
        if (!target.Pointer && !targetIsReferenceResult)
            converted = compiler->ConvertViaImplicitConversionOperator(value, target, &conversionArg);
        if (converted == nullptr)
            converted = compiler->CreateOverloadedFunctionCall(conversionName,
                                                                 { conversionArg }, true);
        const auto conversionReturnType = compiler->lastCallReturnType;
        compiler->lastCallReturnType = savedReturnType;
        compiler->lastCallReturnsOwned = savedReturnsOwned;
        compiler->lastOwningResult = savedOwningResult;
        if (converted == nullptr) return 0;
        if (targetIsReferenceResult && converted->getType()->isPointerTy())
        {
            auto valueType = conversionReturnType;
            valueType.DropCxxRef();
            valueType.Pointer = false;
            valueType.PointerDepth = 0;
            valueType.ElemPointer = false;
            valueType.IsAlias = false;
            valueType.IsRvalueRef = false;
            valueType.IsCxxRefToPointer = false;
            auto* llvmValueType = compiler->GetType(valueType);
            if (llvmValueType == nullptr) return 0;
            converted = compiler->builder->CreateLoad(llvmValueType, converted,
                                                       "cxx.unary.conversion.ref");
        }
        namedVar.TypeAndValue = target;
        namedVar.BaseType = nullptr;
        if (op != "!" && converted->getType()->isIntegerTy())
        {
            // C integral promotion: bool / 8 / 16 bit operands become a signed i32.
            const bool isUnsigned = target.IsUnsignedInteger() != -1;
            if (converted->getType()->isIntegerTy(1))
            {
                converted = compiler->builder->CreateZExt(converted, compiler->builder->getInt32Ty());
                namedVar.TypeAndValue.TypeName = "i32";
            }
            else if (converted->getType()->getIntegerBitWidth() < 32)
            {
                converted = compiler->PromoteToInt(converted, isUnsigned);
                namedVar.TypeAndValue.TypeName = "i32";
            }
        }
        value = converted;
        return 1;
    }

// A first-class struct operand with no operator overload cannot be negated or complemented:
// report it instead of emitting integer IR on a struct (a module verification failure).
bool MainListener::ReportMissingUnaryStructOperator(antlr4::ParserRuleContext* ctx,
                                                    llvm::Value* operand, const std::string& op)
{
        if (operand == nullptr || !operand->getType()->isStructTy()) return false;
        auto* structTy = llvm::cast<llvm::StructType>(operand->getType());
        std::string typeName = structTy->hasName() ? structTy->getName().str() : std::string();
        std::string shown = typeName.empty() ? std::string() : SpellType(*Compiler(ctx),
            LLVMBackend::TypeAndValue{ .TypeName = typeName });
        if (shown.empty()) shown = typeName;
        if (std::string note = Compiler(ctx)->CxxMemberThroughNonPublicBaseNote(typeName, "operator" + op);
            !note.empty())
        {
            LogErrorContext(ctx, std::format("no operator '{}' for type '{}': {}", op, shown, note));
            return true;
        }
        LogErrorContext(ctx, std::format("no operator '{}' for type '{}'", op, shown));
        return true;
    }

void MainListener::TrackOwnedStringOperatorResult(LLVMBackend* compiler, llvm::Value* result) {
        if (result == nullptr || !compiler->lastCallReturnsOwned) return;
        auto* strTy = llvm::StructType::getTypeByName(*compiler->context, "string");
        if (strTy != nullptr && result->getType() == strTy)
            compiler->RegisterOwnedStringTemp(result);
    }

void MainListener::RegisterBorrowedStringOperandTemp(LLVMBackend* compiler, llvm::Value* operand) {
        if (operand == nullptr || !compiler->IsProducedTempValue(operand)) return;
        auto* strTy = llvm::StructType::getTypeByName(*compiler->context, "string");
        if (strTy != nullptr && operand->getType() == strTy)
            compiler->RegisterOwnedStringTemp(operand);
    }

bool MainListener::IsComparisonOperatorText(const std::string& op) {
        return op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">="
            || op == "<=>";
    }

llvm::Value* MainListener::TryPointerLhsOperatorOverload(
        llvm::Value* lvalue, const std::string& op, llvm::Value* rvalue,
        antlr4::ParserRuleContext* ctx, llvm::Type* lhsElemType) {
        auto* compiler = Compiler(ctx);
        OperatorCallReinitScope reinitScope(compiler, ctx);

        // LOAD-BEARING: the RHS must NOT be pointer-typed. Both-pointer operands (including
        // `p == nullptr`) always stay on the builtin address comparison and never dispatch.
        if (!rvalue || rvalue->getType()->isPointerTy()) return nullptr;
        if (!IsComparisonOperatorText(op)) return nullptr;

        std::string opName = "operator" + op;
        std::string pointee = ConcreteStructNameFromElemType(lhsElemType, compiler);
        if (!pointee.empty()) compiler->EnsureCxxMemberProjected(pointee, opName);

        if (!pointee.empty() && compiler->GetFunction(opName))
        {
            auto funcSym = compiler->functionTable.find(opName);
            if (funcSym != compiler->functionTable.end())
            {
                for (const auto& candidate : funcSym->second)
                {
                    if (candidate.Parameters.empty()) continue;
                    if (candidate.Parameters[0].TypeName != pointee || !candidate.Parameters[0].Pointer) continue;

                    LLVMBackend::NamedVariable thisNV;
                    thisNV.TypeAndValue.TypeName = pointee;
                    thisNV.TypeAndValue.Pointer  = true;
                    thisNV.Primary  = lvalue;
                    thisNV.BaseType = lhsElemType;

                    LLVMBackend::NamedVariable rightNV;
                    rightNV.Primary  = rvalue;
                    rightNV.BaseType = rvalue->getType();
                    if (auto* rst = llvm::dyn_cast<llvm::StructType>(rvalue->getType()))
                        if (!rst->isLiteral() && rst->hasName())
                            rightNV.TypeAndValue.TypeName = rst->getName().str();

                    // The operator expression is the site key codegen's choice is recorded under.
                    compiler->pendingCallSite_ = ctx;
                    auto* result = compiler->CreateOverloadedFunctionCall(opName, { thisNV, rightNV });
                    compiler->pendingCallSite_ = nullptr;
                    TrackOwnedStringOperatorResult(compiler, result);
                    return result;
                }
            }
        }

        // A struct-valued RHS can never reach a valid builtin comparison against a pointer,
        // so name the failure here instead of emitting a malformed icmp.
        if (rvalue->getType()->isStructTy())
        {
            // The reversed probe of `class op pointer` stays silent: the forward path names the failure.
            if (reversedPointerProbeDepth_ > 0) return nullptr;
            std::string lhsName = pointee.empty() ? "pointer" : pointee + "*";
            auto* rst = llvm::cast<llvm::StructType>(rvalue->getType());
            std::string rhsName = (!rst->isLiteral() && rst->hasName()) ? rst->getName().str() : "struct";
            LogErrorContext(ctx, std::format(
                "no overload of '{}' matches operands '{}' and '{}'; overloaded operators dispatch on a struct value "
                "or struct pointer left operand with a matching declared overload", opName, lhsName, rhsName));
            return nullptr;
        }

        return nullptr;
    }

bool MainListener::CxxCommaOperatorDeclared(const std::string& typeName, llvm::Value* value)
{
        auto* compiler = Compiler();
        const std::string type = compiler->ResolveTypeAlias(typeName);
        const bool record = value->getType()->isStructTy() && compiler->IsCxxRecord(type);
        if (!record && !(value->getType()->isIntegerTy() && !compiler->ResolveEnumTypeName(type).empty()))
            return false;
        const std::string opName = "operator,";
        if (record && CxxClassDeclaresMemberComma(type)) return true;
        for (const std::string& source : CxxFreeOperatorSources(type, opName))
            if (compiler->HasCxxFunctionTemplate(source) || compiler->cxxFunctionSignatures_.count(source) != 0)
                return true;
        return false;
}

bool MainListener::CxxClassDeclaresMemberComma(const std::string& typeName, int depth)
{
        auto* compiler = Compiler();
        if (depth > 32 || !compiler->IsCxxRecord(typeName)) return false;
        if (compiler->CxxRecordDeclaresMember(typeName, "operator,")) return true;
        const auto* info = compiler->GetCxxClassInfo(typeName);
        if (info == nullptr) return false;
        for (const auto* bases : { &info->bases, &info->virtualBases })
            for (const auto& base : *bases)
                if (CxxClassDeclaresMemberComma(compiler->ResolveTypeAlias(base.name), depth + 1)) return true;
        return false;
}

std::optional<LLVMBackend::NamedVariable> MainListener::TryCxxCommaOperator(
        antlr4::ParserRuleContext* ctx, const LLVMBackend::NamedVariable& left, llvm::Value* leftValue,
        const LLVMBackend::NamedVariable& right, llvm::Value* rightValue, bool& builtin)
{
        auto* compiler = Compiler(ctx);
        builtin = false;
        llvm::Value* marker = llvm::PoisonValue::get(llvm::Type::getInt1Ty(leftValue->getContext()));
        llvm::SaveAndRestore<llvm::Value*> markerScope(cxxCommaBuiltinMarker_, marker);
        int leftDepth = 0, rightDepth = 0;
        bool leftElem = false, rightElem = false;
        OperandPointerDepth(left, leftValue, leftDepth, leftElem);
        OperandPointerDepth(right, rightValue, rightDepth, rightElem);
        llvm::Value* overload = TryBinaryOperatorOverload(leftValue, ",", rightValue, ctx, nullptr,
            rightDepth, rightElem, left.Storage, right.Storage,
            /*reportMissing*/ false, /*allowReversed*/ false, left.IsRvalue, right.IsRvalue,
            left.TypeAndValue.TypeName, right.TypeAndValue.TypeName, leftDepth, leftElem,
            left.CallerName, std::string(), left.IsElementAccess,
            right.CallerName, std::string(), right.IsElementAccess, {}, {},
            right.TypeAndValue.PointeeConstBit(), left.CxxArithIdentity, right.CxxArithIdentity,
            right.IsExplicitMove, left.IsExplicitMove,
            left.TypeAndValue.IsCxxNullptrT, right.TypeAndValue.IsCxxNullptrT, false,
            left.TypeAndValue.PointeeConstBit(), compiler->CxxOperandObjectCv(left),
            compiler->CxxOperandObjectCv(right), false, false, nullptr, nullptr, right.RarePtrs.get().BitfieldStorage);
        builtin = overload == marker;
        if (overload == nullptr || builtin) return std::nullopt;
        LLVMBackend::NamedVariable result;
        result.Primary = overload;
        result.BaseType = overload->getType();
        result.TypeAndValue = compiler->lastCallReturnType;
        if (compiler->lastCxxRetValue_ == overload) result.Storage = compiler->lastCxxRetTemp_;
        PrepareAliasCallResult(ctx, result, true);
        return result;
}

/*
 * A free C++ operator (template, or bound overload whose first parameter is this class or a base)
 * in the class's operator sources: with a member template beside it, clang ranks the joint set.
 */
bool MainListener::HasCxxFreeOperatorForLeftClass(const std::string& typeName,
                                                  const std::string& opName, size_t classParameter)
{
        auto* compiler = Compiler();
        for (const std::string& source : CxxFreeOperatorSources(typeName, opName))
        {
            if (compiler->HasCxxFunctionTemplate(source)) return true;
            if (compiler->cxxFunctionSignatures_.count(source) == 0) continue;
            compiler->TryBindCxxFunction(source);
            const std::string lookup = source == opName ? "__cxx_free." + opName : source;
            auto it = compiler->functionTable.find(lookup);
            if (it == compiler->functionTable.end()) continue;
            auto rawIt = compiler->cxxFunctionSignatures_.find(source);
            for (const auto& candidate : it->second)
            {
                if (!candidate.IsCxx || candidate.IsMethod || candidate.SourceName != source
                    || candidate.Parameters.size() != 2
                    || (candidate.Parameters[classParameter].TypeName != typeName
                        && !compiler->IsCxxBaseOf(candidate.Parameters[classParameter].TypeName, typeName)))
                    continue;
                const bool instanceWrapper = rawIt != compiler->cxxFunctionSignatures_.end()
                    && std::any_of(rawIt->second.begin(), rawIt->second.end(), [&](const auto& raw) {
                        return raw.isInstanceTemplateWrapper && raw.linkageName == candidate.UniqueName;
                    });
                if (!instanceWrapper) return true;
            }
        }
        return false;
}

// Canonical C++ spelling of a CFlat scalar name; "" = not a scalar the relational rank decides.
static std::string CxxScalarCanonicalName(const std::string& name)
{
    static const std::map<std::string, std::string> canon = {
        { "bool", "bool" }, { "char", "char" }, { "i8", "schar" }, { "u8", "uchar" },
        { "short", "short" }, { "i16", "short" }, { "u16", "ushort" }, { "int", "int" },
        { "i32", "int" }, { "uint", "uint" }, { "u32", "uint" }, { "long", "long" },
        { "ulong", "ulong" }, { "i64", "llong" }, { "u64", "ullong" }, { "float", "float" },
        { "double", "double" }, { "longdouble", "ldouble" } };
    auto it = canon.find(name);
    return it == canon.end() ? std::string() : it->second;
}
// Integral / floating promotion target; "" = no promotion.
static std::string CxxScalarPromotedName(const std::string& canonical)
{
    if (canonical == "bool" || canonical == "char" || canonical == "schar"
        || canonical == "uchar" || canonical == "short" || canonical == "ushort")
        return "int";
    return canonical == "float" ? "double" : std::string();
}
// Clang rank of a scalar argument for a parameter: 0 exact, 1 promotion, 2 conversion.
static int CxxScalarRank(const std::string& paramCanon, const std::string& argCanon)
{
    if (paramCanon == argCanon) return 0;
    return CxxScalarPromotedName(argCanon) == paramCanon ? 1 : 2;
}
// Rank of the best built-in relational candidate (promoted arithmetic types); -1 = undecided.
static int CxxScalarBuiltinRank(const std::string& argCanon)
{
    static const std::set<std::string> promoted = { "int", "uint", "long", "ulong", "llong",
        "ullong", "float", "double", "ldouble" };
    if (promoted.contains(argCanon)) return 0;
    return CxxScalarPromotedName(argCanon).empty() ? -1 : 1;
}

bool MainListener::CxxScalarPromotesTo(const std::string& parameter, const std::string& argument)
{
    return (parameter == "int"
            && (argument == "char" || argument == "i8" || argument == "u8" || argument == "short"
                || argument == "i16" || argument == "u16" || argument == "ushort" || argument == "bool"))
        || (parameter == "double" && argument == "float");
}

std::optional<LLVMBackend::TypeAndValue> MainListener::SelectCxxPtrdiffIndex(
    antlr4::ParserRuleContext* ctx, const std::string& className, const LLVMBackend::NamedVariable* source,
    const char* tieOp)
{
    auto* compiler = Compiler(ctx);
    compiler->EnsureCxxConversionOperatorsProjected(className);
    const auto* info = compiler->GetCxxClassInfo(className);
    if (info == nullptr) return std::nullopt;
    std::vector<LLVMBackend::TypeAndValue> integerTargets;
    std::vector<std::string> integerTargetNames;
    bool floatingSeen = false;
    for (const auto& method : info->directMethods)
    {
        if (!method.spellable || !method.raw.isConversion || method.raw.isExplicit
            || method.raw.isDeleted || !method.raw.bindRefusal.empty()
            || method.raw.retType.ends_with('&'))
            continue;
        auto target = method.ret;
        if (!compiler->MapCTypeToTypeAndValue(method.raw.retType, target, true))
            continue;
        target.ConstMask |= CxxSpellingPointeeConstMask(method.raw.retType, target.ValuePointerDepth());
        target.IsCxxPointeeVolatile = CxxSpellingHasVolatileTarget(method.raw.retType);
        target.CxxVolatileMask = CxxSpellingVolatileMask(method.raw.retType);
        if (target.ValuePointerDepth() > 0 || !target.IsPrimitive() || target.Pointer || target.ElemPointer)
            continue;
        auto* scalarType = compiler->GetType(target);
        if (scalarType != nullptr && scalarType->isIntegerTy())
        {
            integerTargets.push_back(target);
            integerTargetNames.push_back(method.raw.name);
        }
        else if (scalarType != nullptr && scalarType->isFloatingPointTy())
            floatingSeen = true;
    }
    if (integerTargets.empty()) return std::nullopt;
    LLVMBackend::TypeAndValue ptrdiffTarget;
    ptrdiffTarget.TypeName = PtrdiffTypeName(compiler);
    // clang: a floating conversion ties every integral one (both are Conversion rank) except
    // an exact ptrdiff_t conversion, which wins outright. Any other mix is ambiguous.
    if (floatingSeen)
    {
        bool exactPtrdiff = false;
        for (const auto& target : integerTargets)
            exactPtrdiff = exactPtrdiff || target.TypeName == ptrdiffTarget.TypeName;
        if (!exactPtrdiff)
        {
            if (tieOp != nullptr)
                LogErrorContext(ctx, std::format("use of overloaded operator '{}' is ambiguous", tieOp));
            return std::nullopt;
        }
    }
    if (integerTargets.size() <= 1)
        return integerTargets.front();
    bool ambiguous = false;
    const std::string selected = compiler->CxxConversionOperatorTo(className, ptrdiffTarget, false, nullptr,
        &ambiguous, nullptr, source, nullptr, false);
    if (ambiguous || selected.empty()) return std::nullopt;
    // The pick is published under the CFlat spelling ("operator i64" for a C++ `operator long long`).
    const std::string cflatName = "operator " + ptrdiffTarget.TypeName;
    for (size_t n = 0; n < integerTargetNames.size(); ++n)
        if (selected == integerTargetNames[n] || selected == className + "." + integerTargetNames[n]
            || ((selected == cflatName || selected == className + "." + cflatName)
                && integerTargets[n].TypeName == ptrdiffTarget.TypeName))
            return ptrdiffTarget;
    return std::nullopt;
}

llvm::Value* MainListener::ExtendCxxPtrdiffIndex(
    antlr4::ParserRuleContext* ctx, llvm::Value* converted, const LLVMBackend::TypeAndValue& target)
{
    if (converted == nullptr) return nullptr;
    auto* compiler = Compiler(ctx);
    return compiler->Upconvert(converted, compiler->builder->getInt64Ty(),
        target.IsUnsignedInteger() != -1 || converted->getType()->isIntegerTy(1));
}

llvm::Value* MainListener::TryBinaryOperatorOverload(
        llvm::Value* lvalue, const std::string& op, llvm::Value* rvalue,
        antlr4::ParserRuleContext* ctx, llvm::Type* lhsElemType,
        int rhsPointerDepth, bool rhsElemPointer, llvm::Value* lhsStorage,
        llvm::Value* rhsStorage, bool reportMissing, bool allowReversed,
        bool lhsIsRvalue, bool rhsIsRvalue,
        const std::string& lhsTypeName, const std::string& rhsTypeName,
        int lhsPointerDepth, bool lhsElemPointer,
        const std::string& lhsCallerName, const std::string& lhsFieldName,
        bool lhsIsElementAccess, const std::string& rhsCallerName,
        const std::string& rhsFieldName, bool rhsIsElementAccess,
        const std::vector<LLVMBackend::ConditionalMoveSource>& lhsConditionalMoves,
        const std::vector<LLVMBackend::ConditionalMoveSource>& rhsConditionalMoves,
        bool rhsCxxPointeeConst, const std::string& lhsArithIdentity,
        const std::string& rhsArithIdentity,
        bool rhsExplicitMove, bool lhsExplicitMove,
        bool lhsCxxNullptrT, bool rhsCxxNullptrT, bool lhsMaterializedPrvalue,
        bool lhsCxxPointeeConst, int lhsObjectCv, int rhsObjectCv, bool lhsIsAlias,
        bool refuseConstWriteOnNoViable,
        const LLVMBackend::NamedVariable* lhsSourceNV,
        antlr4::ParserRuleContext* rhsOperandRule, llvm::Value* rhsBitfieldStorage,
        antlr4::ParserRuleContext* enumCompoundRefusalCtx,
        const std::string& enumCompoundOperator, bool* cxxFreeOperatorSelected,
        const std::string& writtenOperatorForDiagnostic,
        uint32_t lhsCxxVolatileMask, uint32_t rhsCxxVolatileMask) {
        // ENUMOPS: the caller's operand signedness applies to this call only.
        const OverloadOperandSign signHint = std::exchange(overloadOperandSign_, OverloadOperandSign{});
        auto* compiler = Compiler(ctx);
        if (cxxFreeOperatorSelected != nullptr) *cxxFreeOperatorSelected = false;
        const std::pair<int, int> decayHint = std::exchange(overloadOperandDecay_, {});
        if (!lvalue) return nullptr;
        // Operand shapes for the text-parameter test: a pointer, array or view of non-char data.
        const auto operandData = [&](const llvm::Value* value, const std::string& name, int depth, int decay) {
            LLVMBackend::TypeAndValue data;
            if (depth < 1) depth = decay;
            if (value == nullptr || !value->getType()->isPointerTy() || depth < 1 || name.empty()) return data;
            if (depth == 1 && compiler->IsTextElementName(name)) return data;
            data.TypeName = name;
            data.Pointer = true;
            data.PointerDepth = depth;
            return data;
        };
        const auto lhsData = operandData(lvalue, lhsTypeName, lhsPointerDepth, decayHint.first);
        const auto rhsData = operandData(rvalue, rhsTypeName, rhsPointerDepth, decayHint.second);
        const auto markOperand = [&](LLVMBackend::NamedVariable& arg, const LLVMBackend::TypeAndValue& data) {
            if (data.TypeName.empty()) return;
            // Text beside the pointer (a literal left operand is wrapped to a string by now).
            const auto* stringTy = llvm::StructType::getTypeByName(*compiler->context, "string");
            const bool besideString = lhsTypeName == "string" || rhsTypeName == "string"
                || (stringTy != nullptr && lvalue->getType() == stringTy);
            arg.RareFields.mut().OperatorOperandData = data;
            arg.RareFields.mut().OperatorOperandVoidBinds = !besideString && data.PointerDepth == 1
                && compiler->ResolveTypeAlias(data.TypeName) == "void";
            // Beside a string a CFlat struct or enum pointee ranks operators as a call argument does.
            if (besideString && arg.TypeAndValue.TypeName.empty()
                && !LLVMBackend::IsPrimitiveTypeName(data.TypeName) && !compiler->IsCxxRecord(data.TypeName))
            {
                arg.TypeAndValue.TypeName = data.TypeName;
                arg.TypeAndValue.Pointer = true;
                arg.TypeAndValue.PointerDepth = data.PointerDepth;
            }
        };
        OperatorCallReinitScope reinitScope(compiler, ctx);
        // Operator operands bind through `operator A&() &` too; restored on every return path.
        struct RefConversionScope { bool& flag; bool saved; ~RefConversionScope() { flag = saved; } }
            refConversionScope{ compiler->cxxOperatorClassRefConversion, compiler->cxxOperatorClassRefConversion };
        compiler->cxxOperatorClassRefConversion = true;
        /*
         * SCALARLHS: rank CFlat and C++ free candidates for a scalar lhs and C++ class rhs together.
         * A unique exact/promoted winner is called directly; crossed viable conversions are ambiguous
         * when the class also converts to a built-in scalar.
         */
        if (rvalue != nullptr && rvalue->getType()->isStructTy()
            && (lvalue->getType()->isIntegerTy() || lvalue->getType()->isFloatingPointTy())
            && rhsPointerDepth == 0 && lhsPointerDepth == 0 && cxxOperatorRewriteDepth_ == 0
            && cxxAdlSuppressDepth_ == 0
            && (compiler->IsCxxRecord(rhsTypeName) || compiler->IsDataStructure(rhsTypeName)))
        {
            std::string lhsScalar = CxxScalarOperandIdentity(compiler, lhsArithIdentity, lhsTypeName, lvalue);
            // An untyped integer literal names its machine type: `5` is int; a 64-bit one is CFlat i64.
            // (A literal's 8/16-bit storage width is not its type: an untyped int that fits 32 bits is int.)
            if (lhsScalar.empty() && lhsTypeName.empty() && llvm::isa<llvm::ConstantInt>(lvalue))
                lhsScalar = llvm::cast<llvm::ConstantInt>(lvalue)->getValue().isSignedIntN(32) ? "int" : "i64";
            // Untyped float literal fallback (the spelling identity above names `2.5f` float).
            if (lhsScalar.empty() && lhsTypeName.empty() && llvm::isa<llvm::ConstantFP>(lvalue))
                lhsScalar = "double";
            // long and i64 are one type on this target: compare resolved names of 64-bit integers.
            auto canonScalar = [&](const std::string& name) {
                const std::string resolved = compiler->ResolveTypeAlias(name);
                if (resolved == "long" || resolved == "i64") return std::string("i64");
                return resolved;
            };
            // A CFlat enum ranks by its fixed underlying type (clang [over.ics.rank]): an exact
            // underlying-type candidate beats the promoted-int one, so small backings keep their name.
            if (lhsScalar.empty() && !lhsTypeName.empty() && lvalue->getType()->isIntegerTy())
            {
                const std::string enumName = compiler->ResolveEnumTypeName(lhsTypeName);
                const std::string backing = enumName.empty() ? std::string()
                    : compiler->GetEnumBackingType(enumName);
                if (backing == "uint" || backing == "u32") lhsScalar = "uint";
                else if (backing == "int" || backing == "i32") lhsScalar = "int";
                else if (LLVMBackend::IsPrimitiveTypeName(backing)) lhsScalar = backing;
            }
            const std::string lhsCanon = canonScalar(lhsScalar);
            const std::string operatorName = "operator" + op;
            const std::string rhsBaseName = rhsTypeName.substr(0, rhsTypeName.find('$'));
            const size_t rhsNamespaceDot = rhsBaseName.rfind('.');
            const std::string rhsNamespace = rhsNamespaceDot == std::string::npos
                ? std::string() : rhsBaseName.substr(0, rhsNamespaceDot);
            const auto hasCFlatOperatorNameFor = [&](const std::string& name) {
                const auto found = compiler->functionTable.find(name);
                return found != compiler->functionTable.end()
                    && std::any_of(found->second.begin(), found->second.end(), [&](const auto& candidate) {
                    if (candidate.IsCxx || candidate.IsMethod || candidate.Variadic
                        || candidate.Parameters.size() != 2)
                        return false;
                    const auto& rhsParam = candidate.Parameters[1];
                    return !rhsParam.Pointer && !rhsParam.IsRvalueRef && !rhsParam.IsAlias
                        && (rhsParam.TypeName == rhsTypeName
                            || compiler->IsCxxBaseOf(rhsParam.TypeName, rhsTypeName));
                });
            };
            const bool hasCFlatOperatorName = hasCFlatOperatorNameFor(operatorName)
                || (!rhsNamespace.empty()
                    && hasCFlatOperatorNameFor(rhsNamespace + "." + operatorName));
            if (hasCFlatOperatorName)
            {
                compiler->TryBindCxxFunction(operatorName);
                if (!rhsNamespace.empty())
                    compiler->TryBindCxxFunction(rhsNamespace + "." + operatorName);
            }
            std::vector<const LLVMBackend::FunctionSymbol*> operatorCandidates;
            std::set<std::string> seenOperatorCandidates;
            auto addCandidates = [&](const std::string& name) {
                if (auto found = compiler->functionTable.find(name);
                    found != compiler->functionTable.end())
                    for (const auto& candidate : found->second)
                        if (seenOperatorCandidates.insert(candidate.UniqueName).second)
                            operatorCandidates.push_back(&candidate);
            };
            addCandidates(operatorName);
            if (!rhsNamespace.empty()) addCandidates(rhsNamespace + "." + operatorName);
            // Primitive scalar parameters use their conversion rank; C++ class references still
            // participate so an equal candidate cannot be hidden by the by-value CFlat overload.
            struct Viable { const LLVMBackend::FunctionSymbol* c; int r0; int r1; };
            std::vector<Viable> viable;
            bool hasScalarFreeCandidate = false;
            for (const auto* candidatePtr : operatorCandidates)
            {
                const auto& candidate = *candidatePtr;
                if (candidate.IsMethod || candidate.Variadic || candidate.Parameters.size() != 2) continue;
                const auto& p0 = candidate.Parameters[0];
                const auto& p1 = candidate.Parameters[1];
                const bool cxxClassRef = candidate.IsCxx && p1.IsCxxRef()
                    && !p1.IsCxxRefToPointer;
                // A CFlat operator's `alias T` / `T*` parameter binds the operand as a call's does.
                const bool cflatByReference = !candidate.IsCxx && !p1.IsRvalueRef && !p1.IsMove
                    && (!p1.Pointer || p1.PointerDepth <= 1) && compiler->IsNativeOperandStruct(rhsTypeName);
                if ((!cxxClassRef && !cflatByReference && (p1.Pointer || p1.IsRvalueRef || p1.IsAlias))
                    || (cxxClassRef && p1.IsRvalueRef && !rhsIsRvalue)
                    || (cxxClassRef && p1.IsAlias && !p1.CxxConstRef()
                        && (rhsIsRvalue || (rhsObjectCv & 1) != 0))
                    || (p1.TypeName != rhsTypeName && !compiler->IsCxxBaseOf(p1.TypeName, rhsTypeName)))
                    continue;
                const std::string p0Canon = canonScalar(p0.TypeName);
                // Integral promotion to int (C++ [conv.prom]) and float to double.
                const bool promotes = CxxScalarPromotesTo(p0Canon, lhsCanon);
                const bool scalarParameter = !p0.Pointer && !p0.IsRvalueRef && !p0.IsAlias
                    && LLVMBackend::IsPrimitiveTypeName(p0.TypeName);
                int r0 = 3;
                if (scalarParameter)
                    r0 = p0Canon == lhsCanon ? 0 : promotes ? 1 : 2;
                const bool scalarFree = !candidate.IsCxx && scalarParameter;
                hasScalarFreeCandidate = hasScalarFreeCandidate || scalarFree;
                viable.push_back({ &candidate, r0, p1.TypeName == rhsTypeName ? 0 : 1 });
            }
            // The winner must beat every other viable candidate on both operands (C++ overload rule) and its
            // scalar must be exact or promoted, so it also beats the built-in's exact-lhs / user-conversion rank.
            const Viable* dominant = nullptr;
            for (const auto& v : viable)
            {
                if (v.r0 > 1) continue;
                bool dominates = true;
                for (const auto& o : viable)
                    if (&o != &v && !(v.r0 <= o.r0 && v.r1 <= o.r1 && (v.r0 < o.r0 || v.r1 < o.r1)))
                    { dominates = false; break; }
                if (dominates) { dominant = &v; break; }
            }
            if (dominant != nullptr && !dominant->c->IsCxx)
            {
                const auto& p0 = dominant->c->Parameters[0];
                LLVMBackend::NamedVariable la;
                la.TypeAndValue.TypeName = p0.TypeName;
                la.Primary = lvalue;
                la.BaseType = lvalue->getType();
                LLVMBackend::NamedVariable ra;
                ra.TypeAndValue.TypeName = rhsTypeName;
                ra.Primary = rvalue;
                ra.BaseType = rvalue->getType();
                ra.Storage = rhsStorage;
                ra.IsRvalue = rhsIsRvalue;
                const std::string selectedName = dominant->c->SourceName.empty()
                    ? operatorName : dominant->c->SourceName;
                return compiler->CreateOverloadedFunctionCall(selectedName, { la, ra }, false,
                    {}, {}, false, {}, false, nullptr, nullptr, {}, nullptr, false, nullptr, {}, {}, dominant->c);
            }
            if (dominant == nullptr && hasScalarFreeCandidate)
            {
                // Clang ties candidates that all convert the scalar (none exact or promoted).
                const bool allConverting = std::all_of(viable.begin(), viable.end(),
                    [](const Viable& v) { return v.r0 == 2; });
                if (compiler->HasImplicitScalarConversionOperator(rhsTypeName)
                    || (allConverting && viable.size() >= 2))
                {
                    LogErrorContext(ctx, std::format("use of overloaded operator '{}' is ambiguous", op));
                    return nullptr;
                }
                // One CFlat integer-widening candidate and no built-in rival: a plain call accepts it.
                llvm::Type* soleParamType = nullptr;
                if (viable.size() == 1 && allConverting && !viable.front().c->IsCxx
                    && lvalue->getType()->isIntegerTy())
                {
                    LLVMBackend::TypeAndValue paramType;
                    paramType.TypeName = viable.front().c->Parameters[0].TypeName;
                    soleParamType = compiler->GetType(paramType, nullptr, false);
                }
                if (soleParamType != nullptr && soleParamType->isIntegerTy()
                    && soleParamType->getIntegerBitWidth() > lvalue->getType()->getIntegerBitWidth())
                {
                    LLVMBackend::NamedVariable la;
                    la.TypeAndValue.TypeName = lhsTypeName.empty()
                        ? ScalarTypeNameForValue(lvalue->getType()) : lhsTypeName;
                    la.Primary = lvalue;
                    la.BaseType = lvalue->getType();
                    // A bool widens by zero-extension; the forced call takes the converted value.
                    if (lvalue->getType()->isIntegerTy(1))
                    {
                        la.Primary = compiler->builder->CreateZExt(lvalue, soleParamType);
                        la.BaseType = soleParamType;
                        la.TypeAndValue.TypeName = viable.front().c->Parameters[0].TypeName;
                    }
                    LLVMBackend::NamedVariable ra;
                    ra.TypeAndValue.TypeName = rhsTypeName;
                    ra.Primary = rvalue;
                    ra.BaseType = rvalue->getType();
                    ra.Storage = rhsStorage;
                    ra.IsRvalue = rhsIsRvalue;
                    return compiler->CreateOverloadedFunctionCall("operator" + op, { la, ra }, false,
                        {}, {}, false, {}, false, nullptr, nullptr, {}, nullptr, false, nullptr, {}, {},
                        viable.front().c);
                }
            }
        }
        if (op == "<=>" && lvalue->getType()->isStructTy()
            && rvalue != nullptr && rvalue->getType() == lvalue->getType())
        {
            auto* recordType = llvm::cast<llvm::StructType>(lvalue->getType());
            std::string recordName = lhsTypeName.empty()
                ? recordType->getName().str() : compiler->ResolveTypeAlias(lhsTypeName);
            auto record = compiler->dataStructures.find(recordName);
            if (record == compiler->dataStructures.end() || record->second.StructType != recordType)
                record = std::find_if(compiler->dataStructures.begin(), compiler->dataStructures.end(),
                    [&](const auto& entry) { return entry.second.StructType == recordType; });
            if (record != compiler->dataStructures.end() && record->second.HasDefaultedSpaceship)
            {
                if (record->second.IsUnion)
                {
                    LogErrorContext(ctx, std::format("defaulted operator<=> of '{}' is deleted: it is a union",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = recordName })));
                    return nullptr;
                }
                if (!OrderingCategoryAvailable(compiler, "std.strong_ordering"))
                {
                    LogErrorContext(ctx, "'<=>' needs import \"compare\"");
                    return nullptr;
                }
                std::string category = "std.strong_ordering";
                auto* i8 = llvm::Type::getInt8Ty(*compiler->context);
                using CompareStep = std::function<llvm::Value*()>;
                auto emitSequence = [&](const std::vector<CompareStep>& steps) -> llvm::Value* {
                    if (steps.empty()) return llvm::ConstantInt::get(i8, 0);
                    auto* endBlock = llvm::BasicBlock::Create(*compiler->context,
                        "default.spaceship.end", compiler->currentFunction);
                    std::vector<std::pair<llvm::BasicBlock*, llvm::Value*>> incoming;
                    for (const auto& step : steps)
                    {
                        llvm::Value* order = step();
                        if (order == nullptr) return nullptr;
                        while (order->getType()->isStructTy() || order->getType()->isArrayTy())
                        {
                            if (auto* st = llvm::dyn_cast<llvm::StructType>(order->getType()))
                            {
                                if (st->getNumElements() != 1) break;
                            }
                            else if (llvm::cast<llvm::ArrayType>(order->getType())->getNumElements() != 1)
                                break;
                            order = compiler->builder->CreateExtractValue(order, { 0 }, "spaceship.value");
                        }
                        if (!order->getType()->isIntegerTy()) return nullptr;
                        if (order->getType() != i8)
                            order = compiler->builder->CreateIntCast(order, i8, true, "spaceship.cast");
                        auto* current = compiler->builder->GetInsertBlock();
                        auto* nextBlock = llvm::BasicBlock::Create(*compiler->context,
                            "default.spaceship.next", compiler->currentFunction);
                        auto* isEqual = compiler->builder->CreateICmpEQ(order,
                            llvm::ConstantInt::get(i8, 0), "spaceship.equal");
                        compiler->builder->CreateCondBr(isEqual, nextBlock, endBlock);
                        incoming.emplace_back(current, order);
                        compiler->builder->SetInsertPoint(nextBlock);
                    }
                    auto* last = compiler->builder->GetInsertBlock();
                    compiler->builder->CreateBr(endBlock);
                    incoming.emplace_back(last, llvm::ConstantInt::get(i8, 0));
                    compiler->builder->SetInsertPoint(endBlock);
                    auto* result = compiler->builder->CreatePHI(i8, incoming.size(), "default.spaceship");
                    for (const auto& [block, value] : incoming) result->addIncoming(value, block);
                    return result;
                };
                std::function<llvm::Value*(llvm::Value*, llvm::Value*, const std::string&,
                                           const std::string&)> compare;
                compare = [&](llvm::Value* left, llvm::Value* right,
                              const std::string& fieldType,
                              const std::string& fieldName) -> llvm::Value* {
                    if (auto* array = llvm::dyn_cast<llvm::ArrayType>(left->getType()))
                    {
                        std::vector<CompareStep> elements;
                        elements.reserve(array->getNumElements());
                        for (unsigned i = 0; i < array->getNumElements(); ++i)
                            elements.push_back([&, left, right, i, fieldType, fieldName] {
                                return compare(compiler->builder->CreateExtractValue(left, { i }),
                                    compiler->builder->CreateExtractValue(right, { i }), fieldType, fieldName);
                            });
                        return emitSequence(elements);
                    }
                    if (left->getType()->isIntegerTy())
                    {
                        LLVMBackend::TypeAndValue fieldTv{ .TypeName = fieldType };
                        bool isUnsigned = fieldTv.IsUnsignedInteger() != -1 || fieldType == "bool";
                        if (left->getType()->getIntegerBitWidth() < 32)
                        {
                            auto* intType = compiler->builder->getInt32Ty();
                            left = compiler->Upconvert(left, intType, isUnsigned);
                            right = compiler->Upconvert(right, intType, isUnsigned);
                            isUnsigned = false;
                        }
                        auto* lt = isUnsigned ? compiler->builder->CreateICmpULT(left, right, "field.lt")
                                              : compiler->builder->CreateICmpSLT(left, right, "field.lt");
                        auto* gt = isUnsigned ? compiler->builder->CreateICmpUGT(left, right, "field.gt")
                                              : compiler->builder->CreateICmpSGT(left, right, "field.gt");
                        return compiler->builder->CreateSelect(lt, llvm::ConstantInt::getSigned(i8, -1),
                            compiler->builder->CreateSelect(gt, llvm::ConstantInt::get(i8, 1),
                                llvm::ConstantInt::get(i8, 0), "field.order"), "field.order");
                    }
                    if (left->getType()->isFloatingPointTy())
                    {
                        category = "std.partial_ordering";
                        auto* lt = compiler->builder->CreateFCmpOLT(left, right, "field.lt");
                        auto* gt = compiler->builder->CreateFCmpOGT(left, right, "field.gt");
                        auto* unordered = compiler->builder->CreateFCmpUNO(left, right, "field.unordered");
                        auto* order = compiler->builder->CreateSelect(lt,
                            llvm::ConstantInt::getSigned(i8, -1),
                            compiler->builder->CreateSelect(gt, llvm::ConstantInt::get(i8, 1),
                                llvm::ConstantInt::get(i8, 0), "field.order"), "field.order");
                        return compiler->builder->CreateSelect(unordered,
                            llvm::ConstantInt::getSigned(i8, -127), order, "field.partial.order");
                    }
                    if (left->getType()->isPointerTy())
                    {
                        auto* lt = compiler->builder->CreateICmpULT(left, right, "field.lt");
                        auto* gt = compiler->builder->CreateICmpUGT(left, right, "field.gt");
                        return compiler->builder->CreateSelect(lt, llvm::ConstantInt::getSigned(i8, -1),
                            compiler->builder->CreateSelect(gt, llvm::ConstantInt::get(i8, 1),
                                llvm::ConstantInt::get(i8, 0), "field.order"), "field.order");
                    }
                    if (left->getType()->isStructTy())
                    {
                        struct DefaultedFieldScope
                        {
                            int& depth;
                            explicit DefaultedFieldScope(int& value) : depth(value) { ++depth; }
                            ~DefaultedFieldScope() { --depth; }
                        } defaultedFieldScope(defaultedSpaceshipFieldDepth_);
                        auto savedLeft = std::move(spaceshipPointerOperand_);
                        auto savedRight = std::move(spaceshipPointerRightOperand_);
                        spaceshipPointerOperand_.reset();
                        spaceshipPointerRightOperand_.reset();
                        auto* nested = TryBinaryOperatorOverload(left, "<=>", right, ctx, nullptr,
                            0, false, nullptr, nullptr, false, false, false, false,
                            fieldType, fieldType);
                        auto scalarLeft = std::move(spaceshipPointerOperand_);
                        auto scalarRight = std::move(spaceshipPointerRightOperand_);
                        spaceshipPointerOperand_ = std::move(savedLeft);
                        spaceshipPointerRightOperand_ = std::move(savedRight);
                        if (nested != nullptr)
                        {
                            const std::string nestedCategory = compiler->lastCallReturnType.Rare.get().DiagnosticTypeName.empty()
                                ? compiler->lastCallReturnType.TypeName
                                : compiler->lastCallReturnType.Rare.get().DiagnosticTypeName;
                            const std::string nestedCanonical = StdOrderingCategoryOf(nestedCategory);
                            if (nestedCanonical == "std.partial_ordering")
                                category = "std.partial_ordering";
                            else if (nestedCanonical == "std.weak_ordering"
                                     && category == "std.strong_ordering")
                                category = "std.weak_ordering";
                            return nested;
                        }
                        if (scalarLeft && scalarRight
                            && scalarLeft->first->getType()->isIntegerTy()
                            && scalarRight->first->getType()->isIntegerTy())
                        {
                            llvm::Value* lhs = scalarLeft->first;
                            llvm::Value* rhs = scalarRight->first;
                            LLVMBackend::TypeAndValue lhsType = scalarLeft->second;
                            LLVMBackend::TypeAndValue rhsType = scalarRight->second;
                            unsigned lhsBits = lhs->getType()->getIntegerBitWidth();
                            unsigned rhsBits = rhs->getType()->getIntegerBitWidth();
                            bool lhsUnsigned = lhsType.IsUnsignedInteger() != -1;
                            bool rhsUnsigned = rhsType.IsUnsignedInteger() != -1;
                            if (lhsBits < 32)
                            {
                                lhs = compiler->Upconvert(lhs, compiler->builder->getInt32Ty(), lhsUnsigned);
                                lhsBits = 32;
                                lhsUnsigned = false;
                            }
                            if (rhsBits < 32)
                            {
                                rhs = compiler->Upconvert(rhs, compiler->builder->getInt32Ty(), rhsUnsigned);
                                rhsBits = 32;
                                rhsUnsigned = false;
                            }
                            const unsigned commonBits = std::max(lhsBits, rhsBits);
                            const bool commonUnsigned = lhsUnsigned == rhsUnsigned
                                ? lhsUnsigned : lhsUnsigned ? lhsBits >= rhsBits : rhsBits >= lhsBits;
                            llvm::Type* commonType = llvm::IntegerType::get(*compiler->context, commonBits);
                            lhs = compiler->Upconvert(lhs, commonType, lhsUnsigned);
                            rhs = compiler->Upconvert(rhs, commonType, rhsUnsigned);
                            llvm::Value* less = commonUnsigned
                                ? compiler->builder->CreateICmpULT(lhs, rhs, "field.scalar.lt")
                                : compiler->builder->CreateICmpSLT(lhs, rhs, "field.scalar.lt");
                            llvm::Value* greater = commonUnsigned
                                ? compiler->builder->CreateICmpUGT(lhs, rhs, "field.scalar.gt")
                                : compiler->builder->CreateICmpSGT(lhs, rhs, "field.scalar.gt");
                            auto* i8 = llvm::Type::getInt8Ty(*compiler->context);
                            return compiler->builder->CreateSelect(less,
                                llvm::ConstantInt::getSigned(i8, -1),
                                compiler->builder->CreateSelect(greater, llvm::ConstantInt::get(i8, 1),
                                    llvm::ConstantInt::get(i8, 0), "field.scalar.order"),
                                "field.scalar.order");
                        }
                    }
                    LogErrorContext(ctx, std::format(
                        "defaulted operator<=> of '{}' is deleted: field '{}' of type '{}' has no operator '<=>'",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = recordName }),
                        fieldName, SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = fieldType })));
                    return nullptr;
                };
                std::vector<CompareStep> fields;
                fields.reserve(record->second.StructFields.size());
                for (size_t i = 0; i < record->second.StructFields.size(); ++i)
                {
                    const auto& field = record->second.StructFields[i];
                    const std::string fieldName = field.VariableName;
                    const std::string fieldType = field.TypeName;
                    fields.push_back([&, i, fieldName, fieldType] {
                        return compare(compiler->builder->CreateExtractValue(lvalue, { (unsigned)i }),
                            compiler->builder->CreateExtractValue(rvalue, { (unsigned)i }), fieldType, fieldName);
                    });
                }
                llvm::Value* result = emitSequence(fields);
                if (result != nullptr)
                {
                    const std::string declaredCategory = record->second.DefaultedSpaceshipCategory;
                    if (!declaredCategory.empty())
                    {
                        auto categoryRank = [](const std::string& name) {
                            return name == "std.strong_ordering" ? 0
                                : name == "std.weak_ordering" ? 1
                                : name == "std.partial_ordering" ? 2 : -1;
                        };
                        if (categoryRank(category) > categoryRank(declaredCategory))
                        {
                            LogErrorContext(ctx, std::format(
                                "defaulted operator<=> of '{}' is deleted: inferred '{}' cannot convert to declared '{}'",
                                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = recordName }),
                                category, declaredCategory));
                            return nullptr;
                        }
                        category = declaredCategory;
                    }
                    compiler->lastCallReturnType = {};
                    compiler->lastCallReturnType.TypeName = category;
                    compiler->lastCallReturnType.Rare.mut().DiagnosticTypeName = category;
                    // The synthesized code is an i8; the value is the category's named struct.
                    if (llvm::StructType* shape = OrderingCategoryStruct(compiler, category))
                        if (llvm::Value* wrapped = WrapOrderingCodeLike(*compiler->builder, result, shape))
                            result = wrapped;
                }
                return result;
            }
        }
        if (op == "==" && lvalue->getType()->isStructTy()
            && rvalue != nullptr && rvalue->getType() == lvalue->getType())
        {
            auto* recordType = llvm::cast<llvm::StructType>(lvalue->getType());
            std::string recordName = lhsTypeName.empty()
                ? recordType->getName().str() : compiler->ResolveTypeAlias(lhsTypeName);
            auto record = compiler->dataStructures.find(recordName);
            if (record == compiler->dataStructures.end() || record->second.StructType != recordType)
                record = std::find_if(compiler->dataStructures.begin(), compiler->dataStructures.end(),
                    [&](const auto& entry) { return entry.second.StructType == recordType; });
            bool userDeclaredEquality = false;
            if (record != compiler->dataStructures.end() && record->second.HasDefaultedSpaceship)
                if (auto functions = compiler->functionTable.find("operator==");
                    functions != compiler->functionTable.end())
                    for (const auto& candidate : functions->second)
                        if (!candidate.IsCxx && candidate.Parameters.size() == 2
                            && candidate.Parameters[0].TypeName == recordName
                            && candidate.Parameters[1].TypeName == recordName)
                        {
                            userDeclaredEquality = true;
                            break;
                        }
            if (record != compiler->dataStructures.end()
                && (record->second.HasDefaultedEquality
                    || (record->second.HasDefaultedSpaceship && !userDeclaredEquality)))
            {
                if (record->second.IsUnion)
                {
                    // C++20: a defaulted operator== of a union is deleted.
                    LogErrorContext(ctx, std::format("defaulted operator== of '{}' is deleted: it is a union",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = recordName })));
                    return nullptr;
                }
                using EqualityCheck = std::function<llvm::Value*()>;
                auto emitChecks = [&](const std::vector<EqualityCheck>& checks) -> llvm::Value* {
                    if (checks.empty())
                        return llvm::ConstantInt::getTrue(*compiler->context);
                    llvm::BasicBlock* falseBlock = llvm::BasicBlock::Create(
                        *compiler->context, "default.eq.false", compiler->currentFunction);
                    llvm::BasicBlock* mergeBlock = llvm::BasicBlock::Create(
                        *compiler->context, "default.eq.end", compiler->currentFunction);
                    for (const auto& check : checks)
                    {
                        llvm::Value* equal = check();
                        if (equal == nullptr) return nullptr;
                        if (!equal->getType()->isIntegerTy(1))
                            equal = compiler->builder->CreateICmpNE(equal,
                                llvm::ConstantInt::get(equal->getType(), 0));
                        llvm::BasicBlock* nextBlock = llvm::BasicBlock::Create(
                            *compiler->context, "default.eq.next", compiler->currentFunction);
                        compiler->builder->CreateCondBr(equal, nextBlock, falseBlock);
                        compiler->builder->SetInsertPoint(nextBlock);
                    }
                    llvm::BasicBlock* trueBlock = compiler->builder->GetInsertBlock();
                    compiler->builder->CreateBr(mergeBlock);
                    compiler->builder->SetInsertPoint(falseBlock);
                    compiler->builder->CreateBr(mergeBlock);
                    compiler->builder->SetInsertPoint(mergeBlock);
                    auto* result = compiler->builder->CreatePHI(
                        llvm::Type::getInt1Ty(*compiler->context), 2, "default.eq");
                    result->addIncoming(llvm::ConstantInt::getTrue(*compiler->context), trueBlock);
                    result->addIncoming(llvm::ConstantInt::getFalse(*compiler->context), falseBlock);
                    return result;
                };
                std::function<llvm::Value*(llvm::Value*, llvm::Value*, const std::string&,
                                           const std::string&)> compare;
                compare = [&](llvm::Value* left, llvm::Value* right,
                              const std::string& fieldType,
                              const std::string& fieldName) -> llvm::Value* {
                    if (auto* array = llvm::dyn_cast<llvm::ArrayType>(left->getType()))
                    {
                        std::vector<EqualityCheck> elements;
                        elements.reserve(array->getNumElements());
                        for (unsigned i = 0; i < array->getNumElements(); ++i)
                            elements.push_back([&, left, right, i, fieldType] {
                                return compare(compiler->builder->CreateExtractValue(left, { i }),
                                               compiler->builder->CreateExtractValue(right, { i }),
                                               fieldType, fieldName);
                            });
                        return emitChecks(elements);
                    }
                    if (left->getType()->isIntegerTy())
                        return compiler->builder->CreateICmpEQ(left, right);
                    if (left->getType()->isFloatingPointTy())
                        return compiler->builder->CreateFCmpOEQ(left, right);
                    if (left->getType()->isPointerTy())
                        return compiler->builder->CreateICmpEQ(left, right);
                    if (left->getType()->isStructTy())
                    {
                        llvm::Value* overloaded = TryBinaryOperatorOverload(
                            left, "==", right, ctx, nullptr, 0, false, nullptr, nullptr,
                            false, false, false, false, fieldType, fieldType);
                        if (overloaded != nullptr) return overloaded;
                    }
                    // Element of an array field: name the element's own struct, not the array.
                    const std::string displayedType = left->getType()->isStructTy()
                        ? llvm::cast<llvm::StructType>(left->getType())->getName().str() : fieldType;
                    LogErrorContext(ctx, std::format(
                        "defaulted operator== of '{}' is deleted: field '{}' of type '{}' has no operator '=='",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = recordName }),
                        fieldName,
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = displayedType })));
                    return nullptr;
                };
                std::vector<EqualityCheck> fields;
                for (size_t i = 0; i < record->second.StructFields.size(); ++i)
                {
                    const auto& field = record->second.StructFields[i];
                    const std::string fieldName = field.VariableName;
                    const std::string fieldType = field.TypeName;
                    fields.push_back([&, i, fieldName, fieldType] {
                        llvm::Value* left = compiler->builder->CreateExtractValue(lvalue, { (unsigned)i });
                        llvm::Value* right = compiler->builder->CreateExtractValue(rvalue, { (unsigned)i });
                        llvm::Value* equal = compare(left, right, fieldType, fieldName);
                        if (equal == nullptr) return static_cast<llvm::Value*>(nullptr);
                        return equal;
                    });
                }
                return emitChecks(fields);
            }
        }
        // An ADL request for this expression was ambiguous and refused: nested rewrites stay silent.
        if (ctx != nullptr && ctx == cxxAdlAmbiguousCtx_) return nullptr;
        // The marker covers one outermost resolution only: a generic body re-walks the same ctx.
        struct AdlAmbiguousScope
        {
            const antlr4::ParserRuleContext*& marker;
            bool outermost;
            ~AdlAmbiguousScope() { if (outermost) marker = nullptr; }
        } adlAmbiguousScope{ cxxAdlAmbiguousCtx_, cxxOperatorRewriteDepth_ == 0 };
        struct RewriteDepthScope
        {
            int& depth;
            explicit RewriteDepthScope(int& d) : depth(d) { ++depth; }
            ~RewriteDepthScope() { --depth; }
        };

        // The caller's storage is only usable as the receiver when it describes the SAME object
        // as the value. A PHI ((c ? a : b) == d, a re-materialized temporary) is fed by several
        // slots, so handing one arm's storage to a C++ operator that mutates its receiver would
        // write to the wrong object. Drop it and take the copy path instead.
        auto isCxxRecordValue = [&](llvm::Value* value) {
            if (value == nullptr || !value->getType()->isStructTy()) return false;
            auto* st = llvm::cast<llvm::StructType>(value->getType());
            if (st->isLiteral() || !st->hasName()) return false;
            return compiler->IsCxxRecord(st->getName().str());
        };
        auto isMemberCandidate = [&](const LLVMBackend::FunctionSymbol& candidate) {
            if (candidate.IsMethod) return true;
            if (!candidate.IsCxx) return false;
            auto rawIt = compiler->cxxFunctionSignatures_.find(candidate.SourceName);
            if (rawIt == compiler->cxxFunctionSignatures_.end()) return false;
            return std::any_of(rawIt->second.begin(), rawIt->second.end(), [&](const auto& raw) {
                return raw.isInstanceTemplateWrapper && raw.linkageName == candidate.UniqueName;
            });
        };
        auto isFreeCxxCandidate = [&](const LLVMBackend::FunctionSymbol& candidate) {
            return candidate.IsCxx && !isMemberCandidate(candidate);
        };
        const bool cxxCompoundStrictLookup = std::any_of(
            kCompoundOperators.begin(), kCompoundOperators.end(),
            [&](const auto& compound) { return compound.first == op; })
            && (isCxxRecordValue(lvalue) || isCxxRecordValue(rvalue));
        auto cxxCompoundBinaryFallbackMayBind = [&]() {
            std::string binaryOp;
            for (const auto& [compoundOp, candidate] : kCompoundOperators)
                if (compoundOp == op) { binaryOp = candidate; break; }
            if (binaryOp.empty()) return false;
            if (isCxxRecordValue(lvalue))
            {
                const std::string typeName =
                    llvm::cast<llvm::StructType>(lvalue->getType())->getName().str();
                if (HasOperatorOverloadForFirstParam("operator" + binaryOp, typeName)) return true;
                const std::string base = typeName.substr(0, typeName.find('$'));
                const size_t dot = base.rfind('.');
                const std::string freeName = dot == std::string::npos
                    ? "__cxx_free.operator" + binaryOp
                    : base.substr(0, dot) + ".operator" + binaryOp;
                compiler->TryBindCxxFunction(freeName);
                if (auto it = compiler->functionTable.find(freeName);
                    it != compiler->functionTable.end())
                    for (const auto& candidate : it->second)
                        if (isFreeCxxCandidate(candidate)
                            && candidate.Parameters.size() == 2
                            && (candidate.Parameters[0].TypeName == typeName
                                || compiler->IsCxxBaseOf(candidate.Parameters[0].TypeName, typeName)))
                            return true;
                return compiler->HasCxxFunctionTemplate(freeName)
                    || compiler->CxxClassMayHaveUnregisteredOperators(typeName);
            }
            return isCxxRecordValue(rvalue) && !lvalue->getType()->isStructTy();
        };
        // A storage PHI built BESIDE the value PHI, over the same incoming blocks, is the
        // parallel join: it names whichever arm was selected, so it stays.
        auto isParallelStorageJoin = [](llvm::Value* value, llvm::Value* storage) {
            auto* valuePhi = llvm::dyn_cast_or_null<llvm::PHINode>(value);
            auto* storagePhi = llvm::dyn_cast_or_null<llvm::PHINode>(storage);
            if (valuePhi == nullptr || storagePhi == nullptr) return false;
            if (valuePhi->getParent() != storagePhi->getParent()) return false;
            if (valuePhi->getNumIncomingValues() != storagePhi->getNumIncomingValues())
                return false;
            for (unsigned i = 0; i < valuePhi->getNumIncomingValues(); ++i)
                if (valuePhi->getIncomingBlock(i) != storagePhi->getIncomingBlock(i)) return false;
            return true;
        };
        // A left operand with an owned home binds it, never a copy its owner would not see change.
        llvm::Value* const lhsHome = compiler->FindOperandHome(lvalue);
        if (lhsStorage == nullptr) lhsStorage = lhsHome;
        // `(mk()) / 2` on a C++-field struct: the parentheses name the sret slot, which the bare call owns.
        if (auto* st = llvm::dyn_cast<llvm::StructType>(lvalue->getType()); st != nullptr && st->hasName()
            && lhsStorage != nullptr && compiler->IsLoweredCFlatOnlyStruct(st->getName().str())
            && compiler->LoweredSretTempOf(lvalue, st) == lhsStorage)
            lhsStorage = nullptr;
        // Only a C++ record or a receiver join keeps it: native alias joins stay on master's copy path.
        if (llvm::isa<llvm::PHINode>(lvalue)
            && !((isCxxRecordValue(lvalue) || IsOperatorReceiverJoin(lhsStorage))
                && isParallelStorageJoin(lvalue, lhsStorage)))
            lhsStorage = nullptr;
        // A scalar `?:` join beside a C++ class receiver keeps its parallel storage: the C++ `T&`
        // operand binds the selected slot (`c op= (b ? k : j)`, clang). Native operands keep the drop.
        if (rvalue != nullptr && llvm::isa<llvm::PHINode>(rvalue)
            && !(isCxxRecordValue(rvalue) && isParallelStorageJoin(rvalue, rhsStorage))
            && !(isCxxRecordValue(lvalue) && !isCxxRecordValue(rvalue)
                 && isParallelStorageJoin(rvalue, rhsStorage)))
            rhsStorage = nullptr;
        auto collectOperatorOperandRules = [&]() {
            std::vector<antlr4::ParserRuleContext*> operands;
            if (ctx == nullptr) return operands;
            for (auto* child : ctx->children)
                if (auto* rule = TreeAs<antlr4::ParserRuleContext>(child))
                    if (!RuleAs<CFlatParser::AssignmentOperatorContext>(rule))
                        operands.push_back(rule);
            return operands;
        };
        const auto operandRules = collectOperatorOperandRules();
        auto* currentRhsOperandRule = rhsOperandRule;
        if (currentRhsOperandRule == nullptr && operandRules.size() == 2)
            currentRhsOperandRule = operandRules[1];
        /*
         * An explicit `move` of a non-trivial C++ record keeps its source slot (ParseMoveExpression):
         * the rvalue read straight from it is an xvalue. When a candidate takes that operand as a
         * sink (`T&&` or by value) it binds in place, as `f(move d)` does; a candidate set of
         * only `const T&` keeps the materialized-temp path.
         */
        std::string rhsXvalueType;
        if (rhsIsRvalue && rhsStorage != nullptr && isCxxRecordValue(rvalue))
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(rvalue);
                load != nullptr && load->getPointerOperand() == rhsStorage)
                if (currentRhsOperandRule == nullptr
                    || !IsSameTypeCastOfDefault(currentRhsOperandRule, rhsTypeName))
                    rhsXvalueType = llvm::cast<llvm::StructType>(rvalue->getType())->getName().str();
        auto rhsXvalueSink = [&](const LLVMBackend::TypeAndValue& param) {
            return !rhsXvalueType.empty() && param.TypeName == rhsXvalueType
                && (param.IsRvalueRef || (!param.Pointer && !param.IsAlias));
        };
        // T235: a prvalue left operand read from its own sret/ctor slot is a sink like the right one.
        std::string lhsXvalueType;
        if (lhsIsRvalue && lhsStorage != nullptr && isCxxRecordValue(lvalue))
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(lvalue);
                load != nullptr && load->getPointerOperand() == lhsStorage)
                lhsXvalueType = llvm::cast<llvm::StructType>(lvalue->getType())->getName().str();
        auto lhsXvalueSink = [&](const LLVMBackend::TypeAndValue& param) {
            return !lhsXvalueType.empty() && param.TypeName == lhsXvalueType
                && (param.IsRvalueRef || (!param.Pointer && !param.IsAlias));
        };

        // A C++ right operand keeps the left literal as the `char*` a C++ free operator is
        // declared over; wrapping it would offer only CFlat 'string' candidates.
        bool lhsStringLiteral = false;
        const bool equalityComparison = op == "==" || op == "!=";
        const bool lhsIsBareNullptr = lhsPointerDepth == 0
            && llvm::isa<llvm::ConstantPointerNull>(lvalue);
        const bool rhsIsBareNullptr = rhsPointerDepth == 0
            && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(rvalue);

        // If the LHS is a string literal (ptr to global constant), wrap it
        // as a %string struct so operator+(string, ...) can match.
        if (lvalue->getType()->isPointerTy())
        {
            if (auto* c = llvm::dyn_cast<llvm::Constant>(lvalue))
            {
                if (compiler->stringLiteralLenByPtr.count(c))
                {
                    // Preserve raw pointer comparison for a string literal and bare nullptr.
                    if (isCxxRecordValue(rvalue))
                        lhsStringLiteral = true;
                    else if (!(equalityComparison && rhsIsBareNullptr))
                        lvalue = compiler->WrapStringLiteralAsString(lvalue);
                }
            }
        }

        auto* ty = lvalue->getType();
        auto* stringTy = llvm::StructType::getTypeByName(*compiler->context, "string");
        const bool lhsIsStringValue = stringTy != nullptr && ty == stringTy;
        const bool rhsIsStringValue = stringTy != nullptr && rvalue != nullptr
            && rvalue->getType() == stringTy;
        if (equalityComparison && rhsIsStringValue && !lhsIsStringValue
            && lvalue->getType()->isPointerTy() && lhsPointerDepth == 1
            && compiler->ResolveTypeAlias(lhsTypeName) == "char")
        {
            // Match the literal-left route: wrap a runtime C string as a borrowed string value
            // before native operator lookup, while leaving pointer-pointer comparisons intact.
            llvm::Value* convertedLeft = compiler->WrapStringLiteralAsString(lvalue);
            return TryBinaryOperatorOverload(
                convertedLeft, op, rvalue, ctx, stringTy,
                rhsPointerDepth, rhsElemPointer, nullptr, rhsStorage,
                reportMissing, allowReversed, true, rhsIsRvalue,
                "string", rhsTypeName, 0, false,
                {}, {}, false, rhsCallerName, rhsFieldName, rhsIsElementAccess,
                {}, rhsConditionalMoves, rhsCxxPointeeConst, {}, rhsArithIdentity,
                rhsExplicitMove, false, false, rhsCxxNullptrT, false,
                false, 0, rhsObjectCv, false, false, nullptr, rhsOperandRule,
                rhsBitfieldStorage, enumCompoundRefusalCtx, enumCompoundOperator,
                cxxFreeOperatorSelected, writtenOperatorForDiagnostic,
                0, rhsCxxVolatileMask);
        }
        const bool anyComparison = equalityComparison
            || op == "<" || op == ">" || op == "<=" || op == ">=";
        if (anyComparison
            && ((lhsIsStringValue && rhsIsBareNullptr)
                || (rhsIsStringValue && lhsIsBareNullptr)))
        {
            LogErrorContext(ctx,
                "a 'string' is a value type and cannot be compared to nullptr; "
                "compare with an empty string or use .length()");
            return nullptr;
        }
        // Concatenation with a bare nullptr would strlen a null buffer at run time (`s + nullptr`, `s += nullptr`).
        if (op == "+" && ((lhsIsStringValue && rhsIsBareNullptr)
                || (rhsIsStringValue && lhsIsBareNullptr)))
        {
            LogErrorContext(ctx,
                "a 'string' is a value type and cannot be concatenated with nullptr; "
                "concatenate with an empty string instead");
            return nullptr;
        }
        /*
         * A right operand that is a pointer no depth describes (`T(*)[N]` from an array of
         * arrays, depth -1) or with no identity at all must never satisfy a C++ `U*` parameter of
         * a specific depth: clang refuses it, and a guess binds `char*` data to a `char**` slot.
         * Null and string literals convert to any pointer and stay exempt.
         */
        const bool rhsDepthUnproven = rvalue != nullptr && rvalue->getType()->isPointerTy()
            && (rhsPointerDepth < 0 || (rhsPointerDepth == 0 && rhsTypeName.empty()))
            && !llvm::isa<llvm::ConstantPointerNull>(rvalue)
            && !(llvm::isa<llvm::Constant>(rvalue)
                 && compiler->stringLiteralLenByPtr.count(llvm::cast<llvm::Constant>(rvalue)));
        auto isTypedPointerParam = [&](const LLVMBackend::FunctionSymbol& candidate, size_t index) {
            if (!candidate.IsCxx || index >= candidate.Parameters.size()) return false;
            auto rawIt = compiler->cxxFunctionSignatures_.find(candidate.SourceName);
            if (rawIt != compiler->cxxFunctionSignatures_.end())
                for (const auto& raw : rawIt->second)
                    if (raw.linkageName == candidate.UniqueName && index < raw.paramSpellings.size())
                        return raw.paramSpellings[index].find('*') != std::string::npos
                            && raw.paramSpellings[index].find("void") == std::string::npos;
            // No recorded spelling: the mapped shape, where a reference is a pointer too.
            const auto& param = candidate.Parameters[index];
            return param.Pointer && !param.IsAlias && !param.CxxConstRef() && !param.IsRvalueRef
                && !param.TypeName.empty() && param.TypeName != "void";
        };
        auto refuseUnprovenPointer = [&](const std::string& operatorName) {
            LogErrorContext(ctx, std::format(
                "C++ '{}' cannot bind its right operand: the pointer's pointee type is not known here (a pointer to an array does not convert to a typed pointer parameter).",
                operatorName));
        };
        /*
         * C++20 REWRITES 'a != b' as '!(a == b)', so a class compiled at that standard (every
         * libc++ iterator, for one) declares only operator==. Bind the equality and negate it
         * when the type has no operator!= of its own; a bound '==' that does not yield an
         * integer is left alone.
         */
        auto negateEquality = [&]() -> llvm::Value* {
            if (op != "!=") return nullptr;
            overloadOperandDecay_ = decayHint;
            llvm::Value* eq = TryBinaryOperatorOverload(lvalue, "==", rvalue, ctx, lhsElemType,
                                                        rhsPointerDepth, rhsElemPointer, lhsStorage,
                                                        rhsStorage, false, allowReversed,
                lhsIsRvalue, rhsIsRvalue,
                                                        lhsTypeName, rhsTypeName, lhsPointerDepth, lhsElemPointer,
                                                        {}, {}, false, {}, {}, false, {}, {}, rhsCxxPointeeConst, lhsArithIdentity, rhsArithIdentity, rhsExplicitMove, lhsExplicitMove,
                                                        lhsCxxNullptrT, rhsCxxNullptrT,
                                                        lhsMaterializedPrvalue, lhsCxxPointeeConst,
                                                        lhsObjectCv, rhsObjectCv,
                                                        false, false, nullptr, nullptr, nullptr, nullptr,
                                                        std::string(), nullptr, "!=",
                                                        lhsCxxVolatileMask, rhsCxxVolatileMask);
            if (eq == nullptr || !eq->getType()->isIntegerTy()) return nullptr;
            if (eq->getType()->isIntegerTy(1)) return compiler->builder->CreateNot(eq);
            return compiler->builder->CreateICmpEQ(eq,
                       llvm::ConstantInt::get(eq->getType(), 0));
        };

        auto tryBoolComparisonConversion = [&]() -> llvm::Value* {
            if (op != "==" && op != "!=" && op != "&&" && op != "||") return nullptr;
            if (lvalue == nullptr || rvalue == nullptr) return nullptr;
            auto isEnumOperand = [&](const std::string& name) {
                return !name.empty() && (compiler->IsScopedEnumTypeName(name)
                    || !compiler->ResolveEnumTypeName(name).empty());
            };
            // A C++ class's bool conversion cannot erase a scoped enum's identity to make an
            // otherwise ill-formed comparison viable. Let the C++ operator candidate set decide.
            if ((isCxxRecordValue(lvalue) && isEnumOperand(rhsTypeName))
                || (isCxxRecordValue(rvalue) && isEnumOperand(lhsTypeName)))
                return nullptr;
            if (op == "==" || op == "!=")
            {
                auto hasExplicitOperatorBool = [&](llvm::Value* value,
                                                   const std::string& name) {
                    if (value == nullptr || name.empty() || !compiler->IsCxxRecord(name))
                        return false;
                    compiler->EnsureCxxMemberProjected(name, "operator bool");
                    const auto* info = compiler->GetCxxClassInfo(name);
                    return info != nullptr
                        && info->explicitConversions.count("operator bool") != 0;
                };
                if (hasExplicitOperatorBool(lvalue, lhsTypeName)
                    || hasExplicitOperatorBool(rvalue, rhsTypeName))
                {
                    auto operandType = [&](llvm::Value* value, const std::string& name) {
                        if (!name.empty())
                            return SpellType(*compiler,
                                LLVMBackend::TypeAndValue{ .TypeName = name });
                        if (auto* structType = llvm::dyn_cast<llvm::StructType>(value->getType());
                            structType != nullptr && structType->hasName())
                            return structType->getName().str();
                        return ScalarTypeNameForValue(value->getType());
                    };
                    const std::string leftType = operandType(lvalue, lhsTypeName);
                    const std::string rightType = operandType(rvalue, rhsTypeName);
                    LogErrorContext(ctx, std::format(
                        "invalid operands to binary expression ('{}' and '{}')",
                        leftType, rightType));
                    // Placeholder result so the caller does not cascade a "no operator" error.
                    return llvm::ConstantInt::getFalse(lvalue->getContext());
                }
            }
            // Only a class with an `operator bool` takes part (the way a condition converts it);
            // a class whose conversions are `operator int` / `operator double` is not a bool
            // comparison and must keep resolving through its own operators.
            auto convertClassToBool = [&](llvm::Value* value, const std::string& name) {
                if (name.empty() || (!compiler->IsCxxRecord(name)
                    && compiler->generatedCxxRecords_.count(name) == 0))
                    return value;
                EnsureOperatorBoolForValue(value);
                if (!compiler->HasOperatorBoolForType(value->getType())) return value;
                return compiler->CoerceToBoolCondition(value);
            };
            llvm::Value* left = convertClassToBool(lvalue, lhsTypeName);
            llvm::Value* right = convertClassToBool(rvalue, rhsTypeName);
            if (left == nullptr || right == nullptr || (left == lvalue && right == rvalue))
                return nullptr;
            if (op == "&&" || op == "||")
            {
                auto toBool = [&](llvm::Value* value) -> llvm::Value* {
                    if (value->getType()->isIntegerTy(1)) return value;
                    if (value->getType()->isIntegerTy())
                        return compiler->builder->CreateICmpNE(
                            value, llvm::ConstantInt::get(value->getType(), 0));
                    return nullptr;
                };
                left = toBool(left);
                right = toBool(right);
                if (left == nullptr || right == nullptr) return nullptr;
                return compiler->CreateOperation(op == "&&" ? LLVMBackend::Operation::LogicalAnd
                                                            : LLVMBackend::Operation::LogicalOr,
                                                 left, right);
            }
            else if (left->getType()->isIntegerTy(1) && right->getType()->isIntegerTy()
                     && !right->getType()->isIntegerTy(1))
                left = compiler->builder->CreateZExt(left, right->getType());
            else if (right->getType()->isIntegerTy(1) && left->getType()->isIntegerTy()
                     && !left->getType()->isIntegerTy(1))
                right = compiler->builder->CreateZExt(right, left->getType());
            if (left->getType() != right->getType()) return nullptr;
            return compiler->CreateOperation(op, left, right, false, false);
        };

        // C++ free operators are registered under a private namespace-qualified alias. Trigger
        // deferred binding for the namespaces of both class operands, then call the matching free
        // function through the normal overload/ABI path. The raw spelling is consulted only to
        // distinguish `const T&` from an actual `T*`; both have the same mapped pointer shape.
        // The last ADL-form request clang itself rejected (its text), for the T85 drop fallback.
        std::string adlClangRefusal;
        // True when that refusal is clang's "is ambiguous" diagnostic: refused, never a fallback.
        bool adlClangAmbiguous = false;
        const std::string diagnosticOperator = writtenOperatorForDiagnostic.empty()
            ? op : writtenOperatorForDiagnostic;
        const std::string rewrittenCandidateOperator = !writtenOperatorForDiagnostic.empty()
            ? (writtenOperatorForDiagnostic != op ? op : std::string())
            : std::string();
        const bool hasWrittenOperatorRewrite = !rewrittenCandidateOperator.empty();
        const std::string& operatorForDiagnostic = diagnosticOperator;
        const std::string rewrittenCandidateNote = hasWrittenOperatorRewrite
            ? std::format(" (C++20 rewritten '{}' candidate)", rewrittenCandidateOperator) : std::string();
        auto withWrittenOperatorRewrite = [&](const std::string& diagnostic) {
            if (!hasWrittenOperatorRewrite) return diagnostic;
            return std::format("C++20 rewritten operator '{}' from '{}': {}",
                diagnosticOperator, rewrittenCandidateOperator, diagnostic);
        };
        auto logAdlClangRefusal = [&](antlr4::ParserRuleContext* diagnosticCtx) {
            // Keep the written operator first while retaining Clang's rewritten-candidate detail.
            if (adlClangAmbiguous && hasWrittenOperatorRewrite)
                LogErrorContext(diagnosticCtx, std::format(
                    "use of overloaded operator '{}' is ambiguous (C++20 rewritten '{}' candidates); {}",
                    diagnosticOperator, rewrittenCandidateOperator, adlClangRefusal));
            else if (hasWrittenOperatorRewrite)
                LogErrorContext(diagnosticCtx, withWrittenOperatorRewrite(adlClangRefusal));
            else
                LogErrorContext(diagnosticCtx, adlClangRefusal);
        };
        // clangDecides: the ADL form asks clang even for a class hiding nothing (T85 template rank).
        const auto& operands = operandRules;
        // The rhs operand's C++ value category (CxxArgumentLvalueKind), read from this one place.
        auto rhsOperandCategory = [&]() -> int8_t {
            return currentRhsOperandRule != nullptr ? CxxArgumentLvalueKind(currentRhsOperandRule)
                                                    : int8_t(-1);
        };
        std::set<std::string> binaryExcludedLinkages;
        std::string binaryExcludedTable;
        auto cxxTemplatePointerReferenceName = [&](const std::string& sourceName,
                                                   size_t parameterIndex,
                                                   size_t arity,
                                                   const std::string& classOperandType,
                                                   const std::string& operatorName) -> std::string {
            auto templates = compiler->cxxFunctionTemplates_.find(sourceName);
            if (templates == compiler->cxxFunctionTemplates_.end()) return {};
            const bool filterReceiver = !classOperandType.empty();
            const std::string canonicalClass = filterReceiver
                ? compiler->CxxRecordCanonicalSpelling(classOperandType) : std::string();
            if (filterReceiver && canonicalClass.empty()) return {};
            auto receiverBase = [&](std::string spelling) {
                for (const char* tag : { "class ", "struct ", "union " })
                    if (spelling.starts_with(tag)) { spelling.erase(0, std::strlen(tag)); break; }
                for (const char* cv : { "const ", "volatile " })
                    if (spelling.starts_with(cv)) { spelling.erase(0, std::strlen(cv)); break; }
                while (!spelling.empty() && (spelling.back() == '&' || spelling.back() == ' '))
                    spelling.pop_back();
                for (const char* cv : { " const", " volatile" })
                    if (spelling.ends_with(cv)) { spelling.erase(spelling.size() - std::strlen(cv)); break; }
                const size_t templateArgs = spelling.find('<');
                if (templateArgs != std::string::npos) spelling.erase(templateArgs);
                return compiler->SqueezeCxxSpelling(spelling);
            };
            const std::string expectedReceiver = filterReceiver ? receiverBase(canonicalClass) : std::string();
            const cflat_cinterop::RawFunctionTemplate* match = nullptr;
            for (const auto& raw : templates->second)
            {
                if (raw.kind != cflat_cinterop::RawFunctionTemplate::Free
                    || arity < raw.minArity || (!raw.hasParameterPack && arity > raw.maxArity)
                    || parameterIndex >= raw.parameterTypes.size() || raw.parameterTypes.empty())
                    continue;
                std::string rawReceiver = receiverBase(raw.parameterTypes.front());
                const bool dependentReceiver = std::find(raw.typeParameterNames.begin(),
                    raw.typeParameterNames.end(), rawReceiver) != raw.typeParameterNames.end();
                if (filterReceiver && rawReceiver.find("::") == std::string::npos)
                    if (const size_t nsEnd = raw.name.rfind('.'); nsEnd != std::string::npos)
                    {
                        std::string nameSpace = raw.name.substr(0, nsEnd);
                        for (size_t pos = 0; (pos = nameSpace.find('.', pos)) != std::string::npos; )
                        {
                            nameSpace.replace(pos, 1, "::");
                            pos += 2;
                        }
                        rawReceiver = nameSpace + "::" + rawReceiver;
                    }
                if (filterReceiver && rawReceiver != expectedReceiver && !dependentReceiver) continue;
                const std::string& spelling = raw.parameterTypes[parameterIndex];
                const size_t reference = spelling.find('&');
                const size_t pointer = spelling.rfind('*');
                const size_t pointerConst = pointer == std::string::npos
                    ? std::string::npos : spelling.find("const", pointer);
                const bool nonConstPointerReference = reference != std::string::npos
                    && spelling.find("&&") == std::string::npos
                    && pointer != std::string::npos && pointer < reference
                    && (pointerConst == std::string::npos || pointerConst >= reference);
                if (!nonConstPointerReference || match != nullptr) return {};
                match = &raw;
            }
            if (match == nullptr || parameterIndex >= match->parameterNames.size()) return {};
            return match->parameterNames[parameterIndex];
        };
        auto cxxMemberPointerReferenceName = [&](const std::string& classOperandType,
                                                  const std::string& operatorName,
                                                  size_t parameterIndex) -> std::string {
            if (classOperandType.empty() || parameterIndex != 1) return {};
            compiler->EnsureCxxMemberProjected(classOperandType, operatorName);
            auto functions = compiler->functionTable.find(operatorName);
            if (functions == compiler->functionTable.end()) return {};
            for (const auto& candidate : functions->second)
            {
                if (!candidate.IsCxx || !isMemberCandidate(candidate)
                    || candidate.Parameters.size() <= parameterIndex
                    || candidate.Parameters[0].TypeName != classOperandType)
                    continue;
                const auto& parameter = candidate.Parameters[parameterIndex];
                bool pointerReference = parameter.IsCxxRefToPointer
                    && !parameter.CxxConstRef() && !parameter.IsRvalueRef;
                auto signatures = compiler->cxxFunctionSignatures_.find(candidate.SourceName);
                if (signatures != compiler->cxxFunctionSignatures_.end())
                    for (const auto& signature : signatures->second)
                        if (signature.linkageName == candidate.UniqueName
                            && parameterIndex < signature.paramSpellings.size())
                        {
                            const std::string& spelling = signature.paramSpellings[parameterIndex];
                            const size_t reference = spelling.find('&');
                            const size_t pointer = spelling.rfind('*');
                            const size_t pointerConst = pointer == std::string::npos
                                ? std::string::npos : spelling.find("const", pointer);
                            pointerReference = reference != std::string::npos
                                && spelling.find("&&") == std::string::npos
                                && pointer != std::string::npos && pointer < reference
                                && (pointerConst == std::string::npos || pointerConst >= reference);
                            break;
                        }
                if (pointerReference)
                    return parameter.VariableName.empty() ? "argument" : parameter.VariableName;
            }
            return {};
        };
        auto tryFreeOperator = [&](bool adlOnly = false, bool clangDecides = false,
                                   bool memberFreeRanking = false) -> llvm::Value* {
            if (ctx != nullptr && ctx == cxxAdlAmbiguousCtx_) return nullptr;
            llvm::Value* freeLhsStorage = lhsIsRvalue ? nullptr : lhsStorage;
            llvm::Value* freeRhsStorage = rhsIsRvalue ? nullptr : rhsStorage;
            auto structInfo = [](llvm::Value* value) {
                std::pair<llvm::StructType*, std::string> result;
                if (value == nullptr || !value->getType()->isStructTy()) return result;
                auto* st = llvm::cast<llvm::StructType>(value->getType());
                if (st->isLiteral() || !st->hasName()) return result;
                result.first = st;
                result.second = st->getName().str();
                return result;
            };
            auto leftInfo = structInfo(lvalue);
            auto rightInfo = structInfo(rvalue);
            auto operands = collectOperatorOperandRules();
            auto setLiteralIdentity = [&](LLVMBackend::NamedVariable& arg, size_t side) {
                arg.CxxArithIdentity = side == 0 ? lhsArithIdentity : rhsArithIdentity;
                if (arg.CxxArithIdentity.empty())
                {
                    const std::string& sourceTypeName = side == 0 ? lhsTypeName : rhsTypeName;
                    llvm::Value* value = side == 0 ? lvalue : rvalue;
                    arg.CxxArithIdentity = CxxScalarOperandIdentity(
                        compiler, {}, sourceTypeName, value);
                }
                // A native operator ranks an `auto z = 65;` operand as the i8 it is.
                if (LLVMBackend::IsCxxIntStoredNarrow(arg, arg.BaseType)
                    && !compiler->IsCxxRecord(leftInfo.second) && !compiler->IsCxxRecord(rightInfo.second))
                    arg.CxxArithIdentity = side == 0 ? lhsTypeName : rhsTypeName;
                if (operands.size() == 2 && side < operands.size())
                    StampOverloadLiteralIdentity(arg, operands[side]);
                // A suffixed literal (`2L`, `2LL`) is named by its ladder rung, not the i64 machine
                // name "long long", which no integer parameter matches by name.
                if (arg.LiteralIdentitySuffixed && !arg.TypeAndValue.Pointer && arg.BaseType != nullptr
                    && arg.BaseType->isIntegerTy())
                {
                    LLVMBackend::TypeAndValue rung;
                    rung.TypeName = arg.LiteralIdentity;
                    // LLP64: a `2L`/`2UL` rung lowers at i32, whose machine name is "int".
                    const bool llp64LongRung = arg.TypeAndValue.TypeName == "int" && arg.BaseType->isIntegerTy(32)
                        && (arg.LiteralIdentity == "long" || arg.LiteralIdentity == "ulong");
                    if (rung.IsInteger() != -1 && (arg.TypeAndValue.TypeName == "long long" || llp64LongRung)
                        && arg.TypeAndValue.TypeName != arg.LiteralIdentity)
                        arg.TypeAndValue.TypeName = arg.LiteralIdentity;
                }
                // An operand named as its enum keeps that type (clang promotes it itself); an
                // `operator+(E, int)` or `operator||(const C&, E)` must see `E`, not `int`.
                if (!compiler->ResolveEnumTypeName(arg.TypeAndValue.TypeName).empty())
                {
                    arg.CxxArithIdentity.clear();
                    return;
                }
                if (arg.LiteralIdentity.empty() && !arg.CxxArithIdentity.empty()
                    && arg.BaseType != nullptr
                    && (arg.BaseType->isIntegerTy() || arg.BaseType->isFloatingPointTy()))
                    arg.TypeAndValue.TypeName = arg.CxxArithIdentity;
            };
            auto isFat = [](const std::string& typeName) {
                return typeName == "__iface_fat_ptr" || typeName == "__closure_fat_ptr";
            };
            // Two scalars: only the imported-enum branch below can bind (no class wildcard).
            if (leftInfo.second.empty() && rightInfo.second.empty()
                && (adlOnly || (lhsTypeName.empty() && rhsTypeName.empty())))
                return nullptr;
            if (isFat(leftInfo.second) || isFat(rightInfo.second)) return nullptr;

            std::vector<std::string> namespaces;
            auto addNamespace = [&](const std::string& typeName) {
                if (typeName.empty()) return;
                // Template arguments follow the first '$' and carry their own dots
                // ("std.__wrap_iter$std.stringptr"); the namespace comes from the base name.
                const std::string base = typeName.substr(0, typeName.find('$'));
                const size_t dot = base.rfind('.');
                const std::string ns = dot == std::string::npos
                    ? std::string() : base.substr(0, dot);
                if (std::find(namespaces.begin(), namespaces.end(), ns) == namespaces.end())
                    namespaces.push_back(ns);
            };
            addNamespace(leftInfo.second);
            addNamespace(rightInfo.second);
            if (std::find(namespaces.begin(), namespaces.end(), std::string()) == namespaces.end())
                namespaces.push_back(std::string());

            const std::string opName = "operator" + op;
            /*
             * The free operator may be a FUNCTION TEMPLATE over the operand's class template -
             * every libc++ basic_string operator is. Nothing is registered for it until some
             * concrete operand pair asks, so instantiate one for THESE operands through the same
             * generated-wrapper path an ordinary C++ template call uses. The wrapper is keyed and
             * registered on the operand pair, never on the shared "ns.operatorX" name, so one
             * pair's wrapper can never answer for another.
             */
            auto callOperatorTemplate = [&](const std::string& sourceName,
                                            bool adlInfix = false,
                                            bool offerCandidate = false,
                                            std::string* offeredLinkage = nullptr,
                                            bool* beyondModelOut = nullptr,
                                            bool constPointees = false,
                                            bool allowGlobalOperatorAdl = false) -> llvm::Value* {
                if (lvalue == nullptr || rvalue == nullptr) return nullptr;
                if (!adlInfix && !compiler->HasCxxFunctionTemplate(sourceName)) return nullptr;
                auto templateArgument = [&](llvm::Value* value, llvm::Value* storage,
                                            llvm::Value* ownSlot,
                                            llvm::StructType* structType,
                                            const std::string& typeName,
                                            const std::string& sourceTypeName,
                                            int pointerDepth, bool elemPointer,
                                            bool cxxNullptrT,
                                            bool pointeeConst = false,
                                            bool elideOperatorLhs = false) {
                    LLVMBackend::NamedVariable arg;
                    arg.Primary = value;
                    arg.Storage = storage;
                    arg.BaseType = value != nullptr ? value->getType() : nullptr;
                    arg.TypeAndValue.TypeName = typeName;
                    arg.TypeAndValue.IsCxxNullptrT = cxxNullptrT;
                    if (storage != nullptr)
                    {
                        auto* constGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
                            llvm::getUnderlyingObject(storage));
                        arg.TypeAndValue.SetCxxConstRef(compiler->IsCxxConstReferent(storage)
                            || (constGlobal != nullptr && !compiler->IsCxxMutableFieldAccess(storage)
                                && (constGlobal->isConstant()
                                || compiler->IsConstHeaderGlobal(constGlobal))));
                    }
                    // A SCALAR operand has no struct name; its declared name is the only thing
                    // that tells a C++ template `char` from `i8` or `long` from `i64`.
                    if (typeName.empty())
                    {
                        const bool namedEnum = !sourceTypeName.empty()
                            && value != nullptr && value->getType()->isIntegerTy()
                            && !LLVMBackend::IsPrimitiveTypeName(sourceTypeName)
                            && !compiler->IsCxxRecord(sourceTypeName)
                            && !compiler->IsDataStructure(sourceTypeName);
                        if (!sourceTypeName.empty()
                            && (!compiler->ResolveEnumTypeName(sourceTypeName).empty()
                                || namedEnum))
                        {
                            arg.TypeAndValue.TypeName = sourceTypeName;
                            arg.TypeAndValue.IsScopedEnum =
                                compiler->IsScopedEnumTypeName(sourceTypeName);
                            arg.TypeAndValue.Rare.assign(&LLVMBackend::TypeAndValue::RareFieldGroup::EnumBacking,
                                compiler->GetEnumBackingType(sourceTypeName));
                        }
                        else
                            arg.InferSourceTypeName = sourceTypeName;
                    }
                    // A pointer's declared name is its POINTEE: stamp the recorded depth or `s + p` binds the
                    // `char` overload. An unrecorded depth withholds the name, never guessed.
                    if (value != nullptr && value->getType()->isPointerTy())
                    {
                        if (pointerDepth >= 1)
                        {
                            arg.TypeAndValue.Pointer = true;
                            arg.TypeAndValue.PointerDepth = pointerDepth;
                            arg.TypeAndValue.ElemPointer = elemPointer;
                            // `s.c_str()` stays `const char*` to C++ overload resolution.
                            arg.TypeAndValue.SetPointeeConstBit(pointeeConst);
                        }
                        else if (typeName.empty() && !cxxNullptrT) arg.InferSourceTypeName.clear();
                    }
                    arg.IsRvalue = structType != nullptr && storage == nullptr;
                    // A temporary read from its own slot (or a '?:' slot join) passes that slot;
                    // a bitwise re-spill is a second object no ctor built.
                    auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
                    const bool ownValue = ownSlot != nullptr
                        && ((load != nullptr && load->getPointerOperand() == ownSlot)
                            || isParallelStorageJoin(value, ownSlot));
                    llvm::Value* lhsPrvalueSlot = ownSlot != nullptr ? ownSlot
                        : (elideOperatorLhs ? compiler->StorageOfLoadedCxxObject(value) : nullptr);
                    const bool elideShiftLhs = (op == "<<" || op == ">>")
                        && elideOperatorLhs && !lhsExplicitMove && arg.IsRvalue
                        && lhsPrvalueSlot != nullptr
                        && compiler->IsForeignNontrivialCxxClass(typeName);
                    if (structType != nullptr && arg.Storage == nullptr && arg.IsRvalue
                        && (ownValue || elideShiftLhs))
                        arg.Storage = elideShiftLhs ? lhsPrvalueSlot : ownSlot;
                    if (elideShiftLhs && arg.Storage != nullptr)
                        arg.IsCxxPrvalueTemp = true;
                    else if (structType != nullptr && arg.Storage == nullptr)
                    {
                        auto* temp = compiler->CreateAlloca(structType);
                        compiler->CreateAssignment(value, temp);
                        arg.Storage = temp;
                    }
                    return arg;
                };
                std::vector<LLVMBackend::NamedVariable> templateArgs;
                const bool lhsPointerHasEnumPartner = lvalue->getType()->isPointerTy()
                    && rvalue != nullptr
                    && !CxxImportedEnumKey(compiler, rhsTypeName, rhsPointerDepth, rvalue).empty();
                // ICP3: `p < c` / `p - c` keep p's const pointee, or the wrapper's `char*` refuses a `const char*` p.
                const bool lhsPointerComparesClass = lvalue->getType()->isPointerTy()
                    && (IsComparisonOperatorText(op) || op == "+" || op == "-") && isCxxRecordValue(rvalue);
                templateArgs.push_back(templateArgument(lvalue, freeLhsStorage, lhsStorage,
                                                       leftInfo.first, leftInfo.second, lhsTypeName,
                                                       lhsPointerDepth, lhsElemPointer,
                                                       lhsCxxNullptrT,
                                                       lhsCxxPointeeConst
                                                           && (lhsPointerHasEnumPartner || lhsPointerComparesClass),
                                                       true));
                templateArgs.push_back(templateArgument(rvalue, freeRhsStorage, rhsStorage,
                                                        rightInfo.first, rightInfo.second, rhsTypeName,
                                                        rhsPointerDepth, rhsElemPointer,
                                                        rhsCxxNullptrT,
                                                        rhsCxxPointeeConst));
                // A pointer operand's volatile pointee levels reach clang as written (`volatile char*`).
                auto keepVolatile = [](LLVMBackend::NamedVariable& argument, uint32_t mask) {
                    const int depth = argument.TypeAndValue.ValuePointerDepth();
                    if (!argument.TypeAndValue.Pointer || depth < 1) return;
                    argument.TypeAndValue.CxxVolatileMask |= mask;
                    if ((mask & (1u << (depth - 1))) != 0) argument.TypeAndValue.IsCxxPointeeVolatile = true;
                };
                keepVolatile(templateArgs[0], lhsCxxVolatileMask);
                keepVolatile(templateArgs[1], rhsCxxVolatileMask);
                if (rhsExplicitMove && templateArgs.size() == 2)
                    templateArgs[1].IsExplicitMove = true;
                if (lhsExplicitMove && templateArgs.size() == 2)
                    templateArgs[0].IsExplicitMove = true;
                if (lhsExplicitMove && templateArgs.size() == 2)
                    compiler->TakeCxxOperatorEarlyMove(templateArgs[0], lhsStorage);
                // `a OP b` with exactly two operands: their syntax decides lvalue-ness.
                if (operands.size() == 2)
                    for (size_t side = 0; side < 2; ++side)
                        templateArgs[side].CxxLvalueKind = CxxArgumentLvalueKind(operands[side]);
                for (size_t side = 0; side < templateArgs.size(); ++side)
                    setLiteralIdentity(templateArgs[side], side);
                // clang ranks a const pointee as written (`const int*`), not as the CFlat value's `int*`.
                if (constPointees)
                    for (auto& argument : templateArgs)
                        if (argument.TypeAndValue.Pointer && compiler->CxxArgumentPointeeConst(argument))
                            argument.TypeAndValue.SetPointeeConstBit(true);
                std::vector<std::string> explicitTemplateArgs;
                std::vector<int> offeredBinding;
                std::optional<cflat_cinterop::RawFunctionTemplate> offeredRaw;
                if (offerCandidate)
                {
                    auto typeArgument = [&](const LLVMBackend::NamedVariable& argument,
                                            std::string& out) {
                        const std::string integer = argument.LiteralIdentity.empty()
                            ? compiler->IntegerArgumentIdentity(argument, true) : argument.LiteralIdentity.get();
                        if (!integer.empty())
                        {
                            std::string compact;
                            for (char c : integer)
                                if (!std::isspace(static_cast<unsigned char>(c))) compact += c;
                            if (const char* mapped = CxxCompactIntegerSpellingToCflat(compact))
                                out = mapped;
                            else
                                out = integer;
                        }
                        else
                        {
                            out = argument.TypeAndValue.TypeName.empty()
                                ? argument.InferSourceTypeName.get() : argument.TypeAndValue.TypeName;
                            if (out.empty()) return false;
                            if (argument.TypeAndValue.Pointer)
                            {
                                if (argument.TypeAndValue.PointerDepth < 1) return false;
                                for (int depth = 0; depth < argument.TypeAndValue.PointerDepth; ++depth)
                                    out += "*";
                            }
                        }
                        std::string spelling;
                        return compiler->CxxTemplateArgSpellingForCflatType(out, spelling);
                    };
                    auto templates = compiler->cxxFunctionTemplates_.find(sourceName);
                    if (templates == compiler->cxxFunctionTemplates_.end()) return nullptr;
                    // A declared parameter without cv, references and blanks; `::` as `.`.
                    auto bareSpelling = [](std::string type) {
                        for (const char* drop : { "const ", "volatile ", "&", " " })
                            for (size_t pos; (pos = type.find(drop)) != std::string::npos; )
                                type.erase(pos, std::strlen(drop));
                        for (size_t pos; (pos = type.find("::")) != std::string::npos; )
                            type.replace(pos, 2, ".");
                        if (!type.empty() && type.front() == '.') type.erase(0, 1);
                        return type;
                    };
                    // The declared name may be unqualified (`const TT &`) against the object's `ns.TT`.
                    auto namesClass = [](const std::string& objectName, const std::string& declared) {
                        return !objectName.empty() && !declared.empty() && (objectName == declared
                            || (objectName.size() > declared.size() && objectName.compare(
                                objectName.size() - declared.size() - 1, std::string::npos, "." + declared) == 0));
                    };
                    using RawTemplate = cflat_cinterop::RawFunctionTemplate;
                    auto isTypeParameter = [](const RawTemplate& raw, const std::string& name) {
                        return !name.empty() && std::find(raw.typeParameterNames.begin(),
                            raw.typeParameterNames.end(), name) != raw.typeParameterNames.end();
                    };
                    auto mentionsTypeParameter = [&](const RawTemplate& raw, const std::string& spelling) {
                        for (size_t i = 0; i < spelling.size();)
                        {
                            const auto word = [&](size_t k) {
                                return k < spelling.size() && (std::isalnum(static_cast<unsigned char>(spelling[k]))
                                    || spelling[k] == '_');
                            };
                            if (!word(i)) { ++i; continue; }
                            size_t j = i;
                            while (word(j)) ++j;
                            if (isTypeParameter(raw, spelling.substr(i, j - i))) return true;
                            i = j;
                        }
                        return false;
                    };
                    /*
                     * Each operand position against one template: 0 not viable, 1 no template parameter
                     * (clang judges the conversion), 2 deduced directly from the operand (`U`, `U&`,
                     * `const U&`, `U*`), 3 a shape this model does not deduce (clang decides the call).
                     */
                    struct Position { int kind = 0; std::string parameter; int binding = 0; bool pointer = false;
                                      bool pointeeConst = false; bool constPointee = false; };
                    auto classify = [&](const RawTemplate& raw, size_t i) {
                        Position p;
                        const std::string& declared = raw.parameterTypes[i];
                        const std::string bare = bareSpelling(declared);
                        const auto& tv = templateArgs[i].TypeAndValue;
                        llvm::Value* operand = i == 0 ? lvalue : rvalue;
                        const bool classOperand = operand != nullptr && operand->getType()->isStructTy()
                            && !tv.TypeName.empty();
                        const bool forwarding = i < raw.forwardingReferenceParameters.size()
                            && raw.forwardingReferenceParameters[i] != 0;
                        if (!mentionsTypeParameter(raw, bare))
                            p.kind = !classOperand || namesClass(tv.TypeName, bare) ? 1 : 0;
                        else if (forwarding || declared.find("&&") != std::string::npos
                            || declared.find("volatile") != std::string::npos)
                            p.kind = 3;
                        else if (isTypeParameter(raw, bare))
                        {
                            p.kind = 2;
                            p.parameter = bare;
                            p.binding = declared.find('&') == std::string::npos ? 1
                                : declared.find("const") != std::string::npos ? 3 : 2;
                            // `U&` deduces `const C` from a const operand: clang's call.
                            if (p.binding == 2) p.kind = 3;
                        }
                        else if (bare.size() > 1 && bare.back() == '*'
                            && isTypeParameter(raw, bare.substr(0, bare.size() - 1)))
                        {
                            // `U*` takes the pointee's const into U; `const U*` matches a const pointee exactly.
                            const bool constParam = declared.find("const") != std::string::npos;
                            const bool constPointee = tv.Pointer
                                && (tv.PointeeConstBit() || compiler->CxxArgumentPointeeConst(templateArgs[i]));
                            if (!tv.Pointer || tv.PointerDepth < 1) p.kind = 0;
                            else if (tv.PointerDepth != 1 || declared.find('&') != std::string::npos
                                || declared.find("const") != declared.rfind("const")
                                || (constParam && declared.find('*') < declared.find("const"))
                                || (constParam && !constPointee))
                                p.kind = 3;
                            else
                            {
                                p.kind = 2;
                                p.parameter = bare.substr(0, bare.size() - 1);
                                p.binding = 1;
                                p.pointer = true;
                                p.pointeeConst = constPointee && !constParam;
                                p.constPointee = constPointee;
                            }
                        }
                        // A class template-id deduces nothing from a scalar; anything else is clang's.
                        else
                            p.kind = !classOperand && !tv.Pointer && !bare.empty() && bare.back() == '>' ? 0 : 3;
                        return p;
                    };
                    const size_t arity = templateArgs.size();
                    int relevant = 0;
                    bool beyondModel = false;
                    std::vector<Position> chosen;
                    for (const auto& raw : templates->second)
                    {
                        if (raw.kind != RawTemplate::Free || arity < raw.minArity
                            || (!raw.hasParameterPack && arity > raw.maxArity))
                            continue;
                        std::vector<Position> positions;
                        bool viable = true;
                        for (size_t i = 0; i < arity && i < raw.parameterTypes.size() && viable; ++i)
                        {
                            positions.push_back(classify(raw, i));
                            viable = positions.back().kind != 0;
                        }
                        if (!viable) continue;
                        ++relevant;
                        if (raw.hasParameterPack || raw.parameterTypes.size() < arity
                            || raw.templateParameterKinds.find('N') != std::string::npos
                            || std::any_of(positions.begin(), positions.end(),
                                [](const Position& p) { return p.kind == 3; }))
                        {
                            beyondModel = true;
                            continue;
                        }
                        // The explicit arguments are a PREFIX of the template parameters; clang deduces the rest.
                        std::vector<std::string> deducedArgs;
                        bool failed = false;
                        bool conflict = false;
                        size_t typeIndex = 0;
                        const std::string kinds = raw.templateParameterKinds.empty()
                            ? std::string(raw.typeParameterNames.size(), 'T') : raw.templateParameterKinds;
                        for (char kind : kinds)
                        {
                            if (kind != 'T' || typeIndex >= raw.typeParameterNames.size()) break;
                            const std::string& name = raw.typeParameterNames[typeIndex++];
                            std::string value;
                            bool found = false;
                            for (size_t i = 0; i < arity && !failed; ++i)
                            {
                                if (positions[i].kind != 2 || positions[i].parameter != name) continue;
                                std::string spelled;
                                if (!typeArgument(templateArgs[i], spelled)
                                    || (positions[i].pointer && (spelled.empty() || spelled.back() != '*')))
                                {
                                    failed = true;
                                    break;
                                }
                                if (positions[i].pointer) spelled.pop_back();
                                // `U` = void is not spelled as an explicit argument: clang ranks the call.
                                if (positions[i].pointer && spelled == "void")
                                {
                                    failed = true;
                                    break;
                                }
                                if (positions[i].pointeeConst) spelled = "const " + spelled;
                                conflict |= found && spelled != value;
                                value = spelled;
                                found = true;
                            }
                            if (failed || conflict || !found) break;
                            deducedArgs.push_back(std::move(value));
                        }
                        // Two operands deducing different types: clang deduces nothing either.
                        if (conflict && !failed)
                        {
                            --relevant;
                            continue;
                        }
                        if (failed || deducedArgs.empty())
                        {
                            beyondModel = true;
                            continue;
                        }
                        explicitTemplateArgs = std::move(deducedArgs);
                        chosen = std::move(positions);
                        offeredRaw = raw;
                        for (size_t i = 0; i < arity; ++i)
                        {
                            // The wrapper spells a const pointee as `const T*`, as the deduction saw it.
                            if (chosen[i].constPointee) templateArgs[i].TypeAndValue.SetPointeeConstBit(true);
                            llvm::Value* operand = i == 0 ? lvalue : rvalue;
                            const std::string& declared = raw.parameterTypes[i];
                            // The receiver's declared spelling: `const C&` makes the wrapper's operand const.
                            if (operand != nullptr && operand->getType()->isStructTy()
                                && declared.rfind("const ", 0) == 0 && declared.find('&') != std::string::npos)
                                templateArgs[i].TypeAndValue.SetCxxConstRef(true);
                        }
                    }
                    if (relevant == 0) return nullptr;
                    // A same-named template this model cannot deduce (or several to order) is never left out.
                    if (beyondModel || relevant > 1)
                    {
                        if (beyondModelOut != nullptr) *beyondModelOut = true;
                        return nullptr;
                    }
                    for (const Position& p : chosen) offeredBinding.push_back(p.kind == 2 ? p.binding : 0);
                }
                std::string registeredName;
                std::string templateError;
                /*
                 * ADL form: no namespace-scope candidate is registered (a hidden friend is not
                 * one), so C++ itself resolves `p0 OP p1`. A refusal stays silent - the caller
                 * goes on to CFlat's own fallbacks and diagnostics.
                 */
                if (adlInfix)
                {
                    adlClangRefusal.clear();
                    adlClangAmbiguous = false;
                    const bool requested = compiler->RequestCxxFreeFunction(sourceName, {}, templateArgs,
                                                          registeredName, templateError, op,
                                                          {}, {}, allowGlobalOperatorAdl)
                        && !registeredName.empty();
                    // COMMALV: the wrapper clang built for a comma argument evaluates the built-in comma:
                    // the caller lowers it natively, so nothing is emitted here.
                    if (requested && op == "," && cxxCommaBuiltinMarker_ != nullptr)
                        for (const std::string& key : { registeredName, sourceName })
                            if (auto sigs = compiler->cxxFunctionSignatures_.find(key);
                                sigs != compiler->cxxFunctionSignatures_.end())
                                for (const auto& sig : sigs->second)
                                    if (sig.linkageName == registeredName && sig.builtinComma)
                                        return cxxCommaBuiltinMarker_;
                    if (!requested)
                    {
                        if (ReportCxxConstPointerOperatorFailure(
                                compiler, ctx, sourceName, templateArgs, op,
                                {}, {}, lhsCxxPointeeConst, rhsCxxPointeeConst))
                            return nullptr;
                        // Nothing viable AT the infix expression: CFlat's own refusal of the smaller
                        // set says the same. Any other clang refusal (ambiguous, a body) is kept.
                        if (compiler->LastCxxRequestClangRejected() && !templateError.empty()
                            && (!compiler->LastCxxRequestNoViableAtRequest()
                                || (cxxCompoundStrictLookup && clangDecides)))
                        {
                            adlClangRefusal = templateError.starts_with("clang: ")
                                ? templateError : "clang: " + templateError;
                            adlClangAmbiguous = templateError.find("use of overloaded operator") != std::string::npos
                                && templateError.find("is ambiguous") != std::string::npos;
                        }
                        return nullptr;
                    }
                }
                else if (![&] {
                        // The offered wrapper is spelled against the one template it stands for.
                        struct OfferedScope {
                            LLVMBackend* backend;
                            ~OfferedScope() { backend->cxxOfferedTemplate_.reset(); }
                        } scope{ compiler };
                        compiler->cxxOfferedTemplate_ = offeredRaw;
                        return compiler->RequestCxxFunctionTemplate(sourceName, {}, explicitTemplateArgs,
                            templateArgs, {}, registeredName, templateError, offerCandidate ? std::string() : op);
                    }()
                    || registeredName.empty())
                {
                    if (offerCandidate) return nullptr;
                    if (!binaryExcludedLinkages.empty()) return nullptr;
                    if (llvm::Value* converted = tryBoolComparisonConversion()) return converted;
                    // A failed free-template request does not prove the class receiver is unbindable:
                    // member candidates remain in the complete compound-assignment lookup.
                    std::string rvalueSide;
                    for (size_t i = 0; i < templateArgs.size(); ++i)
                        if (templateArgs[i].IsRvalue && !templateArgs[i].TypeAndValue.Pointer)
                        {
                            rvalueSide = i == 0 ? "left" : "right";
                            break;
                        }
                    // Only the receiver side can still be rescued by a member; a right-operand refusal stands.
                    const bool deferClassCompoundRefusal =
                        cxxCompoundStrictLookup && isCxxRecordValue(lvalue) && rvalueSide != "right";
                    if (!deferClassCompoundRefusal
                        && templateError.find("cannot bind a pointer rvalue") != std::string::npos)
                        LogErrorContext(ctx, withWrittenOperatorRewrite(templateError));
                    else if (!deferClassCompoundRefusal && !rvalueSide.empty())
                    {
                        const size_t argumentIndex = rvalueSide == "left" ? 0 : 1;
                        std::string classOperandType;
                        for (size_t i = 0; i < templateArgs.size(); ++i)
                            if (i != argumentIndex
                                && compiler->IsCxxRecord(templateArgs[i].TypeAndValue.TypeName))
                            {
                                classOperandType = templateArgs[i].TypeAndValue.TypeName;
                                break;
                            }
                        std::string parameterName = cxxTemplatePointerReferenceName(
                            sourceName, argumentIndex, templateArgs.size(), classOperandType, opName);
                        if (parameterName.empty())
                            parameterName = cxxMemberPointerReferenceName(
                                classOperandType, opName, argumentIndex);
                        const auto& argument = templateArgs[argumentIndex];
                        if (!parameterName.empty() && argument.IsRvalue
                            && (argument.TypeAndValue.Pointer
                                || (argument.BaseType != nullptr && argument.BaseType->isPointerTy())))
                            LogErrorContext(ctx, withWrittenOperatorRewrite(std::format(
                                "the parameter '{}' is a non-const reference to a pointer and "
                                "cannot bind a pointer rvalue (it is a non-const lvalue reference and cannot bind an rvalue; "
                                "C++ '{}' cannot bind its {} operand because the CFlat expression is an rvalue and the "
                                "parameter is a non-const reference); "
                                "pass an lvalue", parameterName, opName, rvalueSide)));
                        else
                            LogErrorContext(ctx, withWrittenOperatorRewrite(std::format(
                                "C++ '{}' cannot bind its {} operand because the CFlat expression is an rvalue and the parameter is a non-const reference.",
                                opName, rvalueSide)));
                    }
                    // A scalar temporary refused by the template's non-const `U&` parameter.
                    else if (!deferClassCompoundRefusal
                        && templateError.find("is a non-const lvalue reference and cannot bind")
                            != std::string::npos)
                        LogErrorContext(ctx, withWrittenOperatorRewrite(templateError));
                    return nullptr;
                }
                if (offerCandidate)
                {
                    auto wrapper = compiler->functionTable.find(registeredName);
                    if (wrapper == compiler->functionTable.end()) return nullptr;
                    const auto selected = std::find_if(wrapper->second.begin(), wrapper->second.end(),
                        [&](const LLVMBackend::FunctionSymbol& symbol) {
                            return symbol.External && symbol.UniqueName == registeredName;
                        });
                    if (selected == wrapper->second.end()) return nullptr;
                    LLVMBackend::FunctionSymbol candidate = *selected;
                    candidate.SourceName = sourceName;
                    candidate.IsCxx = true;
                    candidate.IsMethod = false;
                    candidate.IsCxxTemplateSpecialization = true;
                    const std::string lookupName = sourceName.find('.') == std::string::npos
                        ? "__cxx_free." + sourceName : sourceName;
                    auto& candidates = compiler->functionTable[lookupName];
                    if (std::none_of(candidates.begin(), candidates.end(),
                        [&](const LLVMBackend::FunctionSymbol& existing) {
                            return existing.UniqueName == registeredName;
                        }))
                        candidates.push_back(std::move(candidate));
                    compiler->RecordLastFunctionSymbol(lookupName);
                    compiler->cxxOfferedTemplateBinding_[registeredName] = offeredBinding;
                    if (offeredLinkage != nullptr) *offeredLinkage = registeredName;
                    return nullptr;
                }
                if ((op == "<<" || op == ">>") && !compiler->SwitchCxxOperatorDirectByValueCall(
                        sourceName, templateArgs, registeredName, templateError))
                {
                    LogErrorContext(ctx, templateError);
                    return nullptr;
                }
                FlushCallPostfix();
                llvm::Value* result = CallOperatorWithoutExcluded(
                    compiler->functionTable, compiler, binaryExcludedTable.empty() ? registeredName : binaryExcludedTable,
                    registeredName, templateArgs, binaryExcludedLinkages);
                if (result != nullptr) TrackOwnedStringOperatorResult(compiler, result);
                return result;
            };

            /*
             * No class operand: an imported C++ enum can name a free operator on scalar operands.
             * Bind by the RESOLVED enum identity (an empty class name is a wildcard to the class
             * binders below), and ask clang - which ranks the built-in candidate too - only when
             * the enum's associated namespace or the global one declares an operator naming that
             * enum. Other operands may be arithmetic values. Constant folds stay native.
             */
            if (leftInfo.second.empty() && rightInfo.second.empty())
            {
                auto supportedEnumOperatorOperand = [](llvm::Value* value) {
                    if (value == nullptr) return false;
                    auto* type = value->getType();
                    return type->isIntegerTy() || type->isFloatingPointTy() || type->isPointerTy();
                };
                if (adlOnly || (cxxOperatorRewriteDepth_ > 0 && op != "==" && op != "<=>")
                    || cxxAdlSuppressDepth_ > 0
                    || nativeConstantFoldDepth_ > 0 || lvalue == nullptr || rvalue == nullptr
                    || !supportedEnumOperatorOperand(lvalue)
                    || !supportedEnumOperatorOperand(rvalue))
                    return nullptr;
                static const std::set<std::string> enumOperators = {
                    "+", "-", "*", "/", "%", "<<", ">>", "&", "|", "^", "<=>", "==", "!=", "<", "<=",
                    ">", ">=", "+=", "-=", "*=", "/=", "%=", "<<=", ">>=", "&=", "|=", "^=", ","
                };
                if (enumOperators.count(op) == 0) return nullptr;
                auto cxxEnumKey = [&](const std::string& name, int pointerDepth,
                                      llvm::Value* value) {
                    return CxxImportedEnumKey(compiler, name, pointerDepth, value);
                };
                const std::string leftEnum = cxxEnumKey(lhsTypeName, lhsPointerDepth, lvalue);
                const std::string rightEnum = cxxEnumKey(rhsTypeName, rhsPointerDepth, rvalue);
                if (leftEnum.empty() && rightEnum.empty()) return nullptr;
                auto enumNamespace = [](const std::string& key) {
                    const size_t dot = key.rfind('.');
                    return dot == std::string::npos ? std::string() : key.substr(0, dot);
                };
                std::vector<std::string> enumNamespaces;
                for (const std::string& key : { leftEnum, rightEnum })
                    if (!key.empty()
                        && std::find(enumNamespaces.begin(), enumNamespaces.end(),
                                     enumNamespace(key)) == enumNamespaces.end())
                        enumNamespaces.push_back(enumNamespace(key));
                if (std::find(enumNamespaces.begin(), enumNamespaces.end(), std::string())
                    == enumNamespaces.end())
                    enumNamespaces.push_back(std::string());
                auto namesOperandEnum = [&](const LLVMBackend::FunctionSymbol& candidate) {
                    if (!isFreeCxxCandidate(candidate) || candidate.Parameters.size() != 2)
                        return false;
                    for (size_t side = 0; side < 2; ++side)
                    {
                        const std::string& key = side == 0 ? leftEnum : rightEnum;
                        if (!key.empty()
                            && compiler->ResolveEnumTypeName(
                                candidate.Parameters[side].TypeName) == key)
                            return true;
                    }
                    return false;
                };
                auto pointerOperandCouldBind = [&](const LLVMBackend::FunctionSymbol& candidate) {
                    if (candidate.Parameters.size() != 2) return false;
                    for (size_t enumSide = 0; enumSide < 2; ++enumSide)
                    {
                        const std::string& key = enumSide == 0 ? leftEnum : rightEnum;
                        if (key.empty() || compiler->ResolveEnumTypeName(
                                candidate.Parameters[enumSide].TypeName) != key)
                            continue;
                        const size_t pointerSide = 1 - enumSide;
                        llvm::Value* pointerValue = pointerSide == 0 ? lvalue : rvalue;
                        if (pointerValue == nullptr || !pointerValue->getType()->isPointerTy())
                            return true;
                        const auto& parameter = candidate.Parameters[pointerSide];
                        const bool isNullptr = pointerSide == 0 ? lhsCxxNullptrT : rhsCxxNullptrT;
                        const std::string& sourceName = pointerSide == 0
                            ? lhsTypeName : rhsTypeName;
                        const int pointerDepth = pointerSide == 0
                            ? lhsPointerDepth : rhsPointerDepth;
                        if (!parameter.Pointer)
                        {
                            const std::string targetName = compiler->ResolveTypeAlias(parameter.TypeName);
                            if (targetName == "bool") return true;
                            if (targetName == "std.nullptr_t") return isNullptr;
                            if (compiler->IsCxxRecord(targetName)) return true;
                            return false;
                        }
                        if (isNullptr) return true;
                        if (pointerDepth <= 0 || sourceName.empty()) return true;
                        if (parameter.ValuePointerDepth() != pointerDepth) return false;
                        const bool sourceConst = pointerSide == 0
                            ? lhsCxxPointeeConst : rhsCxxPointeeConst;
                        if (sourceConst && !parameter.PointeeConstBit()) return false;
                        const std::string sourceType = compiler->ResolveTypeAlias(sourceName);
                        const std::string targetType = compiler->ResolveTypeAlias(parameter.TypeName);
                        if (sourceType == targetType) return true;
                        if (targetType == "void" && pointerDepth == 1) return true;
                        return compiler->IsCxxRecord(sourceType) && compiler->IsCxxRecord(targetType)
                            && compiler->IsCxxBaseOf(targetType, sourceType);
                    }
                    return true;
                };
                bool found = false;
                for (const std::string& ns : enumNamespaces)
                {
                    const std::string sourceName = ns.empty() ? opName : ns + "." + opName;
                    compiler->TryBindCxxFunction(sourceName);
                    auto fit = compiler->functionTable.find(
                        ns.empty() ? "__cxx_free." + opName : sourceName);
                    if (fit == compiler->functionTable.end()) continue;
                    if (std::any_of(fit->second.begin(), fit->second.end(),
                                    [&](const auto& candidate) {
                                        return candidate.SourceName == sourceName
                                            && namesOperandEnum(candidate)
                                            && pointerOperandCouldBind(candidate);
                                    }))
                    {
                        found = true;
                        break;
                    }
                }
                if (!found) return nullptr;
                // Unqualified `p0 OP p1` from the first enum's namespace: clang's own lookup.
                const std::string& requestNamespace = enumNamespaces.front();
                llvm::Value* enumResult = callOperatorTemplate((requestNamespace.empty()
                    ? std::string("__cxx_free") : requestNamespace) + "." + opName, true);
                if (enumResult != nullptr)
                {
                    RecordFileScopeIntegerCppOperatorSelection();
                    return enumResult;
                }
                if (!adlClangRefusal.empty() && !enumCompoundOperator.empty())
                    LogErrorContext(enumCompoundRefusalCtx != nullptr ? enumCompoundRefusalCtx : ctx,
                        std::format("in compound assignment '{}': {}", enumCompoundOperator,
                            adlClangRefusal));
                else if (!adlClangRefusal.empty())
                    logAdlClangRefusal(ctx);
                return nullptr;
            }

            /*
             * Argument-dependent lookup the way C++ does it: with a C++ class operand, `p0 OP p1`
             * is resolved by clang over the associated namespaces AND the hidden friends defined
             * in the classes (found by ADL only, so nothing is registered for them here).
             */
            if (adlOnly)
            {
                static const std::set<std::string> adlOperators = {
                    "+", "-", "*", "/", "%", "<<", ">>", "&", "|", "^", "==", "!=", "<", "<=",
                    ">", ">=", "&&", "||", "+=", "-=", "*=", "/=", "%=", "<<=", ">>=", "&=", "|=", "^=", ","
                };
                if (adlOperators.count(op) == 0 || cxxOperatorRewriteDepth_ > 0
                    || cxxAdlSuppressDepth_ > 0)
                    return nullptr;
                auto cxxClass = [&](const std::string& name) {
                    return !name.empty() && (compiler->IsCxxRecord(name)
                                             || compiler->generatedCxxRecords_.count(name) != 0);
                };
                const bool leftClass = cxxClass(leftInfo.second);
                const bool rightClass = cxxClass(rightInfo.second);
                if (!leftClass && !rightClass) return nullptr;
                // Nothing to find beyond what master's lookup already tried: no clang request.
                // No `operator,` is ever bound (COMMALV), so clang always decides a comma.
                auto mayHide = [&](const std::string& name) {
                    return cxxClass(name) && (op == "," || compiler->CxxClassMayHaveUnregisteredOperators(name));
                };
                auto enumOperand = [&](const std::string& name) {
                    return !name.empty() && (compiler->IsScopedEnumTypeName(name)
                        || !compiler->ResolveEnumTypeName(name).empty());
                };
                if (!clangDecides && !mayHide(leftInfo.second) && !mayHide(rightInfo.second)
                    && !enumOperand(lhsTypeName) && !enumOperand(rhsTypeName))
                    return nullptr;
                const std::string& owner = leftClass ? leftInfo.second : rightInfo.second;
                const std::string base = owner.substr(0, owner.find('$'));
                const size_t dot = base.rfind('.');
                adlClangAmbiguous = false;
                llvm::Value* adlResult = callOperatorTemplate((dot == std::string::npos
                    ? std::string("__cxx_free") : base.substr(0, dot)) + "." + opName, true);
                // Clang's ambiguity is the answer: refuse here, never fall back to a registered overload.
                if (adlResult == nullptr && adlClangAmbiguous && ctx != nullptr)
                {
                    cxxAdlAmbiguousCtx_ = ctx;
                    if (memberFreeRanking)
                        LogErrorContext(ctx, std::format(
                            "ambiguous C++ binary operator '{}': a member and a free overload are both viable and rank equally",
                            opName));
                    else
                        logAdlClangRefusal(ctx);
                }
                return adlResult;
            }

            for (const std::string& ns : namespaces)
            {
                const std::string sourceName = ns.empty() ? opName : ns + "." + opName;
                compiler->TryBindCxxFunction(sourceName);
                const std::string lookupName = ns.empty()
                    ? "__cxx_free." + opName : sourceName;

                auto isReferenceParam = [&](const LLVMBackend::FunctionSymbol& candidate,
                                            size_t index) {
                    auto rawIt = compiler->cxxFunctionSignatures_.find(candidate.SourceName);
                    if (rawIt == compiler->cxxFunctionSignatures_.end()) return false;
                    for (const auto& raw : rawIt->second)
                        if (raw.linkageName == candidate.UniqueName
                            && index < raw.paramSpellings.size())
                            return raw.paramSpellings[index].find('&') != std::string::npos;
                    return false;
                };
                auto isMutableReferenceParam = [&](const LLVMBackend::FunctionSymbol& candidate,
                                                   size_t index) {
                    if (!candidate.IsCxx) return false;
                    auto rawIt = compiler->cxxFunctionSignatures_.find(candidate.SourceName);
                    if (rawIt != compiler->cxxFunctionSignatures_.end())
                        for (const auto& raw : rawIt->second)
                            if (raw.linkageName == candidate.UniqueName
                                && index < raw.paramSpellings.size())
                            {
                                const auto& spelling = raw.paramSpellings[index];
                                return spelling.find('&') != std::string::npos
                                    && spelling.find("&&") == std::string::npos
                                    && spelling.find("const") == std::string::npos;
                            }
                    return candidate.Parameters[index].IsAlias
                        && !candidate.Parameters[index].CxxConstRef()
                        && !candidate.Parameters[index].IsRvalueRef
                        && !candidate.Parameters[index].IsCxxRefToPointer;
                };

                // An exact class-operand candidate always ranks above a user conversion, so the
                // conversion probes (one wrapper each) run only when no exact candidate exists.
                bool allowClassConversion = true;
                if (auto fit = compiler->functionTable.find(lookupName);
                    fit != compiler->functionTable.end())
                    for (const auto& candidate : fit->second)
                        if (!isMemberCandidate(candidate) && candidate.Parameters.size() >= 2
                            && candidate.SourceName == sourceName
                            && (leftInfo.second.empty()
                                || candidate.Parameters[0].TypeName == leftInfo.second)
                            && (rightInfo.second.empty()
                                || candidate.Parameters[1].TypeName == rightInfo.second))
                        {
                            allowClassConversion = false;
                            break;
                        }
                auto implicitClassOperandBinds = [&](const LLVMBackend::FunctionSymbol& candidate,
                                                      size_t index,
                                                      const std::string& sourceType,
                                                      llvm::Value* value,
                                                      llvm::Value* storage,
                                                      bool isRvalue) {
                    if (sourceType.empty() || index >= candidate.Parameters.size()
                        || candidate.Parameters[index].TypeName == sourceType)
                        return true;
                    if (!allowClassConversion) return false;
                    const auto& param = candidate.Parameters[index];
                    if (!candidate.IsCxx || !compiler->IsCxxRecord(sourceType)
                        || !compiler->IsCxxRecord(param.TypeName)
                        || (param.Pointer && !param.IsAlias && !param.IsRvalueRef)
                        || param.ElemPointer || param.IsCxxRefToPointer)
                        return false;

                    LLVMBackend::NamedVariable argument;
                    argument.Primary = value;
                    argument.Storage = storage;
                    argument.BaseType = value != nullptr ? value->getType() : nullptr;
                    argument.TypeAndValue.TypeName = sourceType;
                    argument.IsRvalue = isRvalue;
                    if (operands.size() == 2)
                        argument.CxxLvalueKind = CxxArgumentLvalueKind(operands[index]);
                    if (storage != nullptr)
                        argument.TypeAndValue.SetCxxConstRef(compiler->IsCxxConstReferent(storage));

                    // An rvalue reference is not IsAlias (CInterop 4176): a derived prvalue binds its base
                    // `Base&&` by the same derived-to-base test as a `const Base&`.
                    auto baseTarget = param;
                    if (param.IsRvalueRef && param.Pointer && !param.ElemPointer && isRvalue)
                        baseTarget.IsAlias = true;
                    if (compiler->IsCxxDerivedToBaseValue(argument.TypeAndValue, baseTarget, &argument))
                        return true;
                    // Cheap record scan first: each CanImplicitlyConstructCxxClass probe is a wrapper.
                    // HOLDREF: an lvalue-ref-qualified `operator T&() &` binds a const T& parameter too.
                    if (!compiler->HasImplicitClassConversionOperator(sourceType, false, true)
                        && !compiler->HasCxxImplicitConvertingCtor(param.TypeName))
                        return false;
                    if (compiler->CanImplicitlyConstructCxxClass(argument, param))
                        return true;
                    if (param.IsAlias || param.IsRvalueRef)
                        return false;

                    // A by-value parameter accepts the same implicit class conversion routes as
                    // a const reference; the selected call still materializes its value argument.
                    LLVMBackend::TypeAndValue referenceParam = param;
                    referenceParam.Pointer = true;
                    referenceParam.IsAlias = true;
                    referenceParam.IsRvalueRef = false;
                    referenceParam.IsCxxRefToPointer = false;
                    referenceParam.SetCxxConstRef(true);
                    return compiler->CanImplicitlyConstructCxxClass(argument, referenceParam);
                };
                auto hasBuiltinScalarConversion = [&](const std::string& sourceType,
                                                       bool contextualBool) {
                    if (sourceType.empty() || !compiler->IsCxxRecord(sourceType)) return false;
                    std::function<bool(const std::string&, std::set<std::string>, int)> hasInClass;
                    hasInClass = [&](const std::string& typeName,
                                     std::set<std::string> hiddenConversions,
                                     int depth) {
                        if (depth > 32 || typeName.empty()
                            || !compiler->IsCxxRecord(typeName)) return false;
                        compiler->EnsureCxxConversionOperatorsProjected(typeName);
                        const auto* info = compiler->GetCxxClassInfo(typeName);
                        if (info == nullptr) return false;
                        for (const auto& method : info->directMethods)
                        {
                            if (!method.raw.isConversion) continue;
                            const bool hidden = !method.raw.name.empty()
                                && hiddenConversions.count(method.raw.name) != 0;
                            if (!method.raw.name.empty())
                                hiddenConversions.insert(method.raw.name);
                            // A deleted conversion still ranks (clang); its use is refused after selection.
                            const bool explicitContextBool = contextualBool
                                && compiler->ResolveTypeAlias(method.ret.TypeName) == "bool";
                            if (!hidden && method.spellable
                                && (!method.raw.isExplicit || explicitContextBool)
                                && method.raw.bindRefusal.empty()
                                && method.ret.IsPrimitive() && !method.ret.Pointer)
                                return true;
                        }
                        for (const auto& base : info->bases)
                        {
                            std::string baseType = compiler->ResolveCxxBaseIdentity(base);
                            if (baseType.empty()) baseType = base.name;
                            if (hasInClass(baseType, hiddenConversions, depth + 1)) return true;
                        }
                        return false;
                    };
                    return hasInClass(sourceType, {}, 0);
                };
                auto scalarToClassCtorCandidate = [&](const LLVMBackend::TypeAndValue& param,
                                                      llvm::Value* value,
                                                      const std::string& sourceType,
                                                      const std::string& peerType) {
                    if (!sourceType.empty() || value == nullptr
                        || peerType.empty() || !compiler->IsCxxRecord(peerType)
                        || (!value->getType()->isIntegerTy()
                            && !value->getType()->isFloatingPointTy())
                        || !compiler->IsCxxRecord(param.TypeName)
                        || param.ElemPointer || param.IsCxxRefToPointer
                        || (param.Pointer && !param.IsAlias && !param.IsRvalueRef))
                        return false;
                    return compiler->HasCxxImplicitConvertingCtor(param.TypeName, true);
                };

                bool candidateFound = false;
                bool hasClassConversionCandidate = false;
                bool hasScalarToClassCtorCandidate = false;
                bool rightTypedPointer = false;
                bool leftReference = false;
                bool rightReference = false;
                bool leftByValueSame = false;
                bool rightByValueSame = false;
                bool leftMutableReference = false;
                bool rightMutableReference = false;
                bool leftPointerReference = false;
                bool rightPointerReference = false;
                std::string leftPointerReferenceName;
                std::string rightPointerReferenceName;
                // Refuse an rvalue only when NO viable candidate takes that operand otherwise.
                bool leftBindsRvalue = false;
                bool rightBindsRvalue = false;
                // A prvalue operand is a sink only when EVERY viable candidate takes it by value or
                // &&; a mixed set (one `const T&`) keeps the temp path. A written `move` needs any.
                bool leftXvalue = !lhsExplicitMove;
                bool rightXvalue = !rhsExplicitMove;
                std::set<std::string> leftMutableReferenceLinkages;
                std::set<std::string> rightMutableReferenceLinkages;
                // The bare `nullptr` literal operand (a typed null records a pointer depth).
                auto nullOperand = [](llvm::Value* value, int pointerDepth) {
                    return pointerDepth < 1 && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(value);
                };
                auto nullArgument = [&]() {
                    LLVMBackend::NamedVariable arg;
                    arg.Primary = llvm::ConstantPointerNull::get(
                        llvm::PointerType::getUnqual(*compiler->context));
                    arg.BaseType = arg.Primary->getType();
                    arg.TypeAndValue.IsCxxNullptrT = true;
                    return arg;
                };
                if (auto fit = compiler->functionTable.find(lookupName);
                    fit != compiler->functionTable.end())
                {
                    for (const auto& candidate : fit->second)
                    {
                        if (isMemberCandidate(candidate) || candidate.Parameters.size() < 2
                            || candidate.SourceName != sourceName) continue;
                        // A class-first equality candidate is a C++20 reversed candidate when
                        // the written left operand is scalar; let reversedCandidate assemble it.
                        if ((op == "==" || op == "<=>") && leftInfo.second.empty()
                            && lvalue != nullptr
                            && (lvalue->getType()->isIntegerTy()
                                || lvalue->getType()->isFloatingPointTy())
                            && compiler->IsCxxRecord(candidate.Parameters[0].TypeName))
                            continue;
                        if (!implicitClassOperandBinds(candidate, 0, leftInfo.second, lvalue,
                                                       freeLhsStorage, lhsIsRvalue))
                            continue;
                        if (!implicitClassOperandBinds(candidate, 1, rightInfo.second, rvalue,
                                                       freeRhsStorage, rhsIsRvalue))
                            continue;
                        const bool leftScalarToClassCtor = scalarToClassCtorCandidate(
                            candidate.Parameters[0], lvalue, leftInfo.second, rightInfo.second);
                        const bool rightScalarToClassCtor = scalarToClassCtorCandidate(
                            candidate.Parameters[1], rvalue, rightInfo.second, leftInfo.second);
                        hasScalarToClassCtorCandidate = hasScalarToClassCtorCandidate
                            || leftScalarToClassCtor || rightScalarToClassCtor;
                        hasClassConversionCandidate = hasClassConversionCandidate
                            || (!leftInfo.second.empty()
                                && candidate.Parameters[0].TypeName != leftInfo.second)
                            || (!rightInfo.second.empty()
                                && candidate.Parameters[1].TypeName != rightInfo.second)
                            || leftScalarToClassCtor || rightScalarToClassCtor;
                        // A `nullptr` operand cannot bind this candidate's class reference:
                        // leave it to the function template set (the nullptr_t overload).
                        if ((nullOperand(lvalue, lhsPointerDepth)
                             && compiler->CxxNullCannotBindClassReference(
                                 candidate, candidate.Parameters[0], nullArgument()))
                            || (nullOperand(rvalue, rhsPointerDepth)
                                && compiler->CxxNullCannotBindClassReference(
                                    candidate, candidate.Parameters[1], nullArgument())))
                            continue;
                        candidateFound = true;
                        rightXvalue = rhsExplicitMove ? rightXvalue || rhsXvalueSink(candidate.Parameters[1])
                                                      : rightXvalue && rhsXvalueSink(candidate.Parameters[1]);
                        leftXvalue = lhsExplicitMove ? leftXvalue || lhsXvalueSink(candidate.Parameters[0])
                                                     : leftXvalue && lhsXvalueSink(candidate.Parameters[0]);
                        rightTypedPointer = rightTypedPointer || isTypedPointerParam(candidate, 1);
                        // Both operands reach this path as struct VALUES, so a parameter of pointer
                        // shape - `const T&` or `T&` - is passed as the address of that value. The
                        // raw spelling is the first source; the mapped shape is the fallback for a
                        // signature whose spelling was not recorded.
                        // A CFlat operator takes the operand as a CFlat call takes the argument: the
                        // value goes to the call lowering, which binds `alias` / `T*` parameters.
                        if (!leftInfo.second.empty() && candidate.IsCxx)
                            leftReference = leftReference || isReferenceParam(candidate, 0)
                                         || candidate.Parameters[0].Pointer;
                        if (!rightInfo.second.empty() && candidate.IsCxx)
                            rightReference = rightReference || isReferenceParam(candidate, 1)
                                         || candidate.Parameters[1].Pointer;
                        // A by-value parameter of the operand's own class beside a reference one: the
                        // operand stays a value, so both candidates rank it (clang: the pair ties).
                        if (!leftInfo.second.empty() && !isReferenceParam(candidate, 0)
                            && !candidate.Parameters[0].Pointer
                            && candidate.Parameters[0].TypeName == leftInfo.second)
                            leftByValueSame = true;
                        if (!rightInfo.second.empty() && !isReferenceParam(candidate, 1)
                            && !candidate.Parameters[1].Pointer
                            && candidate.Parameters[1].TypeName == rightInfo.second)
                            rightByValueSame = true;
                        if (isMutableReferenceParam(candidate, 0))
                        {
                            leftMutableReference = true;
                            leftMutableReferenceLinkages.insert(candidate.UniqueName);
                            if (candidate.Parameters[0].IsCxxRefToPointer
                                || (candidate.Parameters[0].Pointer && candidate.Parameters[0].IsAlias))
                            {
                                leftPointerReference = true;
                                leftPointerReferenceName = candidate.Parameters[0].VariableName;
                            }
                        }
                        else
                            leftBindsRvalue = true;
                        if (isMutableReferenceParam(candidate, 1))
                        {
                            rightMutableReference = true;
                            rightMutableReferenceLinkages.insert(candidate.UniqueName);
                            if (candidate.Parameters[1].IsCxxRefToPointer
                                || (candidate.Parameters[1].Pointer && candidate.Parameters[1].IsAlias))
                            {
                                rightPointerReference = true;
                                rightPointerReferenceName = candidate.Parameters[1].VariableName;
                            }
                        }
                        else
                            rightBindsRvalue = true;
                    }
                }
                auto hasContextualBoolConversion = [&](llvm::Value* value,
                                                       const std::string& sourceType) {
                    if (value == nullptr || sourceType.empty()
                        || !compiler->IsCxxRecord(sourceType))
                        return false;
                    EnsureOperatorBoolForValue(value);
                    return compiler->HasOperatorBoolForType(value->getType());
                };
                auto isBuiltinBoolOperand = [](llvm::Value* value) {
                    return value != nullptr && (value->getType()->isIntegerTy()
                        || value->getType()->isFloatingPointTy() || value->getType()->isPointerTy());
                };
                const bool hasLogicalBuiltinCandidate = (op == "&&" || op == "||")
                    && ((hasContextualBoolConversion(lvalue, lhsTypeName)
                         && (isBuiltinBoolOperand(rvalue)
                             || hasContextualBoolConversion(rvalue, rhsTypeName)))
                        || (hasContextualBoolConversion(rvalue, rhsTypeName)
                            && isBuiltinBoolOperand(lvalue)));
                // Clang ranks the user operator against the built-in (contextual bool) itself, so
                // its answer is final: a user pick, the built-in (nullptr), or ambiguity.
                if (hasLogicalBuiltinCandidate && candidateFound)
                {
                    adlClangRefusal.clear();
                    adlClangAmbiguous = false;
                    // A global operator reached only via an int -> class ctor needs the ADL request.
                    if (llvm::Value* decided = callOperatorTemplate(
                            sourceName, true, false, nullptr, nullptr, false,
                            ns.empty() && hasScalarToClassCtorCandidate))
                        return decided;
                    if (ctx != nullptr && !adlClangRefusal.empty())
                    {
                        if (adlClangAmbiguous) cxxAdlAmbiguousCtx_ = ctx;
                        logAdlClangRefusal(ctx);
                    }
                    return nullptr;
                }
                if (candidateFound && (hasClassConversionCandidate || hasLogicalBuiltinCandidate))
                {
                    const bool contextualBool = op == "&&" || op == "||";
                    const bool leftScalarConversion =
                        hasBuiltinScalarConversion(leftInfo.second, contextualBool);
                    const bool rightScalarConversion =
                        hasBuiltinScalarConversion(rightInfo.second, contextualBool);
                    const bool hasBuiltinOperandPair =
                        (leftScalarConversion
                            && ((rvalue != nullptr && (rvalue->getType()->isIntegerTy()
                                                      || rvalue->getType()->isFloatingPointTy()))
                                || rightScalarConversion))
                        || (rightScalarConversion && lvalue != nullptr
                            && (lvalue->getType()->isIntegerTy()
                                || lvalue->getType()->isFloatingPointTy()))
                        || hasLogicalBuiltinCandidate;
                    if (hasBuiltinOperandPair)
                    {
                        if (llvm::Value* ranked = callOperatorTemplate(
                                sourceName, true, false, nullptr, nullptr, false,
                                ns.empty() && hasScalarToClassCtorCandidate))
                            return ranked;
                        if (adlClangAmbiguous && ctx != nullptr)
                        {
                            cxxAdlAmbiguousCtx_ = ctx;
                            logAdlClangRefusal(ctx);
                        }
                    }
                }
                // No ordinary free operator binds: the namespace may still declare the operator
                // as a function TEMPLATE over the operand's class template.
                if (!candidateFound)
                {
                    if (llvm::Value* templated = callOperatorTemplate(sourceName)) return templated;
                    continue;
                }

                // lvalueOperand: a named (non-prvalue) operand. Its storage is null only when it was moved
                // from, and a bitwise temp would drop the C++ fields' ctor/dtor; leave it storage-less so
                // CreateOverloadedFunctionCall refuses it as it does the global spelling.
                auto makeArgument = [&](llvm::Value* value, llvm::Value* storage,
                                        llvm::StructType* structType, const std::string& typeName,
                                        bool reference, int pointerDepth, bool cxxNullptrT,
                                        bool byValueSame, bool lvalueOperand) {
                    LLVMBackend::NamedVariable result;
                    result.Primary = value;
                    result.Storage = storage;
                    result.BaseType = value != nullptr ? value->getType() : nullptr;
                    result.TypeAndValue.TypeName = typeName;
                    // A typed null (`(int*)nullptr`) records a pointer depth and stays a pointer.
                    const bool nullPointer = pointerDepth < 1
                        && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(value);
                    const bool nullType = cxxNullptrT || nullPointer;
                    const bool preserveClassValue = (hasClassConversionCandidate || byValueSame)
                        && structType != nullptr && pointerDepth == 0 && !nullType
                        && !typeName.empty() && compiler->IsCxxRecord(typeName);
                    result.TypeAndValue.Pointer = !nullType && reference && !preserveClassValue;
                    // Preserve nullptr through free-operator assembly so C++ ranking can select
                    // nullptr_t over a direct class-reference binding.
                    result.TypeAndValue.IsCxxNullptrT = nullType;
                    if (nullType) result.TypeAndValue.TypeName.clear();
                    // A SCALAR operand (`5 == ops`, `sink << ops`) reaches here with no type
                    // name, and overload resolution cannot score an unnamed argument against a
                    // candidate parameter. Name it from its machine type.
                    if (!nullType && typeName.empty() && value != nullptr)
                        result.TypeAndValue.TypeName = ScalarTypeNameForValue(value->getType());
                    if (reference && !nullType && !preserveClassValue)
                    {
                        // The argument IS the address for a reference parameter: the operand's
                        // own storage when it has any, otherwise a materialized temporary.
                        if (storage != nullptr)
                            result.Primary = storage;
                        else if (structType != nullptr)
                        {
                            auto* temp = compiler->CreateAlloca(structType);
                            compiler->CreateAssignment(value, temp);
                            result.Primary = temp;
                            result.Storage = temp;
                        }
                        result.BaseType = structType;
                        result.IsCxxOperatorObjectAddress = structType != nullptr;
                    }
                    else if (structType != nullptr && storage == nullptr
                        && !(lvalueOperand && !compiler->IsForeignNontrivialCxxClass(typeName)
                             && compiler->HasForeignNontrivialCxxField(typeName)
                             && compiler->HasTypeAnnotation(typeName, "unique")))
                    {
                        // A C++ class prvalue still needs storage for a by-value copy or move.
                        auto* temp = compiler->CreateAlloca(structType);
                        compiler->CreateAssignment(value, temp);
                        result.Storage = temp;
                    }
                    return result;
                };

                if (leftMutableReference && !leftBindsRvalue && freeLhsStorage == nullptr)
                {
                    if (leftPointerReference)
                        LogErrorContext(ctx, std::format("the parameter '{}' is a non-const reference to a pointer and "
                            "cannot bind a pointer rvalue (C++ '{}' cannot bind its left operand because the "
                            "CFlat expression is an rvalue and the parameter is a non-const reference); "
                            "pass an lvalue",
                            leftPointerReferenceName.empty() ? "argument" : leftPointerReferenceName, opName));
                    else
                        LogErrorContext(ctx, std::format(
                            "C++ '{}' cannot bind its left operand because the CFlat expression is an rvalue and the parameter is a non-const reference.",
                            opName));
                }
                if (rightMutableReference && !rightBindsRvalue
                    && (freeRhsStorage == nullptr || rightXvalue))
                {
                    if (rightPointerReference)
                        LogErrorContext(ctx, std::format("the parameter '{}' is a non-const reference to a pointer and "
                            "cannot bind a pointer rvalue (C++ '{}' cannot bind its right operand because the "
                            "CFlat expression is an rvalue and the parameter is a non-const reference); "
                            "pass an lvalue",
                            rightPointerReferenceName.empty() ? "argument" : rightPointerReferenceName, opName));
                    else
                        LogErrorContext(ctx, std::format(
                            "C++ '{}' cannot bind its right operand because the CFlat expression is an rvalue and the parameter is a non-const reference.",
                            opName));
                }

                auto leftArg = makeArgument(lvalue, leftXvalue ? lhsStorage : freeLhsStorage,
                                             leftInfo.first, leftInfo.second, leftReference,
                                             lhsPointerDepth, lhsCxxNullptrT, leftByValueSame,
                                             !lhsIsRvalue);
                auto rightArg = makeArgument(rvalue, rightXvalue ? rhsStorage : freeRhsStorage,
                                              rightInfo.first, rightInfo.second, rightReference,
                                              rhsPointerDepth, rhsCxxNullptrT, rightByValueSame,
                                              !rhsIsRvalue);
                markOperand(leftArg, lhsData);
                markOperand(rightArg, rhsData);
                setLiteralIdentity(leftArg, 0);
                setLiteralIdentity(rightArg, 1);
                // The floating operand rule (C++ binary operator scalar parameters) applies to both sides.
                leftArg.CxxOperatorFloatToInteger = true;
                rightArg.CxxOperatorFloatToInteger = true;
                // A const prvalue / xvalue keeps its cv in ConstMask bit 0: the object of a value
                // shape, the referent of the address a reference parameter receives.
                auto keepObjectConst = [](LLVMBackend::NamedVariable& arg, int objectCv) {
                    if ((objectCv & 1) != 0) arg.TypeAndValue.SetPointeeConstBit(true);
                };
                keepObjectConst(leftArg, lhsObjectCv);
                keepObjectConst(rightArg, rhsObjectCv);
                int8_t leftCategory = -1;
                int8_t rightCategory = -1;
                if (operands.size() == 2)
                {
                    leftCategory = CxxArgumentLvalueKind(operands[0]);
                    rightCategory = CxxArgumentLvalueKind(operands[1]);
                    leftArg.CxxLvalueKind = leftCategory;
                    rightArg.CxxLvalueKind = rightCategory;
                }
                const bool leftIsRvalue = leftCategory == 1 ? false : lhsIsRvalue;
                const bool rightIsRvalue = rightCategory == 1 ? false : rhsIsRvalue;
                leftArg.IsRvalue = leftIsRvalue;
                rightArg.IsRvalue = rightIsRvalue;
                if (rightXvalue)
                {
                    rightArg.IsExplicitMove = true;
                    rightArg.IsRvalue = true;
                    // Without a written `move`, the xvalue is a prvalue temp (its sret or ctor slot).
                    rightArg.IsCxxPrvalueTemp = !rhsExplicitMove;
                    rightArg.CallerName = compiler->FindVariableNameByStorage(rhsStorage);
                }
                if (leftXvalue)
                {
                    leftArg.IsExplicitMove = true;
                    leftArg.IsRvalue = true;
                    leftArg.IsCxxPrvalueTemp = !lhsExplicitMove; // T235: same as the right operand
                    leftArg.CallerName = compiler->FindVariableNameByStorage(lhsStorage);
                }
                // A written `move x` operand reaches the call as an explicit move whatever the
                // chosen parameter, so a `const T&` operator refuses it as a call would.
                if (lhsExplicitMove)
                {
                    leftArg.IsExplicitMove = true;
                    if (leftArg.CallerName.empty())
                        leftArg.CallerName = compiler->FindVariableNameByStorage(lhsStorage);
                    compiler->TakeCxxOperatorEarlyMove(leftArg, lhsStorage);
                }
                if (rhsExplicitMove)
                {
                    rightArg.IsExplicitMove = true;
                    if (rightArg.CallerName.empty())
                        rightArg.CallerName = compiler->FindVariableNameByStorage(rhsStorage);
                }
                // An enum left operand is its enum type too (`E::B / obj` binds operator/(E, T)).
                if (leftInfo.second.empty() && lvalue != nullptr && lvalue->getType()->isIntegerTy())
                {
                    if (compiler->IsScopedEnumTypeName(lhsTypeName))
                        leftArg.TypeAndValue.TypeName = lhsTypeName;
                    else if (std::string enumKey = compiler->ResolveEnumTypeName(lhsTypeName);
                             !enumKey.empty())
                    {
                        leftArg.TypeAndValue.TypeName = enumKey;
                        leftArg.TypeAndValue.Rare.assign(&LLVMBackend::TypeAndValue::RareFieldGroup::EnumBacking,
                            compiler->GetEnumBackingType(enumKey));
                    }
                }
                if (leftInfo.second.empty() && lvalue != nullptr
                    && lvalue->getType()->isPointerTy() && lhsPointerDepth >= 1)
                {
                    leftArg.TypeAndValue.Pointer = true;
                    leftArg.TypeAndValue.PointerDepth = lhsPointerDepth;
                    leftArg.TypeAndValue.ElemPointer = lhsElemPointer;
                    if (LLVMBackend::IsPrimitiveTypeName(lhsTypeName))
                    {
                        leftArg.InferSourceTypeName = lhsTypeName;
                        leftArg.TypeAndValue.SetPointeeConstBit(lhsCxxPointeeConst);
                    }
                    else if (!rightInfo.second.empty()
                             && compiler->IsCxxRecord(rightInfo.second)
                             && compiler->IsCxxRecord(lhsTypeName))
                    {
                        leftArg.TypeAndValue.TypeName = lhsTypeName;
                        leftArg.TypeAndValue.SetPointeeConstBit(lhsCxxPointeeConst);
                        leftArg.AllowCxxClassPointerCtorConversion = true;
                    }
                }
                if (rightInfo.second.empty() && rvalue != nullptr)
                {
                    // A scalar pointer names its pointee by its recorded depth, like a call argument.
                    if (rvalue->getType()->isPointerTy() && rhsPointerDepth >= 1)
                    {
                        rightArg.TypeAndValue.Pointer = true;
                        rightArg.TypeAndValue.PointerDepth = rhsPointerDepth;
                        rightArg.TypeAndValue.ElemPointer = rhsElemPointer;
                        if (LLVMBackend::IsPrimitiveTypeName(rhsTypeName))
                        {
                            rightArg.InferSourceTypeName = rhsTypeName;
                            rightArg.TypeAndValue.SetPointeeConstBit(rhsCxxPointeeConst);
                        }
                        // A C++ record pointee keeps its name and const (see makeRightNV).
                        else if (!leftInfo.second.empty() && compiler->IsCxxRecord(leftInfo.second)
                                 && compiler->IsCxxRecord(rhsTypeName))
                        {
                            rightArg.TypeAndValue.TypeName = rhsTypeName;
                            rightArg.TypeAndValue.SetPointeeConstBit(rhsCxxPointeeConst);
                            rightArg.AllowCxxClassPointerCtorConversion = true;
                        }
                    }
                    else if (rhsDepthUnproven && rightTypedPointer)
                    {
                        refuseUnprovenPointer(opName);
                        return nullptr;
                    }
                    // An enum class operand is its enum type, never the `int` it lowers to.
                    else if (rvalue->getType()->isIntegerTy()
                             && (!compiler->ResolveEnumTypeName(rhsTypeName).empty()
                                 || compiler->IsScopedEnumTypeName(rhsTypeName)
                                 || compiler->enumBackingTypes.count(rhsTypeName) != 0))
                    {
                        rightArg.TypeAndValue.TypeName = compiler->ResolveEnumTypeName(rhsTypeName);
                        if (rightArg.TypeAndValue.TypeName.empty())
                            rightArg.TypeAndValue.TypeName = rhsTypeName;
                        rightArg.TypeAndValue.Rare.assign(&LLVMBackend::TypeAndValue::RareFieldGroup::EnumBacking,
                            compiler->GetEnumBackingType(rightArg.TypeAndValue.TypeName));
                        rightArg.TypeAndValue.IsScopedEnum = compiler->IsScopedEnumTypeName(
                            rightArg.TypeAndValue.TypeName);
                    }
                }
                FlushCallPostfix();
                auto isConstStorage = [&](llvm::Value* storage) {
                    if (storage == nullptr) return false;
                    // A mutable field of a const object is writable: the field access decides.
                    if (compiler->IsCxxMutableFieldAccess(storage)) return false;
                    auto* global = llvm::dyn_cast<llvm::GlobalVariable>(
                        llvm::getUnderlyingObject(storage));
                    return compiler->IsCxxConstReferent(storage)
                        || (global != nullptr && (global->isConstant()
                            || compiler->IsConstHeaderGlobal(global)));
                };
                // T85: a candidate dropped for an unrelated pointee leaves the operator template to
                // rank beside the rest; clang decides that set, as it does for an ordinary call.
                if (compiler->HasCxxFunctionTemplate(sourceName)
                    && (compiler->CxxOperatorDropsUnrelatedPointee(lookupName, leftArg, 0, {})
                        || compiler->CxxOperatorDropsUnrelatedPointee(lookupName, rightArg, 1, {})))
                {
                    if (llvm::Value* ranked = callOperatorTemplate(sourceName, true)) return ranked;
                    // Clang's own refusal of the post-drop set (an ambiguity) is the answer.
                    if (!adlClangRefusal.empty())
                    {
                        logAdlClangRefusal(ctx);
                        return nullptr;
                    }
                }
                const bool constLeft = isConstStorage(freeLhsStorage);
                const bool constRight = isConstStorage(freeRhsStorage);
                leftArg.TypeAndValue.SetCxxConstRef(constLeft);
                rightArg.TypeAndValue.SetCxxConstRef(constRight);
                auto table = compiler->functionTable.find(lookupName);
                const bool filterReferences = (constLeft || leftIsRvalue || constRight || rightIsRvalue)
                    && table != compiler->functionTable.end();
                std::vector<LLVMBackend::FunctionSymbol> original;
                auto hiddenByOperand = [&](const LLVMBackend::FunctionSymbol& candidate) {
                    return ((constLeft || leftIsRvalue)
                            && leftMutableReferenceLinkages.count(candidate.UniqueName) != 0)
                        || ((constRight || rightIsRvalue)
                            && rightMutableReferenceLinkages.count(candidate.UniqueName) != 0);
                };
                compiler->cxxFilteredOperatorCandidates_.clear();
                if (filterReferences)
                {
                    original = table->second;
                    // Kept for the no-overload diagnostic, which would otherwise see an empty set.
                    for (const auto& candidate : table->second)
                        if (hiddenByOperand(candidate))
                            compiler->cxxFilteredOperatorCandidates_.push_back(candidate);
                    std::erase_if(table->second, hiddenByOperand);
                }
                auto restoreConstCandidates = [&]() {
                    compiler->cxxFilteredOperatorCandidates_.clear();
                    if (!filterReferences) return;
                    auto restore = compiler->functionTable.find(lookupName);
                    if (restore == compiler->functionTable.end()) return;
                    auto afterCall = std::move(restore->second);
                    restore->second = original;
                    for (auto& appended : afterCall)
                        if (std::none_of(restore->second.begin(), restore->second.end(),
                            [&](const LLVMBackend::FunctionSymbol& existing) {
                                return existing.UniqueName == appended.UniqueName;
                            }))
                            restore->second.push_back(std::move(appended));
                    compiler->RecordFunctionSymbols(lookupName);
                };
                binaryExcludedLinkages.clear();
                binaryExcludedTable = lookupName;
                for (const auto& candidate : compiler->cxxFilteredOperatorCandidates_)
                    binaryExcludedLinkages.insert(candidate.UniqueName);
                if (!binaryExcludedLinkages.empty() && compiler->HasCxxFunctionTemplate(sourceName))
                {
                    llvm::Value* templated = nullptr;
                    try { templated = callOperatorTemplate(sourceName); }
                    catch (...) { restoreConstCandidates(); binaryExcludedLinkages.clear(); throw; }
                    binaryExcludedLinkages.clear();
                    if (templated != nullptr) { restoreConstCandidates(); return templated; }
                }
                /*
                 * A named integer operand reaches an all-C++ set the way a call argument does:
                 * unnamed with its declared name inferred, so `int` -> `unsigned` stays a standard
                 * conversion for clang's ranking instead of CFlat's sign-change refusal.
                 */
                const bool allCxxCandidates = table != compiler->functionTable.end()
                    && !table->second.empty()
                    && std::all_of(table->second.begin(), table->second.end(),
                        [](const LLVMBackend::FunctionSymbol& candidate) { return candidate.IsCxx; });
                auto callShapeScalar = [&](LLVMBackend::NamedVariable& arg, const std::string& structName) {
                    auto& tv = arg.TypeAndValue;
                    if (!allCxxCandidates || !structName.empty() || !arg.LiteralIdentity.empty()
                        || arg.BaseType == nullptr || !arg.BaseType->isIntegerTy() || tv.Pointer
                        || tv.IsScopedEnum || !tv.Rare.get().EnumBacking.empty()
                        || !LLVMBackend::IsPrimitiveTypeName(tv.TypeName)
                        || !compiler->ResolveEnumTypeName(tv.TypeName).empty())
                        return;
                    arg.InferSourceTypeName = tv.TypeName;
                    tv.TypeName.clear();
                };
                callShapeScalar(leftArg, leftInfo.second);
                callShapeScalar(rightArg, rightInfo.second);
                std::string offeredTemplateLinkage;
                bool templateClangDecides = false;
                if (compiler->HasCxxFunctionTemplate(sourceName))
                    callOperatorTemplate(sourceName, false, true, &offeredTemplateLinkage,
                                         &templateClangDecides);
                // A same-named template the offer cannot stand for: clang ranks the whole set.
                if (templateClangDecides)
                {
                    llvm::Value* ranked = nullptr;
                    try { ranked = callOperatorTemplate(sourceName, true, false, nullptr, nullptr, true); }
                    catch (...) { restoreConstCandidates(); throw; }
                    if (ranked != nullptr || !adlClangRefusal.empty())
                    {
                        restoreConstCandidates();
                        if (ranked == nullptr) logAdlClangRefusal(ctx);
                        return ranked;
                    }
                }
                auto removeOfferedTemplate = [&]() {
                    if (offeredTemplateLinkage.empty()) return;
                    compiler->cxxOfferedTemplateBinding_.erase(offeredTemplateLinkage);
                    if (auto it = compiler->functionTable.find(lookupName);
                        it != compiler->functionTable.end())
                        std::erase_if(it->second, [&](const LLVMBackend::FunctionSymbol& candidate) {
                            return candidate.UniqueName == offeredTemplateLinkage;
                        });
                };
                /*
                 * C++20: a class with operator int and an explicit-only ctor cannot pass the
                 * scalar operand to any free candidate; clang takes the built-in through the
                 * conversion. Skip CFlat's call (it would log) only when every candidate is
                 * definitely not viable for one operand, and no template could be viable.
                 */
                auto notViable = [&](const LLVMBackend::FunctionSymbol& candidate, size_t classIdx,
                                     size_t scalarIdx, const std::string& classType,
                                     llvm::Value* scalarValue, const std::string& scalarTypeName) {
                    return ScalarOperandProvablyUnviable(compiler, candidate, classIdx, scalarIdx,
                                                         classType, scalarValue, scalarTypeName);
                };
                auto isScalarValue = [](llvm::Value* value) {
                    return value != nullptr
                        && (value->getType()->isIntegerTy() || value->getType()->isFloatingPointTy());
                };
                auto isClassValue = [](llvm::Value* value) {
                    return value != nullptr && value->getType()->isStructTy();
                };
                const bool noTemplate = !compiler->HasCxxFunctionTemplate(sourceName)
                    && !compiler->HasCxxFunctionTemplateMemberName(opName);
                const bool leftScalarBlocked = isClassValue(lvalue) && isScalarValue(rvalue)
                    && compiler->IsCxxRecord(lhsTypeName)
                    && compiler->HasImplicitScalarConversionOperator(lhsTypeName)
                    && !table->second.empty() && std::all_of(
                        table->second.begin(), table->second.end(),
                        [&](const LLVMBackend::FunctionSymbol& c) { return notViable(c, 0, 1, lhsTypeName, rvalue, rhsTypeName); });
                const bool rightScalarBlocked = isScalarValue(lvalue) && isClassValue(rvalue)
                    && compiler->IsCxxRecord(rhsTypeName)
                    && compiler->HasImplicitScalarConversionOperator(rhsTypeName)
                    && !table->second.empty() && std::all_of(
                        table->second.begin(), table->second.end(),
                        [&](const LLVMBackend::FunctionSymbol& c) { return notViable(c, 1, 0, rhsTypeName, lvalue, lhsTypeName); });
                if ((leftScalarBlocked || rightScalarBlocked) && noTemplate)
                {
                    removeOfferedTemplate();
                    restoreConstCandidates();
                    return nullptr;
                }
                /*
                 * Same, beside a template whose offer bound nothing (`5 < a`, the template takes the
                 * class first): CFlat's call would refuse; clang ranks the template and the built-in.
                 */
                if ((leftScalarBlocked || rightScalarBlocked) && offeredTemplateLinkage.empty()
                    && compiler->HasCxxFunctionTemplate(sourceName))
                {
                    llvm::Value* ranked = nullptr;
                    try { ranked = callOperatorTemplate(sourceName, true, false, nullptr, nullptr, true); }
                    catch (...) { restoreConstCandidates(); throw; }
                    if (ranked != nullptr || !adlClangRefusal.empty())
                    {
                        restoreConstCandidates();
                        if (ranked == nullptr) logAdlClangRefusal(ctx);
                        return ranked;
                    }
                }
                llvm::Value* result = nullptr;
                try
                {
                    // The operator expression is the site key codegen's choice is recorded under.
                    compiler->pendingCallSite_ = ctx;
                    result = compiler->CreateOverloadedFunctionCall(
                        lookupName, { leftArg, rightArg }, true,
                        {}, {}, false, {}, false, nullptr, nullptr, {}, nullptr, false, nullptr,
                        hasWrittenOperatorRewrite ? diagnosticOperator : std::string(),
                        hasWrittenOperatorRewrite ? rewrittenCandidateOperator : std::string());
                    compiler->pendingCallSite_ = nullptr;
                }
                catch (...)
                {
                    compiler->pendingCallSite_ = nullptr;
                    removeOfferedTemplate();
                    restoreConstCandidates();
                    throw;
                }
                removeOfferedTemplate();
                restoreConstCandidates();
                if (result != nullptr)
                {
                    TrackOwnedStringOperatorResult(compiler, result);
                    return result;
                }
                if (compiler->HasCxxFunctionTemplate(sourceName))
                    if (llvm::Value* templated = callOperatorTemplate(sourceName))
                        return templated;
            }
            return nullptr;
        };

        /*
         * A mixed-operand comparison against a class that declares friend operators: only its
         * homogeneous friends are registered, so the registered set is incomplete and would refuse
         * (MSVC `error_code == errc::X` needs the hidden `operator==(const error_code&, const
         * error_condition&)`). ADL - clang over the whole set - goes first.
         */
        auto mixedFriendOperands = [&]() {
            auto name = [](llvm::Value* value) {
                if (value == nullptr) return std::string();
                auto* st = llvm::dyn_cast<llvm::StructType>(value->getType());
                return st != nullptr && !st->isLiteral() && st->hasName()
                    ? st->getName().str() : std::string();
            };
            const std::string left = name(lvalue);
            const std::string right = name(rvalue);
            return left != right
                && (compiler->CxxClassDeclaresFriendOperators(left)
                    || compiler->CxxClassDeclaresFriendOperators(right));
        };
        // Pointer-LHS mixed comparison: clang decides alone; the registered homogeneous friend would
        // accept a bogus pointer -> class conversion and crash.
        auto adlDecides = [&]() {
            return (IsComparisonOperatorText(op) || op == "<=>") && mixedFriendOperands();
        };

        /*
         * C++20 REWRITTEN relational candidate: a class that declares only `operator<=>` still
         * answers `a < b`, as `(a <=> b) < 0`. Every ordering category is a class holding one
         * signed member (libc++: `signed char __value_`, -1 / 0 / 1, plus -127 for
         * partial_ordering's `unordered`), so the ordering is lowered by reading that single
         * member and comparing it against zero. That is ABI-safe because the member is the
         * object's whole representation - the alternative, calling the ordering's own comparison
         * operators, is impossible: they are constexpr friends with no emitted symbol to bind.
         */
        auto rewriteFromSpaceship = [&]() -> llvm::Value* {
            const SpaceshipRelation* relation = nullptr;
            for (const auto& candidate : kSpaceshipRelations)
                if (op == candidate.spelling) { relation = &candidate; break; }
            if (relation == nullptr) return nullptr;
            RewriteDepthScope rewriteScope(cxxOperatorRewriteDepth_);
            lastRewriteWasReversed_ = false;
            overloadOperandDecay_ = decayHint;
            llvm::Value* ordering = TryBinaryOperatorOverload(
                lvalue, "<=>", rvalue, ctx, lhsElemType, rhsPointerDepth, rhsElemPointer,
                lhsStorage, rhsStorage, false, allowReversed, lhsIsRvalue, rhsIsRvalue,
                lhsTypeName, rhsTypeName, lhsPointerDepth, lhsElemPointer,
                {}, {}, false, {}, {}, false, {}, {}, rhsCxxPointeeConst, lhsArithIdentity, rhsArithIdentity, rhsExplicitMove, lhsExplicitMove,
                lhsCxxNullptrT, rhsCxxNullptrT, lhsMaterializedPrvalue,
                lhsCxxPointeeConst, lhsObjectCv, rhsObjectCv, false, false, nullptr, nullptr, nullptr,
                nullptr, {}, nullptr, {}, lhsCxxVolatileMask, rhsCxxVolatileMask);
            if (ordering == nullptr) return nullptr;
            // The ordering came from `rvalue <=> lvalue`: the relation applies with 0 on the left.
            if (lastRewriteWasReversed_)
            {
                const std::string_view mirror = MirrorRelationSpelling(op);
                for (const auto& candidate : kSpaceshipRelations)
                    if (mirror == candidate.spelling) relation = &candidate;
            }
            // The type mapper lowers every comparison category to that single signed byte; a
            // one-field wrapper is unwrapped here for a `<=>` that returns something else. An
            // ordering laid out as an opaque one-byte BLOB (`{ [1 x i8] }`, which is how an
            // import group that never requested the category spells it) unwraps the same way.
            while (ordering->getType()->isStructTy() || ordering->getType()->isArrayTy())
            {
                if (auto* st = llvm::dyn_cast<llvm::StructType>(ordering->getType()))
                {
                    if (st->getNumElements() != 1) return nullptr;
                }
                else if (llvm::cast<llvm::ArrayType>(ordering->getType())->getNumElements() != 1)
                    return nullptr;
                ordering = compiler->builder->CreateExtractValue(ordering, { 0 }, "ordval");
            }
            if (!ordering->getType()->isIntegerTy()) return nullptr;
            // `low <= value <= high` as one unsigned range test, so an `unordered` value falls
            // outside every relation instead of being read as "less" by a sign test.
            llvm::Type* orderingType = ordering->getType();
            llvm::Value* shifted = compiler->builder->CreateSub(
                ordering, llvm::ConstantInt::get(orderingType, relation->low, /*IsSigned=*/true),
                "ordbase");
            return compiler->builder->CreateICmpULT(
                shifted, llvm::ConstantInt::get(orderingType, relation->high - relation->low + 1),
                "ordcmp");
        };

        // C++20 REVERSED candidate: `b == a` is considered when only `a == b` is declared, which
        // is how a member `operator==(const Other&)` answers `other == self`. C++20 reverses
        // `==` and `<=>` ONLY - `!=` is REWRITTEN from `==` (negateEquality above) and has no
        // reversed form, so reversing it would answer an asymmetric `operator!=(A, B)` for
        // `b != a` with the operands swapped, silently returning the wrong result. The rewrite
        // is also limited to imported C++ operands: a native CFlat overload set keeps its
        // stricter "no operator" diagnostic.
        auto reversedCandidate = [&]() -> llvm::Value* {
            if (!allowReversed || rvalue == nullptr) return nullptr;
            if (op != "==" && op != "<=>") return nullptr;
            auto isStructOperand = [&](llvm::Value* value) {
                if (value == nullptr || !value->getType()->isStructTy()) return false;
                auto* st = llvm::cast<llvm::StructType>(value->getType());
                return !st->isLiteral() && st->hasName();
            };
            auto isImportedEnumOperand = [&](llvm::Value* value, const std::string& name,
                                             int pointerDepth) {
                return !CxxImportedEnumKey(compiler, name, pointerDepth, value).empty();
            };
            if (!isStructOperand(lvalue) && !isStructOperand(rvalue)
                && !((op == "==" || op == "<=>")
                    && (isImportedEnumOperand(lvalue, lhsTypeName, lhsPointerDepth)
                        || isImportedEnumOperand(rvalue, rhsTypeName, rhsPointerDepth))))
                return nullptr;
            if (op == "==")
            {
                auto isCxxOperand = [&](llvm::Value* value, const std::string& name,
                                        int pointerDepth) {
                    const bool cxxRecord = isStructOperand(value)
                        && compiler->IsCxxRecord(
                            llvm::cast<llvm::StructType>(value->getType())->getName().str());
                    return cxxRecord || isImportedEnumOperand(value, name, pointerDepth);
                };
                if (!isCxxOperand(lvalue, lhsTypeName, lhsPointerDepth)
                    && !isCxxOperand(rvalue, rhsTypeName, rhsPointerDepth))
                    return nullptr;
            }
            RewriteDepthScope rewriteScope(cxxOperatorRewriteDepth_);
            RewriteDepthScope reversedProbe(reversedPointerProbeDepth_);
            overloadOperandDecay_ = { decayHint.second, decayHint.first };
            llvm::Value* reversed = TryBinaryOperatorOverload(
                rvalue, op, lvalue, ctx, nullptr,
                lhsPointerDepth, lhsElemPointer,
                rhsStorage, lhsStorage, false, false,
                rhsIsRvalue, lhsIsRvalue,
                rhsTypeName, lhsTypeName,
                rhsPointerDepth, rhsElemPointer,
                {}, {}, false, {}, {}, false, {}, {}, lhsCxxPointeeConst,
                rhsArithIdentity, lhsArithIdentity, lhsExplicitMove, rhsExplicitMove,
                rhsCxxNullptrT, lhsCxxNullptrT, false, rhsCxxPointeeConst,
                rhsObjectCv, lhsObjectCv, false, false, nullptr, nullptr, nullptr, nullptr, {}, nullptr,
                {}, rhsCxxVolatileMask, lhsCxxVolatileMask);
            // Read by rewriteFromSpaceship: its ordering is `rvalue <=> lvalue`.
            if (reversed != nullptr) lastRewriteWasReversed_ = true;
            return reversed;
        };

        // Every C++20 rewrite, in the order the standard considers them.
        auto tryRewrites = [&]() -> llvm::Value* {
            if (llvm::Value* rewritten = negateEquality())      return rewritten;
            if (llvm::Value* rewritten = rewriteFromSpaceship()) return rewritten;
            if (llvm::Value* rewritten = reversedCandidate())    return rewritten;
            return nullptr;
        };

        auto hasCxxMemberOperator = [&](const std::string& recordName,
                                        const std::string& operatorName) {
            if (recordName.empty() || !compiler->IsCxxRecord(recordName)) return false;
            compiler->EnsureCxxMemberProjected(recordName, operatorName);
            auto it = compiler->functionTable.find(operatorName);
            if (it == compiler->functionTable.end()) return false;
            for (const auto& candidate : it->second)
                if (candidate.IsCxx && isMemberCandidate(candidate)
                    && candidate.Parameters.size() == 2
                    && (candidate.Parameters[0].TypeName == recordName
                        || compiler->IsCxxBaseOf(candidate.Parameters[0].TypeName, recordName)))
                    return true;
            return false;
        };
        auto isCxxCompoundOperator = [&](std::string_view candidate) {
            return candidate != "??="
                && std::any_of(kCompoundOperators.begin(), kCompoundOperators.end(),
                    [&](const auto& compound) { return compound.first == candidate; });
        };
        auto relayCxxCompoundRefusal = [&]() -> llvm::Value* {
            // Const-write bypass: hand every no-viable path back to RefuseConstWrite.
            if (refuseConstWriteOnNoViable) return nullptr;
            std::string diagnostic = adlClangRefusal;
            if (diagnostic.empty())
                diagnostic = std::format("clang: no viable overloaded '{}'", "operator" + op);
            else if (!diagnostic.starts_with("clang: "))
                diagnostic = "clang: " + diagnostic;
            diagnostic += std::format("; no overload of 'operator{}' matches the given arguments", op);
            if (lhsMaterializedPrvalue)
                diagnostic += "; Left side of assignment is not an addressable lvalue";
            if (isCxxRecordValue(lvalue))
            {
                const std::string leftName =
                    llvm::cast<llvm::StructType>(lvalue->getType())->getName().str();
                const LLVMBackend::CxxClassInfo* info = compiler->GetCxxClassInfo(leftName);
                if (info != nullptr)
                    if (auto access = info->memberAccess.find("operator" + op);
                        access != info->memberAccess.end()
                        && access->second == cflat_cinterop::AccessProtected
                        && !compiler->CxxProtectedAccessAllowed(leftName, lhsCallerName == "this"))
                        diagnostic += std::format("; member '{}' of C++ class '{}' is protected",
                            "operator" + op, compiler->DisplayCxxClassName(leftName));
            }
            LogErrorContext(ctx, diagnostic);
            return nullptr;
        };
        // Clang's refusal of a compound set holding a public member template; the member request
        // below reports a selected member body in its own words, this text otherwise.
        std::string deferredCompoundTemplateRefusal;
        auto tryClangForCxx20CandidateSet = [&]() -> llvm::Value* {
            if (cxxOperatorRewriteDepth_ != 0 || cxxAdlSuppressDepth_ != 0) return nullptr;
            // Scalar-left operators can use right-class ADL; clang ranks namespace and global
            // sources together when both contain a candidate taking that class on the right.
            if (!isCxxRecordValue(lvalue) && isCxxRecordValue(rvalue)
                && !isCxxCompoundOperator(op))
            {
                const std::string rightName =
                    llvm::cast<llvm::StructType>(rvalue->getType())->getName().str();
                const std::string operatorName = "operator" + op;
                const auto sources = CxxFreeOperatorSources(rightName, operatorName);
                auto sourceHasRightClassCandidate = [&](const std::string& source) {
                    compiler->TryBindCxxFunction(source);
                    const std::string lookup = source == operatorName
                        ? "__cxx_free." + operatorName : source;
                    auto found = compiler->functionTable.find(lookup);
                    if (found == compiler->functionTable.end()) return false;
                    return std::any_of(found->second.begin(), found->second.end(),
                        [&](const auto& candidate) {
                            return isFreeCxxCandidate(candidate) && candidate.SourceName == source
                                && candidate.Parameters.size() == 2
                                && (candidate.Parameters[1].TypeName == rightName
                                    || compiler->IsCxxBaseOf(
                                        candidate.Parameters[1].TypeName, rightName));
                        });
                };
                if (sources.size() == 2 && sourceHasRightClassCandidate(sources[0])
                    && sourceHasRightClassCandidate(sources[1]))
                    if (llvm::Value* resolved = tryFreeOperator(true, true)) return resolved;
            }
            // A scalar-left equality needs C++20's reversed candidates in the same set.
            if (op == "==" && !isCxxRecordValue(lvalue) && isCxxRecordValue(rvalue))
            {
                // A reversed member template clang selects (an access error) is the final answer.
                const std::string rightName =
                    llvm::cast<llvm::StructType>(rvalue->getType())->getName().str();
                if (!compiler->HasCxxMemberOperatorTemplateAnyAccess(rightName, "operator=="))
                    return tryFreeOperator(true, true);
                adlClangRefusal.clear();
                if (llvm::Value* resolved = tryFreeOperator(true, true)) return resolved;
                if (!adlClangAmbiguous && !adlClangRefusal.empty())
                    logAdlClangRefusal(ctx);
                return nullptr;
            }
            auto hasMemberCandidate = [&](const std::string& className,
                                          const std::string& operatorName) {
                compiler->EnsureCxxMemberProjected(className, operatorName);
                if (auto it = compiler->functionTable.find(operatorName);
                    it != compiler->functionTable.end())
                    for (const auto& candidate : it->second)
                        if (candidate.IsCxx && isMemberCandidate(candidate)
                            && candidate.Parameters.size() == 2
                            && candidate.Parameters[0].TypeName == className)
                            return true;
                return false;
            };
            // Any access: a protected member template still joins the set and clang refuses it.
            auto hasMemberTemplateCandidate = [&](const std::string& className,
                                                  const std::string& operatorName) {
                return compiler->HasCxxMemberOperatorTemplateAnyAccess(className, operatorName);
            };
            auto hasFreeTemplateCandidate = [&](const std::string& className,
                                                const std::string& operatorName) {
                for (const std::string& source : CxxFreeOperatorSources(className, operatorName))
                    if (compiler->HasCxxFunctionTemplate(source)) return true;
                return false;
            };
            auto hasFreeCandidate = [&](const std::string& className,
                                        const std::string& operatorName) {
                for (const std::string& source : CxxFreeOperatorSources(className, operatorName))
                {
                    compiler->TryBindCxxFunction(source);
                    const std::string lookup = source == operatorName
                        ? "__cxx_free." + operatorName : source;
                    if (auto it = compiler->functionTable.find(lookup);
                        it != compiler->functionTable.end())
                        for (const auto& candidate : it->second)
                            if (isFreeCxxCandidate(candidate)
                                && candidate.SourceName == source
                                && candidate.Parameters.size() == 2
                                && candidate.Parameters[0].TypeName == className)
                                return true;
                }
                return false;
            };
            /*
             * A free operator in the class's namespace and one at global scope are ONE C++
             * candidate set (ordinary lookup plus ADL). The namespace loop returns the first set
             * that matches, so clang decides when both sets hold a candidate for this operator.
             */
            auto sourceHasFreeCandidate = [&](const std::string& className,
                                              const std::string& source,
                                              const std::string& operatorName) {
                // Registry tests first: a source with no signatures binds nothing (no request).
                if (compiler->HasCxxFunctionTemplate(source)) return true;
                if (compiler->cxxFunctionSignatures_.count(source) == 0) return false;
                compiler->TryBindCxxFunction(source);
                const std::string lookup = source == operatorName
                    ? "__cxx_free." + operatorName : source;
                if (auto it = compiler->functionTable.find(lookup);
                    it != compiler->functionTable.end())
                    for (const auto& candidate : it->second)
                        if (isFreeCxxCandidate(candidate)
                            && candidate.SourceName == source
                            && candidate.Parameters.size() == 2
                            && (candidate.Parameters[0].TypeName == className
                                || candidate.Parameters[1].TypeName == className))
                            return true;
                return false;
            };
            if (isCxxRecordValue(lvalue) && !(isCxxCompoundOperator(op) && lhsIsRvalue))
            {
                const std::string leftName =
                    llvm::cast<llvm::StructType>(lvalue->getType())->getName().str();
                const std::string operatorName = "operator" + op;
                const std::vector<std::string> sources = CxxFreeOperatorSources(leftName, operatorName);
                // A registered operator template can change ranking even when no candidate was
                // dropped. Let clang rank the complete set; template-free sets stay on CFlat's path.
                if (op == "+" && rhsPointerDepth > 0
                    && (hasMemberTemplateCandidate(leftName, operatorName)
                        || hasFreeTemplateCandidate(leftName, operatorName)))
                {
                    adlClangRefusal.clear();
                    if (llvm::Value* resolved = tryFreeOperator(true, true)) return resolved;
                    if (adlClangAmbiguous) return nullptr;
                    if (!adlClangRefusal.empty())
                    {
                        logAdlClangRefusal(ctx);
                        return nullptr;
                    }
                }
                // A member beside the free set keeps its own member-free tie diagnostic below.
                if (sources.size() == 2 && !hasMemberCandidate(leftName, operatorName)
                    && sourceHasFreeCandidate(leftName, sources[0], operatorName)
                    && sourceHasFreeCandidate(leftName, sources[1], operatorName))
                {
                    adlClangRefusal.clear();
                    if (llvm::Value* resolved = tryFreeOperator(true, true)) return resolved;
                    if (adlClangAmbiguous) return nullptr;
                    if (!adlClangRefusal.empty())
                    {
                        logAdlClangRefusal(ctx);
                        return nullptr;
                    }
                }
            }
            // A member template is not registered. With free overloads, clang must rank the full
            // overload set.
            if (isCxxRecordValue(lvalue) && !isCxxCompoundOperator(op))
            {
                const std::string leftName =
                    llvm::cast<llvm::StructType>(lvalue->getType())->getName().str();
                const std::string operatorName = "operator" + op;
                const bool hasRegisteredMember = hasMemberCandidate(leftName, operatorName);
                const bool hasMemberTemplate = hasMemberTemplateCandidate(leftName, operatorName);
                const bool hasFreeTemplate = hasFreeTemplateCandidate(leftName, operatorName);
                const bool hasFree = hasFreeCandidate(leftName, operatorName) || hasFreeTemplate;
                compiler->EnsureCxxRecordProjected(leftName, false);
                const auto* classInfo = compiler->GetCxxClassInfo(leftName);
                const bool hasUnregisteredMember = classInfo != nullptr
                    && classInfo->memberAccess.count(operatorName) != 0
                    && !hasRegisteredMember;
                if ((hasMemberTemplate
                        && (hasFree || HasCxxFreeOperatorForLeftClass(leftName, operatorName)))
                    || (hasRegisteredMember && hasFreeTemplate)
                    || (hasUnregisteredMember && hasFree && [&]() {
                            size_t freeCount = 0;
                            for (const std::string& source :
                                CxxFreeOperatorSources(leftName, operatorName))
                            {
                                if (auto templates = compiler->cxxFunctionTemplates_.find(source);
                                    templates != compiler->cxxFunctionTemplates_.end())
                                    freeCount += templates->second.size();
                                compiler->TryBindCxxFunction(source);
                                const std::string lookup = source == operatorName
                                    ? "__cxx_free." + operatorName : source;
                                if (auto it = compiler->functionTable.find(lookup);
                                    it != compiler->functionTable.end())
                                    freeCount += std::count_if(it->second.begin(), it->second.end(),
                                        [&](const auto& candidate) {
                                            return isFreeCxxCandidate(candidate)
                                                && candidate.SourceName == source
                                                && candidate.Parameters.size() == 2
                                                && candidate.Parameters[0].TypeName == leftName;
                                        });
                            }
                            return freeCount > 1;
                        }()))
                {
                    const bool hasExactFree = hasFreeCandidate(leftName, operatorName);
                    adlClangRefusal.clear();
                    if (llvm::Value* resolved = tryFreeOperator(true, true, hasExactFree)) return resolved;
                    if (adlClangAmbiguous) return nullptr;
                    if (!adlClangRefusal.empty())
                    {
                        logAdlClangRefusal(ctx);
                        return nullptr;
                    }
                }
            }
            if (isCxxCompoundOperator(op) && isCxxRecordValue(lvalue) && !lhsIsRvalue)
            {
                const std::string opName = "operator" + op;
                const std::string leftName =
                    llvm::cast<llvm::StructType>(lvalue->getType())->getName().str();
                if (hasMemberCandidate(leftName, opName)
                    && (hasFreeCandidate(leftName, opName)
                        || hasFreeTemplateCandidate(leftName, opName)))
                    if (llvm::Value* resolved = tryFreeOperator(true, true, true)) return resolved;
                // A member template beside a free compound operator: clang ranks the joint set,
                // so a non-viable template drops out and an access or selected-body error is final.
                if (hasMemberTemplateCandidate(leftName, opName)
                    && HasCxxFreeOperatorForLeftClass(leftName, opName))
                {
                    adlClangRefusal.clear();
                    if (llvm::Value* resolved = tryFreeOperator(true, true, true)) return resolved;
                    if (adlClangAmbiguous) return nullptr;
                    if (!adlClangRefusal.empty())
                    {
                        if (compiler->HasCxxFunctionTemplateMember(leftName, opName))
                        {
                            deferredCompoundTemplateRefusal = adlClangRefusal;
                            adlClangRefusal.clear();
                            return nullptr;
                        }
                        logAdlClangRefusal(ctx);
                        return nullptr;
                    }
                }
                bool inheritedMember = false;
                if (auto it = compiler->functionTable.find(opName);
                    it != compiler->functionTable.end())
                    for (const auto& candidate : it->second)
                        if (candidate.IsCxx && isMemberCandidate(candidate)
                            && candidate.Parameters.size() == 2
                            && candidate.Parameters[0].TypeName != leftName
                            && compiler->IsCxxBaseOf(candidate.Parameters[0].TypeName, leftName))
                        {
                            inheritedMember = true;
                            break;
                        }
                const std::string base = leftName.substr(0, leftName.find('$'));
                const size_t dot = base.rfind('.');
                if (dot != std::string::npos)
                {
                    const std::string freeName = base.substr(0, dot) + "." + opName;
                    compiler->TryBindCxxFunction(freeName);
                    if (inheritedMember)
                        if (auto it = compiler->functionTable.find(freeName);
                            it != compiler->functionTable.end())
                            for (const auto& candidate : it->second)
                                if (isFreeCxxCandidate(candidate)
                                    && candidate.SourceName == freeName
                                    && candidate.Parameters.size() == 2
                                    && (candidate.Parameters[0].TypeName == leftName
                                        || compiler->IsCxxBaseOf(
                                            candidate.Parameters[0].TypeName, leftName)))
                                    return tryFreeOperator(true, true);
                }
            }
            if (op != "<" && op != "<=" && op != ">" && op != ">=") return nullptr;
            const std::string leftName = isCxxRecordValue(lvalue)
                ? llvm::cast<llvm::StructType>(lvalue->getType())->getName().str() : std::string();
            const std::string rightName = isCxxRecordValue(rvalue)
                ? llvm::cast<llvm::StructType>(rvalue->getType())->getName().str() : std::string();
            auto hasSplitFreeSpaceshipSet = [&](const std::string& className) {
                if (className.empty()) return false;
                const std::vector<std::string> sources =
                    CxxFreeOperatorSources(className, "operator<=>");
                return sources.size() == 2
                    && sourceHasFreeCandidate(className, sources[0], "operator<=>")
                    && sourceHasFreeCandidate(className, sources[1], "operator<=>");
            };
            const bool splitFreeSpaceshipSet = hasSplitFreeSpaceshipSet(leftName)
                || (rightName != leftName && hasSplitFreeSpaceshipSet(rightName));
            auto hasAnyFreeCandidate = [&](const std::string& className,
                                           const std::string& operatorName) {
                for (const std::string& source : CxxFreeOperatorSources(className, operatorName))
                    if (sourceHasFreeCandidate(className, source, operatorName)) return true;
                return HasCxxFreeOperatorForLeftClass(className, operatorName);
            };
            // A `<=>` member template beside a free `<` or `<=>`: only clang ranks the rewritten set.
            auto spaceshipTemplateBesideFree = [&](const std::string& className) {
                return !className.empty() && hasMemberTemplateCandidate(className, "operator<=>")
                    && (hasAnyFreeCandidate(className, "operator" + op)
                        || hasAnyFreeCandidate(className, "operator<=>"));
            };
            if (spaceshipTemplateBesideFree(leftName)
                || (rightName != leftName && spaceshipTemplateBesideFree(rightName)))
            {
                adlClangRefusal.clear();
                if (llvm::Value* resolved = tryFreeOperator(true, true, true)) return resolved;
                if (!adlClangAmbiguous && !adlClangRefusal.empty())
                    logAdlClangRefusal(ctx);
                return nullptr;
            }
            if (hasCxxMemberOperator(leftName, "operator<=>")
                || hasCxxMemberOperator(rightName, "operator<=>")
                || splitFreeSpaceshipSet)
                return tryFreeOperator(true, true, true);
            return nullptr;
        };

        // conversionOnly: try only the built-in operator reached through a C++ conversion.
        auto reportNoOperator = [&](const std::string& typeName,
                                    bool conversionOnly = false) -> llvm::Value* {
            if (ctx != nullptr && ctx == cxxAdlAmbiguousCtx_) return nullptr;
            // A C++ record with no viable member/free operator may still reach a built-in
            // operator through one implicit conversion function. Keep this after operator
            // lookup so a real C++ overload always wins, and never apply it to CFlat structs.
            auto tryImplicitBuiltinConversion = [&]() -> llvm::Value* {
                static const std::set<std::string> builtinOperators = {
                    "+", "-", "*", "/", "%", "<<", ">>", "&", "|", "^",
                    "==", "!=", "<", "<=", ">", ">=", "&&", "||"
                };
                if (builtinOperators.count(op) == 0 && op != "<=>") return nullptr;
                // SPINT: `<=>` records a scalar side only inside the deferred probe; the caller installs it.
                const bool spaceshipScalar = op == "<=>";
                // A reversed probe ranks only the pointer pick (no scalar), so it stays refused as before.
                if (spaceshipScalar && reversedPointerProbeDepth_ > 0) return nullptr;
                // Only the scalar recording is gated; the pointer path below keeps its own deferred checks.
                auto scalarProbeOpen = [&] {
                    return spaceshipScalar && spaceshipProbeDepth_ > 0
                        && reversedPointerProbeDepth_ == 0
                        && !spaceshipPointerOperand_ && !spaceshipPointerRightOperand_;
                };
                auto isScopedEnumConversionResult = [&](const std::string& name) {
                    if (compiler->IsScopedEnumTypeName(name)) return true;
                    const std::string key = compiler->ResolveEnumTypeName(name);
                    const std::string identity = key.empty() ? compiler->ResolveTypeAlias(name) : key;
                    for (const auto& className : { lhsTypeName, rhsTypeName })
                    {
                        if (!compiler->IsCxxRecord(className)) continue;
                        compiler->EnsureCxxConversionOperatorsProjected(className);
                        const auto* info = compiler->GetCxxClassInfo(className);
                        if (info == nullptr) continue;
                        for (const auto& method : info->directMethods)
                        {
                            if (!method.raw.isConversion || !method.ret.IsScopedEnum) continue;
                            const std::string methodKey = compiler->ResolveEnumTypeName(method.ret.TypeName);
                            const std::string methodIdentity = methodKey.empty()
                                ? compiler->ResolveTypeAlias(method.ret.TypeName) : methodKey;
                            if (methodIdentity == identity)
                                return true;
                        }
                    }
                    return false;
                };
                // SPENUM2: `<=>` admits matching scoped enum results only for two class operands.
                // ENUMOPS: an unscoped enum result takes the built-in arithmetic/relational path at its promoted type.
                auto spaceshipResultScalar = [&](const auto& method) {
                    return method.ret.IsPrimitive()
                        || (!method.ret.Pointer && IsEnumScalarBuiltinOperator(op)
                            && !SpaceshipEnumPromotedName(compiler, method.ret.TypeName).empty())
                        || (spaceshipScalar && !method.ret.Pointer
                            && (!SpaceshipEnumPromotedName(compiler, method.ret.TypeName).empty()
                                || !compiler->ResolveEnumTypeName(method.ret.TypeName).empty()
                                || !SpaceshipEnumTypeName(compiler, method.ret.TypeName,
                                    method.ret.IsScopedEnum).empty()));
                };
                auto trySide = [&](llvm::Value* value, llvm::Value* other,
                                   const std::string& sourceName,
                                   const std::string& otherName,
                                   bool convertLeft, bool sourceIsRvalue) -> llvm::Value* {
                    if (spaceshipScalar && !scalarProbeOpen()) return nullptr;
                    if (value == nullptr || other == nullptr || sourceName.empty()
                        || (!compiler->IsCxxRecord(sourceName)
                            && compiler->generatedCxxRecords_.count(sourceName) == 0)
                        || (!other->getType()->isIntegerTy()
                            && !other->getType()->isFloatingPointTy()))
                        return nullptr;
                    std::string targetName = otherName.empty()
                        ? ScalarTypeNameForValue(other->getType()) : otherName;
                    // SPENUM: an enum operand of `<=>` is judged at its promoted type.
                    if (!SpaceshipEnumPromotedName(compiler, targetName).empty())
                        targetName = SpaceshipEnumPromotedName(compiler, targetName);
                    const bool enumTarget = spaceshipScalar
                        && (!SpaceshipEnumPromotedName(compiler, targetName).empty()
                            || !compiler->ResolveEnumTypeName(targetName).empty()
                            || !SpaceshipEnumTypeName(compiler, targetName,
                                isScopedEnumConversionResult(targetName)).empty());
                    if (targetName.empty()
                        || (!LLVMBackend::IsPrimitiveTypeName(targetName) && !enumTarget))
                        return nullptr;
                    compiler->EnsureCxxConversionOperatorsProjected(sourceName);
                    if (const auto* info = compiler->GetCxxClassInfo(sourceName))
                    {
                        std::vector<std::string> conversions;
                        std::vector<std::string> pointerConversions;
                        for (const auto& method : info->directMethods)
                            if (method.spellable && method.raw.isConversion && !method.raw.isExplicit
                                && !method.raw.isDeleted && method.raw.bindRefusal.empty()
                                && spaceshipResultScalar(method))
                            {
                                // Any arithmetic result competes for `%` and the bitwise operators too (clang).
                                const bool pointerResult = method.ret.Pointer
                                    && !method.raw.retType.ends_with('&');
                                (pointerResult ? pointerConversions : conversions)
                                    .push_back(method.raw.name);
                            }
                        // clang: the built-in pointer candidate (`T* + ptrdiff_t`, `T* - ptrdiff_t`) ties
                        // the arithmetic candidate only for an exact ptrdiff_t operand; any other scalar
                        // outranks it, so pointer results drop out.
                        const std::string ptrdiffName = PtrdiffTypeName(compiler);
                        const bool pointerArithmetic = op == "+" || (op == "-" && convertLeft);
                        const bool ptrdiffOther = other->getType()->isIntegerTy(64)
                            && (targetName == ptrdiffName
                                || (ptrdiffName == "i64" && targetName == "long long"));
                        if (!conversions.empty() && !(pointerArithmetic && ptrdiffOther))
                            pointerConversions.clear();
                        conversions.insert(conversions.end(), pointerConversions.begin(),
                                           pointerConversions.end());
                        std::sort(conversions.begin(), conversions.end());
                        conversions.erase(std::unique(conversions.begin(), conversions.end()),
                                          conversions.end());
                        if (conversions.size() > 1)
                        {
                            std::string candidates;
                            for (const auto& name : conversions)
                                candidates += (candidates.empty() ? std::string() : std::string(" and "))
                                    + "'" + name + "'";
                            LogErrorContext(ctx, std::format(
                                "ambiguous implicit conversion for built-in operator '{}': {} "
                                "are viable conversion functions",
                                op, candidates));
                        }
                    }
                    // Lands in the conversion's own return type (clang: `d + 2` is double + int);
                    // targetName stays the other operand's type for signedness.
                    std::string convertedName = targetName;
                    if (const auto* convInfo = compiler->GetCxxClassInfo(sourceName))
                        for (const auto& method : convInfo->directMethods)
                            if (method.spellable && method.raw.isConversion && !method.raw.isExplicit
                                && !method.raw.isDeleted && method.raw.bindRefusal.empty()
                                && spaceshipResultScalar(method)
                                && (!method.ret.Pointer || method.raw.retType.ends_with('&')))
                            {
                                // A scalar `T&` return is a pointer until ApplyCxxConversionOperator loads it.
                                convertedName = method.ret.TypeName;
                                break;
                            }
                    LLVMBackend::TypeAndValue target;
                    // SPENUM: an enum result converts to its promoted type (`int x = a;` reaches it too).
                    const std::string arithmeticPromotion = spaceshipScalar
                        ? std::string() : compiler->CxxEnumPromotedTypeName(convertedName);
                    target.TypeName = !arithmeticPromotion.empty() ? arithmeticPromotion
                        : !SpaceshipEnumPromotedName(compiler, convertedName).empty()
                            ? SpaceshipEnumPromotedName(compiler, convertedName) : convertedName;
                    // HJBUILT: a prvalue operand takes its `operator T&&() &&` (clang), an lvalue its `&`.
                    LLVMBackend::NamedVariable conversionSource;
                    conversionSource.IsRvalue = sourceIsRvalue;
                    conversionSource.TypeAndValue.TypeName = sourceName;
                    conversionSource.Storage = compiler->StorageOfLoadedCxxObject(value);
                    SpaceshipScopedEnumOpen scopedOpen(compiler, spaceshipScalar);
                    llvm::Value* converted = compiler->ConvertViaImplicitConversionOperator(
                        value, target, sourceIsRvalue ? &conversionSource : nullptr);
                    if (converted == nullptr) return nullptr;
                    // C++ integral promotion: a narrower-than-int result (or bool) becomes int first.
                    if (auto* narrow = llvm::dyn_cast<llvm::IntegerType>(converted->getType());
                        narrow != nullptr && narrow->getBitWidth() < 32)
                    {
                        const bool zeroExtend = narrow->getBitWidth() == 1
                            || target.IsUnsignedInteger() != -1;
                        converted = zeroExtend
                            ? compiler->builder->CreateZExt(converted, compiler->builder->getInt32Ty())
                            : compiler->builder->CreateSExt(converted, compiler->builder->getInt32Ty());
                        target.TypeName = "int";
                    }
                    LLVMBackend::TypeAndValue otherType;
                    otherType.TypeName = targetName;
                    // ENUMOPS: a plain integer operand's signedness comes from the caller (name may be empty).
                    const bool useSignHint = !spaceshipScalar && signHint.valid
                        && other->getType()->isIntegerTy()
                        && SpaceshipEnumPromotedName(compiler, otherName).empty();
                    const bool otherUnsigned = useSignHint
                        ? (convertLeft ? signHint.rhs : signHint.lhs)
                        : otherType.IsUnsignedInteger() != -1;
                    if (spaceshipScalar)
                    {
                        // SPINT: a pointer result is ICP4's pointer selection, not a scalar.
                        if (converted->getType()->isPointerTy()) return nullptr;
                        // SPINT r2 (F2): bool meets only bool (expr.spaceship); clang refuses bool vs int.
                        // SPINT r3: an untyped integer literal reads as 'int' (bool for a 1-bit constant).
                        const auto* otherConst = llvm::dyn_cast<llvm::ConstantInt>(other);
                        const std::string otherScalar = !otherName.empty() ? otherName
                            : otherConst != nullptr
                                ? (otherConst->getBitWidth() == 1 ? std::string("bool") : std::string("int"))
                                : ScalarTypeNameForValue(other->getType());
                        const bool unsignedNarrowEnumResult =
                            SpaceshipUnsignedNarrowEnum(compiler, convertedName);
                        // SPENUM2: an enum side compares after promotion; scoped enums only pair by type.
                        const bool convertedScopedEnum = isScopedEnumConversionResult(convertedName);
                        const bool otherScopedEnum = isScopedEnumConversionResult(otherScalar);
                        const std::string convertedEnum = SpaceshipEnumTypeName(
                            compiler, convertedName, convertedScopedEnum);
                        const std::string otherEnum = SpaceshipEnumTypeName(
                            compiler, otherScalar, otherScopedEnum);
                        const std::string convertedPromoted = SpaceshipEnumPromotedName(compiler, convertedName);
                        const std::string otherPromoted = SpaceshipEnumPromotedName(compiler, otherScalar);
                        if (!convertedEnum.empty() || !otherEnum.empty())
                        {
                            const std::string lhsScalar = convertedPromoted.empty() ? convertedName : convertedPromoted;
                            const std::string rhsScalar = otherPromoted.empty() ? otherScalar : otherPromoted;
                            const bool bothEnums = !convertedEnum.empty() && !otherEnum.empty();
                            const bool sameEnum = bothEnums && convertedEnum == otherEnum;
                            const bool scopedEnum = convertedScopedEnum || otherScopedEnum;
                            const bool fixedEnumConstantOperand = SpaceshipFixedEnumConstantOperand(
                                compiler, convertedName, otherScalar, other, false);
                            const bool compatible = scopedEnum ? sameEnum
                                : ((!bothEnums || sameEnum)
                                    && (SpaceshipEnumScalarCompatible(compiler, lhsScalar, rhsScalar,
                                            convertedName, otherScalar)
                                        || fixedEnumConstantOperand));
                            if (!compatible)
                            {
                                const std::string leftName = convertLeft ? convertedName : otherScalar;
                                const std::string rightName = convertLeft ? otherScalar : convertedName;
                                LogErrorContext(ctx, std::format(
                                    "invalid operands to '<=>': '{}' and '{}'", leftName, rightName));
                                return nullptr;
                            }
                            if (scopedEnum)
                            {
                                convertedName = convertedEnum;
                                // SPENUM3: a scoped enum compares at its backing type (F2: unsigned stays unsigned).
                                target.TypeName = ScopedEnumBackingName(compiler, convertedEnum).empty()
                                    ? convertedEnum : ScopedEnumBackingName(compiler, convertedEnum);
                            }
                            else
                            {
                                convertedName = lhsScalar;
                                target.TypeName = lhsScalar;
                            }
                        }
                        if ((convertedName == "bool") != (otherScalar == "bool"))
                        {
                            // Source order: the left operand's type first.
                            const std::string leftName = convertLeft ? convertedName : otherScalar;
                            const std::string rightName = convertLeft ? otherScalar : convertedName;
                            LogErrorContext(ctx, std::format(
                                "invalid operands to '<=>': '{}' and '{}'", leftName, rightName));
                            return nullptr;
                        }
                        LLVMBackend::TypeAndValue selectedType = target;
                        if (unsignedNarrowEnumResult
                            && SpaceshipEnumTypeName(compiler, otherScalar,
                                isScopedEnumConversionResult(otherScalar)).empty()
                            && otherUnsigned && other->getType()->isIntegerTy()
                            && other->getType()->getIntegerBitWidth() >= 32)
                            selectedType.TypeName = "u32";
                        (convertLeft ? spaceshipPointerOperand_ : spaceshipPointerRightOperand_)
                            .emplace(converted, selectedType);
                        return nullptr;
                    }
                    const bool convertedUnsigned = target.IsUnsignedInteger() != -1;
                    llvm::Value* builtinResult = convertLeft
                        ? compiler->CreateOperation(op, converted, other, convertedUnsigned, otherUnsigned)
                        : compiler->CreateOperation(op, other, converted, otherUnsigned, convertedUnsigned);
                    LLVMBackend::TypeAndValue builtinResultType;
                    if (builtinResult != nullptr)
                    {
                        if (builtinResult->getType()->isIntegerTy(1))
                            builtinResultType.TypeName = "bool";
                        else
                        {
                            const std::string leftScalar = convertLeft ? target.TypeName : targetName;
                            const std::string rightScalar = convertLeft ? targetName : target.TypeName;
                            builtinResultType.TypeName = (op == "<<" || op == ">>")
                                ? ScalarArithmeticResultName(compiler, leftScalar, {}, builtinResult->getType())
                                : ScalarArithmeticResultName(compiler, leftScalar, rightScalar,
                                                             builtinResult->getType());
                            if (builtinResultType.TypeName.empty() && builtinResult->getType()->isIntegerTy())
                            {
                                const unsigned leftBits = BinaryOperandBits(convertLeft ? converted : other);
                                const unsigned rightBits = BinaryOperandBits(convertLeft ? other : converted);
                                const bool resultUnsigned = (op == "<<" || op == ">>")
                                    ? leftBits >= 32 && (convertLeft ? convertedUnsigned : otherUnsigned)
                                    : BinaryJoinIsUnsigned(
                                        convertLeft ? convertedUnsigned : otherUnsigned, leftBits,
                                        convertLeft ? otherUnsigned : convertedUnsigned, rightBits);
                                const unsigned bits = builtinResult->getType()->getIntegerBitWidth();
                                builtinResultType.TypeName = bits > 64
                                    ? (resultUnsigned ? "u128" : "i128")
                                    : bits > 32 ? (resultUnsigned ? "u64" : "i64")
                                    : (resultUnsigned ? "u32" : "int");
                            }
                        }
                    }
                    compiler->lastCallReturnType = builtinResultType;
                    compiler->lastCallReturnsOwned = false;
                    compiler->lastOwningResult = false;
                    return builtinResult;
                };
                /*
                 * Both operands C++ records and clang not asked: the right one takes its single
                 * primitive conversion, then the left meets that scalar in trySide.
                 */
                // SPINT r2: the scalar (non-pointer) conversion results of a C++ class, decided from types only.
                auto primitiveConversionNames = [&](const std::string& name) -> std::vector<std::string> {
                    std::vector<std::string> primitives;
                    if (!compiler->IsCxxRecord(name)) return primitives;
                    compiler->EnsureCxxConversionOperatorsProjected(name);
                    const auto* info = compiler->GetCxxClassInfo(name);
                    if (info == nullptr) return primitives;
                    for (const auto& method : info->directMethods)
                        if (method.spellable && method.raw.isConversion && !method.raw.isExplicit
                            && !method.raw.isDeleted && method.raw.bindRefusal.empty()
                            && spaceshipResultScalar(method)
                            && (!method.ret.Pointer || method.raw.retType.ends_with('&')))
                            primitives.push_back(method.ret.TypeName);
                    return primitives;
                };
                auto convertRecordOperand = [&](llvm::Value* value, const std::string& name,
                                                bool isRvalue)
                    -> std::pair<llvm::Value*, std::string> {
                    if (value == nullptr || !value->getType()->isStructTy()
                        || !compiler->IsCxxRecord(name))
                        return {nullptr, std::string()};
                    const auto primitives = primitiveConversionNames(name);
                    if (primitives.size() != 1) return {nullptr, std::string()};
                    LLVMBackend::TypeAndValue target;
                    target.TypeName = SpaceshipEnumPromotedName(compiler, primitives.front()).empty()
                        ? primitives.front() : SpaceshipEnumPromotedName(compiler, primitives.front());
                    LLVMBackend::NamedVariable source;
                    source.IsRvalue = isRvalue;
                    source.TypeAndValue.TypeName = name;
                    source.Storage = compiler->StorageOfLoadedCxxObject(value);
                    SpaceshipScopedEnumOpen scopedOpen(compiler, op == "<=>");
                    llvm::Value* converted = compiler->ConvertViaImplicitConversionOperator(
                        value, target, isRvalue ? &source : nullptr);
                    return {converted, primitives.front()};
                };
                llvm::Value* scalarRight = rvalue;
                std::string scalarRightName = rhsTypeName;
                if (op != "<=>" && compiler->IsCxxRecord(lhsTypeName) && compiler->IsCxxRecord(rhsTypeName))
                {
                    /*
                     * Both operands C++ records: user operators and the built-in through the
                     * conversions rank together, so clang resolves `p0 OP p1` and its choice
                     * (or ambiguity) is the answer; each operand converts exactly as clang does.
                     */
                    adlClangRefusal.clear();
                    adlClangAmbiguous = false;
                    if (llvm::Value* decided = tryFreeOperator(true, true)) return decided;
                    // Ambiguity was already reported by the ADL request; other refusals keep CFlat's text.
                    if (adlClangAmbiguous) return nullptr;
                    if (auto [converted, name] = convertRecordOperand(rvalue, rhsTypeName, rhsIsRvalue);
                        converted != nullptr)
                    {
                        scalarRight = converted;
                        scalarRightName = name;
                    }
                }
                if (llvm::Value* converted = trySide(lvalue, scalarRight, lhsTypeName,
                                                     scalarRightName, true, lhsIsRvalue))
                    return converted;
                if (llvm::Value* converted = trySide(rvalue, lvalue, rhsTypeName,
                                                     lhsTypeName, false, rhsIsRvalue))
                    return converted;
                if (spaceshipScalar && (spaceshipPointerOperand_ || spaceshipPointerRightOperand_))
                    return nullptr;
                auto tryPointerBuiltinConversion = [&]() -> llvm::Value* {
                    const bool spaceshipOp = op == "<=>";
                    const bool comparisonOp = IsComparisonOperatorText(op) && !spaceshipOp;
                    if (op != "+" && op != "-" && !comparisonOp && !spaceshipOp) return nullptr;
                    const bool classOnLeft = !lhsTypeName.empty()
                        && (compiler->IsCxxRecord(lhsTypeName)
                            || compiler->generatedCxxRecords_.count(lhsTypeName) != 0);
                    const bool classOnRight = !rhsTypeName.empty()
                        && (compiler->IsCxxRecord(rhsTypeName)
                            || compiler->generatedCxxRecords_.count(rhsTypeName) != 0);
                    if (!classOnLeft && !classOnRight) return nullptr;
                    const bool twoClassOperands = classOnLeft && classOnRight;
                    if (twoClassOperands && !spaceshipOp) return nullptr;
                    llvm::Value* classValue = classOnLeft ? lvalue : rvalue;
                    llvm::Value* other = classOnLeft ? rvalue : lvalue;
                    const std::string& className = classOnLeft ? lhsTypeName : rhsTypeName;
                    std::string otherName = classOnLeft ? rhsTypeName : lhsTypeName;
                    int otherDepth = classOnLeft ? rhsPointerDepth : lhsPointerDepth;
                    bool otherPointeeConst = classOnLeft ? rhsCxxPointeeConst : lhsCxxPointeeConst;
                    // A raw string literal operand carries no type name: it is a `const char*`.
                    if (auto* literal = llvm::dyn_cast_or_null<llvm::Constant>(classOnLeft ? rvalue : lvalue);
                        otherName.empty() && literal != nullptr
                        && compiler->stringLiteralLenByPtr.count(literal) != 0)
                    {
                        otherName = "char";
                        otherDepth = 1;
                        otherPointeeConst = true;
                    }
                    const bool classIsRvalue = classOnLeft ? lhsIsRvalue : rhsIsRvalue;
                    if (classValue == nullptr || other == nullptr
                        || (!twoClassOperands && !other->getType()->isPointerTy()
                            && !other->getType()->isIntegerTy()))
                        return nullptr;

                    struct BuiltinConversionTargets
                    {
                        std::vector<LLVMBackend::TypeAndValue> pointers;
                        std::vector<LLVMBackend::TypeAndValue> integers;
                        std::vector<std::string> integerNames;
                        bool floating = false;
                    };
                    auto collectBuiltinConversionTargets = [&](const std::string& sourceName) {
                        BuiltinConversionTargets targets;
                        compiler->EnsureCxxConversionOperatorsProjected(sourceName);
                        const auto* classInfo = compiler->GetCxxClassInfo(sourceName);
                        if (classInfo == nullptr) return targets;
                        for (const auto& method : classInfo->directMethods)
                        {
                            if (!method.spellable || !method.raw.isConversion || method.raw.isExplicit
                                || method.raw.isDeleted || !method.raw.bindRefusal.empty()
                                || method.raw.retType.ends_with('&'))
                                continue;
                            auto target = method.ret;
                            if (!compiler->MapCTypeToTypeAndValue(method.raw.retType, target, true))
                                continue;
                            // directMethods drop the pointee const the operator's overload entry carries.
                            target.ConstMask |= CxxSpellingPointeeConstMask(method.raw.retType,
                                                                            target.ValuePointerDepth());
                            target.IsCxxPointeeVolatile = CxxSpellingHasVolatileTarget(method.raw.retType);
                            target.CxxVolatileMask = CxxSpellingVolatileMask(method.raw.retType);
                            if (target.ValuePointerDepth() > 0 && !target.IsArrayView
                                && !target.IsFunctionPointer && !target.IsInterfacePointer)
                                targets.pointers.push_back(target);
                            else if (target.IsPrimitive() && !target.Pointer && !target.ElemPointer)
                            {
                                auto scalar = target;
                                auto* scalarType = compiler->GetType(scalar);
                                if (scalarType != nullptr && scalarType->isIntegerTy())
                                {
                                    targets.integers.push_back(target);
                                    targets.integerNames.push_back(method.raw.name);
                                }
                                else if (scalarType != nullptr && scalarType->isFloatingPointTy())
                                    targets.floating = true;
                            }
                        }
                        return targets;
                    };
                    BuiltinConversionTargets selectedTargets = collectBuiltinConversionTargets(className);
                    auto& pointerTargets = selectedTargets.pointers;
                    auto& integerTargets = selectedTargets.integers;
                    auto& integerTargetNames = selectedTargets.integerNames;
                    bool floatingTarget = selectedTargets.floating;

                    LLVMBackend::NamedVariable source;
                    source.IsRvalue = classIsRvalue;
                    source.TypeAndValue.TypeName = className;
                    source.BaseType = classValue->getType();
                    source.Storage = compiler->StorageOfLoadedCxxObject(classValue);
                    auto convert = [&](const LLVMBackend::TypeAndValue& target) -> llvm::Value* {
                        return compiler->ConvertViaImplicitConversionOperator(
                            classValue, target, classIsRvalue ? &source : nullptr);
                    };
                    auto setResultType = [&](const LLVMBackend::TypeAndValue& type) {
                        compiler->lastCallReturnType = type;
                        compiler->lastCallReturnsOwned = false;
                        compiler->lastOwningResult = false;
                    };
                    /*
                     * [expr.add]: `T** - U**` needs the same object type below the top pointee level
                     * (`int**` - `int* const*` is fine, `int**` - `const int**` is not).
                     */
                    auto sameInnerQualification = [&](const LLVMBackend::TypeAndValue& pointerType) {
                        const int depth = pointerType.ValuePointerDepth();
                        if (depth < 2) return true;
                        const uint32_t inner = LLVMBackend::TypeAndValue::ConstBitsBelow(depth) & ~1u;
                        const uint32_t otherVolatileMask = classOnLeft
                            ? rhsCxxVolatileMask : lhsCxxVolatileMask;
                        // ICP4: similar pointers always have a composite type for a comparison, in either
                        // direction (`const int**` == `int**`); the pointee cv ranking below picks the target.
                        if (comparisonOp || spaceshipOp) return true;
                        if ((pointerType.CxxVolatileMask & inner) != (otherVolatileMask & inner))
                            return false;
                        std::string otherConstName;
                        return (compiler->DeclaredPointeeConstLevels(pointerType) & inner)
                            == (compiler->ValueConstLevels(other, otherConstName) & inner);
                    };
                    auto compatiblePointee = [&](const LLVMBackend::TypeAndValue& pointerType) {
                        if (!other->getType()->isPointerTy() || otherName.empty()
                            || pointerType.TypeName.empty()
                            || (pointerType.ValuePointerDepth() == 1
                                && CanonicalPrimitiveTypeName(
                                    compiler->ResolveTypeAlias(pointerType.TypeName)) == "void"))
                            return false;
                        return CanonicalPrimitiveTypeName(
                                   compiler->ResolveTypeAlias(pointerType.TypeName))
                            == CanonicalPrimitiveTypeName(
                                   compiler->ResolveTypeAlias(otherName))
                            && pointerType.ValuePointerDepth() == std::max(1, otherDepth)
                            && sameInnerQualification(pointerType);
                    };
                    /*
                     * clang's pointer conversion choice for `T*` operators. 4: identical pointee cv;
                     * 3: target drops qualifiers (arg identity, qualification on the class result); 2: the
                     * operand gains qualifiers; 1: `void*` (any object pointer); 0: no. Pointee cv as a
                     * set: bit 0 const, bit 1 volatile.
                     */
                    auto pointeeCv = [&](const LLVMBackend::TypeAndValue& pointerType) -> int {
                        const bool pointeeVolatile = (pointerType.CxxVolatileMask & 1u) != 0
                            || (pointerType.IsCxxPointeeVolatile && pointerType.ValuePointerDepth() == 1);
                        return ((pointerType.ConstMask & LLVMBackend::TypeAndValue::ConstBitAt(0)) != 0 ? 1 : 0)
                            | (pointeeVolatile ? 2 : 0);
                    };
                    // The operand's own pointee cv: const as recorded, volatile from its volatile mask.
                    const int otherCv = (otherPointeeConst ? 1 : 0)
                        | (((classOnLeft ? rhsCxxVolatileMask : lhsCxxVolatileMask) & 1u) != 0 ? 2 : 0);
                    auto pointeeRank = [&](const LLVMBackend::TypeAndValue& pointerType) -> int {
                        if (!other->getType()->isPointerTy() || otherName.empty()
                            || pointerType.TypeName.empty())
                            return 0;
                        const std::string targetName = CanonicalPrimitiveTypeName(
                            compiler->ResolveTypeAlias(pointerType.TypeName));
                        const std::string otherCanon = CanonicalPrimitiveTypeName(
                            compiler->ResolveTypeAlias(otherName));
                        const bool compositeVoid = (comparisonOp || spaceshipOp)
                            && ((targetName == "void" && pointerType.ValuePointerDepth() == 1
                                 && otherCanon != "void" && otherDepth > 0)
                                || (targetName != "void" && otherCanon == "void"
                                    && otherDepth == 1 && pointerType.ValuePointerDepth() > 0));
                        if (pointerType.ValuePointerDepth() != std::max(1, otherDepth) && !compositeVoid)
                            return 0;
                        if (!sameInnerQualification(pointerType)) return 0;
                        if (targetName == "void" && otherCanon != "void" && pointerType.ValuePointerDepth() == 1)
                            return 1;
                        // Any data pointer converts to the comparison's composite void* type.
                        // This is the lowest tier, so an exact void* conversion of the class wins.
                        if ((comparisonOp || spaceshipOp) && targetName != "void"
                            && otherCanon == "void" && otherDepth == 1)
                            return 1;
                        if (targetName != otherCanon) return 0;
                        const int targetCv = pointeeCv(pointerType);
                        if (targetCv == otherCv) return 4;
                        return (targetCv & ~otherCv) == 0 ? 3 : 2;
                    };
                    if (twoClassOperands)
                    {
                        BuiltinConversionTargets rightTargets = collectBuiltinConversionTargets(rhsTypeName);
                        struct PointerPairCandidate
                        {
                            const LLVMBackend::TypeAndValue* leftTarget;
                            const LLVMBackend::TypeAndValue* rightTarget;
                            LLVMBackend::TypeAndValue composite;
                            int leftRank;
                            int rightRank;
                        };
                        std::vector<PointerPairCandidate> candidates;
                        auto sameTarget = [&](const LLVMBackend::TypeAndValue& leftTarget,
                                              const LLVMBackend::TypeAndValue& rightTarget) {
                            return CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(leftTarget.TypeName))
                                    == CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(rightTarget.TypeName))
                                && leftTarget.ValuePointerDepth() == rightTarget.ValuePointerDepth()
                                && leftTarget.ConstMask == rightTarget.ConstMask
                                && leftTarget.CxxVolatileMask == rightTarget.CxxVolatileMask
                                && leftTarget.IsFunctionPointer == rightTarget.IsFunctionPointer;
                        };
                        auto compositePointer = [&](const LLVMBackend::TypeAndValue& leftTarget,
                                                    const LLVMBackend::TypeAndValue& rightTarget)
                            -> std::optional<std::pair<LLVMBackend::TypeAndValue, std::pair<int, int>>> {
                            const int leftDepth = leftTarget.ValuePointerDepth();
                            const int rightDepth = rightTarget.ValuePointerDepth();
                            const std::string leftBase = CanonicalPrimitiveTypeName(
                                compiler->ResolveTypeAlias(leftTarget.TypeName));
                            const std::string rightBase = CanonicalPrimitiveTypeName(
                                compiler->ResolveTypeAlias(rightTarget.TypeName));
                            if (leftDepth < 1 || rightDepth < 1 || leftTarget.IsFunctionPointer
                                || rightTarget.IsFunctionPointer || leftTarget.IsInterfacePointer
                                || rightTarget.IsInterfacePointer || leftTarget.IsArrayView || rightTarget.IsArrayView)
                                return std::nullopt;
                            const uint32_t firstConst = LLVMBackend::TypeAndValue::ConstBitAt(0);
                            const uint32_t leftVolatile = leftTarget.CxxVolatileMask & 1u;
                            const uint32_t rightVolatile = rightTarget.CxxVolatileMask & 1u;
                            const uint32_t commonConst = (leftTarget.ConstMask | rightTarget.ConstMask) & firstConst;
                            const uint32_t commonVolatile = leftVolatile | rightVolatile;
                            LLVMBackend::TypeAndValue common;
                            int leftRank = 0;
                            int rightRank = 0;
                            if (leftBase == rightBase && leftDepth == rightDepth)
                            {
                                const uint32_t inner = LLVMBackend::TypeAndValue::ConstBitsBelow(leftDepth) & ~1u;
                                if ((leftTarget.ConstMask & inner) != (rightTarget.ConstMask & inner)
                                    || (leftTarget.CxxVolatileMask & inner)
                                        != (rightTarget.CxxVolatileMask & inner))
                                    return std::nullopt;
                                common = leftTarget;
                                common.ConstMask |= rightTarget.ConstMask;
                                common.CxxVolatileMask |= rightTarget.CxxVolatileMask;
                                common.IsCxxPointeeVolatile = leftTarget.IsCxxPointeeVolatile
                                    || rightTarget.IsCxxPointeeVolatile;
                                common.Pointer = true;
                                common.PointerDepth = leftDepth;
                                common.ElemPointer = leftDepth > 1;
                                leftRank = leftTarget.ConstMask == common.ConstMask
                                        && leftTarget.CxxVolatileMask == common.CxxVolatileMask ? 4 : 3;
                                rightRank = rightTarget.ConstMask == common.ConstMask
                                        && rightTarget.CxxVolatileMask == common.CxxVolatileMask ? 4 : 3;
                            }
                            else if ((leftBase == "void" && leftDepth == 1)
                                     || (rightBase == "void" && rightDepth == 1))
                            {
                                common.TypeName = "void";
                                common.Pointer = true;
                                common.PointerDepth = 1;
                                common.ConstMask = commonConst;
                                common.CxxVolatileMask = commonVolatile;
                                common.IsCxxPointeeVolatile = commonVolatile != 0;
                                leftRank = leftBase == "void" && leftDepth == 1
                                    ? ((leftTarget.ConstMask & firstConst) == commonConst
                                        && leftVolatile == commonVolatile ? 4 : 3) : 1;
                                rightRank = rightBase == "void" && rightDepth == 1
                                    ? ((rightTarget.ConstMask & firstConst) == commonConst
                                        && rightVolatile == commonVolatile ? 4 : 3) : 1;
                            }
                            else return std::nullopt;
                            return std::pair{common, std::pair{leftRank, rightRank}};
                        };
                        for (const auto& leftTarget : pointerTargets)
                            for (const auto& rightTarget : rightTargets.pointers)
                            {
                                auto composite = compositePointer(leftTarget, rightTarget);
                                if (!composite) continue;
                                const bool duplicate = std::any_of(candidates.begin(), candidates.end(),
                                    [&](const PointerPairCandidate& candidate) {
                                        return sameTarget(*candidate.leftTarget, leftTarget)
                                            && sameTarget(*candidate.rightTarget, rightTarget)
                                            && candidate.composite.TypeName == composite->first.TypeName
                                            && candidate.composite.ValuePointerDepth()
                                                == composite->first.ValuePointerDepth();
                                    });
                                if (!duplicate)
                                    candidates.push_back({&leftTarget, &rightTarget, composite->first,
                                        composite->second.first, composite->second.second});
                            }
                        const PointerPairCandidate* selected = nullptr;
                        int minimalCount = 0;
                        for (const auto& candidate : candidates)
                        {
                            const bool dominated = std::any_of(candidates.begin(), candidates.end(),
                                [&](const PointerPairCandidate& rival) {
                                    return rival.leftRank >= candidate.leftRank
                                        && rival.rightRank >= candidate.rightRank
                                        && (rival.leftRank > candidate.leftRank
                                            || rival.rightRank > candidate.rightRank);
                                });
                            if (!dominated) { selected = &candidate; ++minimalCount; }
                        }
                        if (minimalCount != 1 || selected == nullptr) return nullptr;
                        const bool deferredSpaceship = spaceshipProbeDepth_ > 0
                            && defaultedSpaceshipFieldDepth_ == 0
                            && reversedPointerProbeDepth_ == 0;
                        if (deferredSpaceship
                            && (spaceshipPointerOperand_ || spaceshipPointerRightOperand_))
                            return nullptr;
                        if (!deferredSpaceship
                            && !OrderingCategoryAvailable(compiler, "std.strong_ordering"))
                            return nullptr;
                        llvm::Value* leftPointer = convert(*selected->leftTarget);
                        LLVMBackend::NamedVariable rightSource;
                        rightSource.IsRvalue = rhsIsRvalue;
                        rightSource.TypeAndValue.TypeName = rhsTypeName;
                        rightSource.BaseType = rvalue->getType();
                        rightSource.Storage = compiler->StorageOfLoadedCxxObject(rvalue);
                        llvm::Value* rightPointer = compiler->ConvertViaImplicitConversionOperator(
                            rvalue, *selected->rightTarget, rhsIsRvalue ? &rightSource : nullptr);
                        if (leftPointer == nullptr || rightPointer == nullptr) return nullptr;
                        if (deferredSpaceship)
                        {
                            spaceshipPointerOperand_.emplace(leftPointer, selected->composite);
                            spaceshipPointerRightOperand_.emplace(rightPointer, selected->composite);
                            return nullptr;
                        }
                        llvm::Value* less = compiler->builder->CreateICmpULT(
                            leftPointer, rightPointer, "spaceship.lt");
                        llvm::Value* greater = compiler->builder->CreateICmpUGT(
                            leftPointer, rightPointer, "spaceship.gt");
                        LLVMBackend::TypeAndValue orderingType;
                        orderingType.TypeName = "std.strong_ordering";
                        orderingType.Rare.mut().DiagnosticTypeName = orderingType.TypeName;
                        setResultType(orderingType);
                        return BuildSpaceshipOrdering(compiler, *compiler->builder, *compiler->context,
                            less, greater, nullptr, orderingType.TypeName);
                    }
                    /*
                     * The built-in candidate `T*` for cv set C (C covers the operand and some target)
                     * ranks by C: a proper cv subset is the better operand conversion, so the unique
                     * minimal C wins and two incomparable ones (const vs volatile) are ambiguous. Within
                     * C the target closest to C converts; two incomparable targets are ambiguous too.
                     */
                    auto bestPointerTarget = [&](int& bestRank) -> const LLVMBackend::TypeAndValue* {
                        bestRank = 0;
                        std::vector<const LLVMBackend::TypeAndValue*> sameBase;
                        const LLVMBackend::TypeAndValue* voidTarget = nullptr;
                        int voidCount = 0;
                        for (const auto& target : pointerTargets)
                        {
                            const int rank = pointeeRank(target);
                            if (rank >= 2) sameBase.push_back(&target);
                            else if (rank == 1) { voidTarget = &target; ++voidCount; }
                        }
                        if (sameBase.empty())
                        {
                            if (voidCount != 1) return nullptr;
                            bestRank = 1;
                            return voidTarget;
                        }
                        auto viable = [&](int cv) {
                            if ((cv & otherCv) != otherCv) return false;
                            for (const auto* target : sameBase)
                                if ((pointeeCv(*target) & ~cv) == 0) return true;
                            return false;
                        };
                        int chosenCv = -1;
                        int minimalCount = 0;
                        for (int cv = 0; cv < 4; ++cv)
                        {
                            if (!viable(cv)) continue;
                            bool minimal = true;
                            for (int sub = 0; sub < 4; ++sub)
                                if (sub != cv && (sub & ~cv) == 0 && viable(sub)) minimal = false;
                            if (minimal) { chosenCv = cv; ++minimalCount; }
                        }
                        if (minimalCount != 1) return nullptr;
                        const LLVMBackend::TypeAndValue* best = nullptr;
                        int closest = 0;
                        for (const auto* target : sameBase)
                        {
                            const int targetCv = pointeeCv(*target);
                            if ((targetCv & ~chosenCv) != 0) continue;
                            bool dominated = false;
                            for (const auto* rival : sameBase)
                            {
                                const int rivalCv = pointeeCv(*rival);
                                if (rivalCv != targetCv && (rivalCv & ~chosenCv) == 0
                                    && (targetCv & ~rivalCv) == 0)
                                    dominated = true;
                            }
                            if (!dominated) { best = target; ++closest; }
                        }
                        if (closest != 1) return nullptr;
                        bestRank = pointeeRank(*best);
                        return best;
                    };
                    auto pointerIndex = [&](llvm::Value* base,
                                            const LLVMBackend::TypeAndValue& pointerType,
                                            llvm::Value* index, bool subtract) -> llvm::Value* {
                        if (base == nullptr || index == nullptr || !base->getType()->isPointerTy())
                            return nullptr;
                        // Only a `void*` steps over void; `void**` steps over pointers.
                        if (pointerType.ValuePointerDepth() == 1
                            && CanonicalPrimitiveTypeName(
                                compiler->ResolveTypeAlias(pointerType.TypeName)) == "void")
                            LogVoidPointerArithmetic(ctx);
                        auto element = pointerType;
                        element.TypeName = compiler->ResolveTypeAlias(element.TypeName);
                        element.Pointer = false;
                        element.PointerDepth = 0;
                        element.ElemPointer = false;
                        element.IsAlias = false;
                        llvm::Type* elementType = pointerType.ValuePointerDepth() > 1
                            ? compiler->builder->getPtrTy() : compiler->GetType(element);
                        if (elementType == nullptr || elementType->isVoidTy())
                            LogVoidPointerArithmetic(ctx);
                        if (index->getType()->isIntegerTy(1))
                            index = compiler->builder->CreateZExt(
                                index, compiler->builder->getInt64Ty(), "bool_index");
                        if (subtract) index = compiler->builder->CreateNeg(index, "neg");
                        return compiler->CreateGEP(elementType, base, index, "ptrarith");
                    };
                    auto pointerDifference = [&](llvm::Value* left, llvm::Value* right,
                                                 const LLVMBackend::TypeAndValue& pointerType)
                        -> llvm::Value* {
                        auto element = pointerType;
                        element.TypeName = compiler->ResolveTypeAlias(element.TypeName);
                        element.Pointer = false;
                        element.PointerDepth = 0;
                        element.ElemPointer = false;
                        element.IsAlias = false;
                        llvm::Type* elementType = pointerType.ValuePointerDepth() > 1
                            ? compiler->builder->getPtrTy() : compiler->GetType(element);
                        if (elementType == nullptr || elementType->isVoidTy())
                            LogVoidPointerArithmetic(ctx);
                        llvm::Type* i64 = compiler->builder->getInt64Ty();
                        llvm::Value* bytes = compiler->builder->CreateSub(
                            compiler->builder->CreatePtrToInt(left, i64),
                            compiler->builder->CreatePtrToInt(right, i64), "ptrdiff");
                        llvm::Value* stride = compiler->GetTypeSizeBytes(elementType);
                        if (stride != nullptr)
                            bytes = compiler->builder->CreateSDiv(bytes, stride, "ptrdiff_elem");
                        setResultType(LLVMBackend::TypeAndValue{
                            .TypeName = PtrdiffTypeName(compiler) });
                        return bytes;
                    };

                    if (comparisonOp || spaceshipOp)
                    {
                        // clang: the `T*` comparison candidate takes the one pointer conversion whose
                        // pointee matches; two matching conversions tie (ambiguous), so refuse.
                        if (!other->getType()->isPointerTy()) return nullptr;
                        int matchRank = 0;
                        const LLVMBackend::TypeAndValue* match = bestPointerTarget(matchRank);
                        if (match == nullptr) return nullptr;
                        // ICP4 r3: a `<=>` probe outside ParseSpaceshipExpression, or a repeat probe, never converts.
                        if (spaceshipOp && (spaceshipProbeDepth_ == 0 || spaceshipPointerOperand_
                                            || spaceshipPointerRightOperand_)) return nullptr;
                        llvm::Value* pointer = convert(*match);
                        if (pointer == nullptr) return nullptr;
                        // ICP4: `<=>` compares the converted pointer in ParseSpaceshipExpression's builtin path.
                        if (spaceshipOp)
                        {
                            if (spaceshipProbeDepth_ > 0)
                                spaceshipPointerOperand_.emplace(pointer, *match);
                            return nullptr;
                        }
                        return classOnLeft ? compiler->CreateOperation(op, pointer, other)
                                           : compiler->CreateOperation(op, other, pointer);
                    }

                    if (other->getType()->isPointerTy())
                    {
                        // clang ranks `T* - T*` against `T* - ptrdiff_t` by pointee cv: identical cv ties.
                        int diffRank = 0;
                        const LLVMBackend::TypeAndValue* diffTarget = op == "-"
                            ? bestPointerTarget(diffRank) : nullptr;
                        if (diffTarget != nullptr && diffRank == 1) diffTarget = nullptr;
                        const bool integerArithmeticCandidate = op == "+" || (op == "-" && !classOnLeft);
                        std::optional<LLVMBackend::TypeAndValue> integerSelected;
                        // The "-" tie with a pointer conversion is logged by the floating check below.
                        if (integerArithmeticCandidate && !integerTargets.empty())
                            integerSelected = SelectCxxPtrdiffIndex(ctx, className, &source,
                                diffTarget == nullptr ? op.c_str() : nullptr);
                        const bool integerCandidate = integerSelected.has_value();
                        const LLVMBackend::TypeAndValue integerTarget = integerSelected.value_or(LLVMBackend::TypeAndValue{});
                        // clang: `ptrdiff_t` ties the pointer pair for a floating scalar too (right class only),
                        // unless the integral pick is exactly ptrdiff_t, which outranks the floating conversion.
                        const bool exactPtrdiffPick = integerCandidate
                            && integerTarget.TypeName == PtrdiffTypeName(compiler);
                        if (diffTarget != nullptr && ((integerCandidate && diffRank >= 3)
                                                      || (floatingTarget && !classOnLeft && !exactPtrdiffPick)))
                            LogErrorContext(ctx, std::format(
                                "use of overloaded operator '{}' is ambiguous", op));
                        if (diffTarget != nullptr && (!integerCandidate || diffRank >= 3))
                        {
                            llvm::Value* pointer = convert(*diffTarget);
                            if (pointer == nullptr) return nullptr;
                            llvm::Value* result = classOnLeft
                                ? pointerDifference(pointer, other, *diffTarget)
                                : pointerDifference(other, pointer, *diffTarget);
                            return result;
                        }
                        if (!integerCandidate) return nullptr;
                        llvm::Value* index = ExtendCxxPtrdiffIndex(ctx, convert(integerTarget), integerTarget);
                        if (index == nullptr) return nullptr;
                        LLVMBackend::TypeAndValue pointerType;
                        pointerType.TypeName = otherName;
                        pointerType.Pointer = true;
                        pointerType.PointerDepth = std::max(1, otherDepth);
                        if (otherPointeeConst && pointerType.PointerDepth == 1)
                            pointerType.ConstMask |= LLVMBackend::TypeAndValue::ConstBitAt(0);
                        llvm::Value* result = classOnLeft
                            ? pointerIndex(other, pointerType, index, false)
                            : pointerIndex(other, pointerType, index, op == "-");
                        if (result != nullptr) setResultType(pointerType);
                        return result;
                    }

                    const bool integerOther = other->getType()->isIntegerTy();
                    const bool pointerArithmetic = integerOther
                        && (op == "+" || (op == "-" && classOnLeft));
                    if (!pointerArithmetic || pointerTargets.size() != 1
                        || !integerTargets.empty())
                        return nullptr;
                    llvm::Value* pointer = convert(pointerTargets.front());
                    if (pointer == nullptr) return nullptr;
                    llvm::Value* result = pointerIndex(pointer, pointerTargets.front(), other,
                                                       op == "-");
                    if (result == nullptr) return nullptr;
                    setResultType(pointerTargets.front());
                    // The conversion's declared levels decide what the result reaches (`int* const*`).
                    return compiler->MarkCastQualification(result, pointerTargets.front(),
                                                           ctx != nullptr ? ctx->getText() : className);
                };
                // SPINT: both class operands for `<=>`: the scalar pick needs the right's single conversion
                // too; a viable pointer candidate as well is ambiguous (clang), so it is refused here.
                // SPINT r2 (F1): viability from types first; a pointer-only side never emits the scalar pick.
                if (scalarProbeOpen() && primitiveConversionNames(lhsTypeName).size() == 1
                    && primitiveConversionNames(rhsTypeName).size() == 1)
                {
                    if (auto [converted, name] = convertRecordOperand(rvalue, rhsTypeName, rhsIsRvalue);
                        converted != nullptr)
                    {
                        trySide(lvalue, converted, lhsTypeName, name, true, lhsIsRvalue);
                        if (spaceshipPointerOperand_)
                        {
                            LLVMBackend::TypeAndValue rightType;
                            // SPENUM: an enum result records its backing type (the scalar the compare uses).
                            rightType.TypeName = SpaceshipEnumPromotedName(compiler, name).empty()
                                ? (ScopedEnumBackingName(compiler, name).empty() ? name
                                    : ScopedEnumBackingName(compiler, name))
                                : SpaceshipEnumPromotedName(compiler, name);
                            auto scalarLeft = spaceshipPointerOperand_;
                            spaceshipPointerOperand_.reset();
                            tryPointerBuiltinConversion();
                            const bool pointerViable = spaceshipPointerOperand_ || spaceshipPointerRightOperand_;
                            spaceshipPointerOperand_ = scalarLeft;
                            spaceshipPointerRightOperand_.reset();
                            if (pointerViable)
                            {
                                spaceshipPointerOperand_.reset();
                                LogErrorContext(ctx, std::format(
                                    "ambiguous built-in '<=>': the pointer and '{}' conversions of both operands are viable",
                                    name));
                                return nullptr;
                            }
                            spaceshipPointerRightOperand_.emplace(converted, rightType);
                            return nullptr;
                        }
                    }
                }
                return tryPointerBuiltinConversion();
            };
            if (conversionOnly) return tryImplicitBuiltinConversion();
            /*
             * A class that may hide an unregistered friend / ADL operator asks clang FIRST: an
             * exact-match friend beats the builtin reached through a user-defined conversion,
             * and clang itself picks that builtin when it is the best candidate. A class that
             * can hide nothing never issues the request (CxxClassMayHaveUnregisteredOperators).
             */
            if (llvm::Value* adl = tryFreeOperator(true)) return adl;
            if (llvm::Value* converted = tryImplicitBuiltinConversion()) return converted;
            if (spaceshipProbeDepth_ > 0
                && (spaceshipPointerOperand_ || spaceshipPointerRightOperand_)) return nullptr;
            if (!reportMissing || typeName.empty()
                || typeName == "__iface_fat_ptr" || typeName == "__closure_fat_ptr")
                return nullptr;
            if (op == "&" || op == "|" || op == "^")
            {
                LogErrorContext(ctx, std::format(
                    "no overload of 'operator{}' matches the given arguments{}.",
                    operatorForDiagnostic, rewrittenCandidateNote));
                return nullptr;
            }
            {
                if (const std::string error = compiler->CxxDeletedOperatorError(typeName, op);
                    !error.empty())
                    LogErrorContext(ctx, withWrittenOperatorRewrite(error));
                std::string shown = SpellType(*compiler,
                    LLVMBackend::TypeAndValue{ .TypeName = typeName });
                if (shown.empty()) shown = typeName;
                if (std::string note = compiler->CxxMemberThroughNonPublicBaseNote(typeName, "operator" + op);
                    !note.empty())
                {
                    LogErrorContext(ctx, withWrittenOperatorRewrite(std::format(
                        "no operator '{}' for type '{}': {}", operatorForDiagnostic, shown, note)));
                    return nullptr;
                }
                LogErrorContext(ctx, std::format(
                    "no operator '{}' for type '{}'{}", operatorForDiagnostic, shown,
                    rewrittenCandidateNote));
            }
            return nullptr;
        };

        if (ty->isPointerTy())
        {
            if ((op == "&&" || op == "||") && isCxxRecordValue(rvalue))
            {
                EnsureOperatorBoolForValue(rvalue);
                if (compiler->HasOperatorBoolForType(rvalue->getType()))
                {
                    adlClangRefusal.clear();
                    if (llvm::Value* adl = tryFreeOperator(true, true))
                    {
                        if (cxxFreeOperatorSelected != nullptr) *cxxFreeOperatorSelected = true;
                        return adl;
                    }
                }
            }
            if (rvalue != nullptr && rvalue->getType()->isIntegerTy()
                && !CxxImportedEnumKey(compiler, rhsTypeName, rhsPointerDepth, rvalue).empty())
                if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
            // An unwrapped left literal against a C++ right operand: its only candidates are the
            // free operators of that operand's namespace, which the struct paths below never see.
            // Nothing bound there -> wrap after all and re-enter, so an operator that stays
            // unmatched keeps the CFlat 'string' diagnostic and its candidate list. This runs
            // BEFORE the pointer-LHS path, which reports a struct RHS as a pointer misuse.
            if (lhsStringLiteral)
            {
                if (adlDecides())
                {
                    if (llvm::Value* adl = tryFreeOperator(true)) return adl;
                }
                else if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
                // `"xy" - c` has no string meaning: the pointer difference through a conversion.
                // ICP4: the literal compares as `const char*` through the class's pointer conversion.
                if (op == "-" || IsComparisonOperatorText(op))
                    if (llvm::Value* converted = reportNoOperator(rhsTypeName, true)) return converted;
                if (spaceshipProbeDepth_ > 0
                    && (spaceshipPointerOperand_ || spaceshipPointerRightOperand_)) return nullptr;
                overloadOperandDecay_ = decayHint;
                return TryBinaryOperatorOverload(
                    compiler->WrapStringLiteralAsString(lvalue), op, rvalue, ctx, lhsElemType,
                    rhsPointerDepth, rhsElemPointer, lhsStorage, rhsStorage, reportMissing,
                    allowReversed, lhsIsRvalue, rhsIsRvalue, lhsTypeName, rhsTypeName,
                    lhsPointerDepth, lhsElemPointer,
                    {}, {}, false, {}, {}, false, {}, {}, rhsCxxPointeeConst, lhsArithIdentity, rhsArithIdentity, rhsExplicitMove, lhsExplicitMove,
                    lhsCxxNullptrT, rhsCxxNullptrT, lhsMaterializedPrvalue,
                    lhsCxxPointeeConst, lhsObjectCv, rhsObjectCv, false, false, nullptr, nullptr,
                    nullptr, nullptr, {}, nullptr, {}, lhsCxxVolatileMask, rhsCxxVolatileMask);
            }
            bool triedCxxComparisonRewrites = false;
            if (isCxxRecordValue(rvalue))
            {
                if (adlDecides())
                {
                    if (llvm::Value* adl = tryFreeOperator(true)) return adl;
                }
                else if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
                if (IsComparisonOperatorText(op))
                {
                    triedCxxComparisonRewrites = true;
                    {
                        // A failed rewrite stays silent: TryPointerLhsOperatorOverload below names it.
                        RewriteDepthScope quietRewrites(reversedPointerProbeDepth_);
                        if (llvm::Value* rewritten = tryRewrites()) return rewritten;
                    }
                    /*
                     * ICP3: no user or rewritten candidate took `p < t`, so clang's built-in
                     * `bool operator<(T*, T*)` decides, reached through the class's pointer conversion.
                     */
                    if (op == "<" || op == "<=" || op == ">" || op == ">=")
                        if (llvm::Value* converted = reportNoOperator(rhsTypeName, true))
                            return converted;
                }
            }
            // ICP4: `p <=> t` compares through the class's selected pointer conversion (ParseSpaceshipExpression).
            if (op == "<=>" && isCxxRecordValue(rvalue))
            {
                reportNoOperator(rhsTypeName, true);
                if (spaceshipProbeDepth_ > 0
                    && (spaceshipPointerOperand_ || spaceshipPointerRightOperand_)) return nullptr;
            }
            if (auto* bound = TryPointerLhsOperatorOverload(lvalue, op, rvalue, ctx, lhsElemType))
                return bound;
            // `p + c` / `p - c`: the class operand may reach pointer arithmetic through a conversion.
            if ((op == "+" || op == "-") && isCxxRecordValue(rvalue))
                if (llvm::Value* converted = reportNoOperator(rhsTypeName, true)) return converted;
            if (!triedCxxComparisonRewrites)
                if (llvm::Value* rewritten = tryRewrites()) return rewritten;
            if (cxxOperatorRewriteDepth_ == 0 && IsComparisonOperatorText(op) && rvalue != nullptr
                && rvalue->getType()->isIntegerTy()
                && !CxxImportedEnumKey(compiler, rhsTypeName, rhsPointerDepth, rvalue).empty())
                LogErrorContext(ctx, std::format(
                    "no viable C++ operator '{}' for imported enum and pointer operands",
                    "operator" + op));
            return nullptr;
        }

        if (!ty->isStructTy())
        {
            if (llvm::Value* exact = tryClangForCxx20CandidateSet())
            {
                RecordFileScopeIntegerCppOperatorSelection();
                if (cxxFreeOperatorSelected != nullptr) *cxxFreeOperatorSelected = true;
                return exact;
            }
            if ((op == "&&" || op == "||") && isCxxRecordValue(rvalue))
            {
                EnsureOperatorBoolForValue(rvalue);
                if (compiler->HasOperatorBoolForType(rvalue->getType()))
                {
                    adlClangRefusal.clear();
                    if (llvm::Value* adl = tryFreeOperator(true, true))
                    {
                        if (cxxFreeOperatorSelected != nullptr) *cxxFreeOperatorSelected = true;
                        return adl;
                    }
                }
            }
            if (mixedFriendOperands())
                if (llvm::Value* adl = tryFreeOperator(true))
                {
                    RecordFileScopeIntegerCppOperatorSelection();
                    if (cxxFreeOperatorSelected != nullptr) *cxxFreeOperatorSelected = true;
                    return adl;
                }
            llvm::Value* freeResult = tryFreeOperator();
            if (freeResult != nullptr)
            {
                RecordFileScopeIntegerCppOperatorSelection();
                if (cxxFreeOperatorSelected != nullptr) *cxxFreeOperatorSelected = true;
                return freeResult;
            }
            if (cxxCompoundStrictLookup && !lvalue->getType()->isStructTy()
                && isCxxRecordValue(rvalue))
            {
                adlClangRefusal.clear();
                if (llvm::Value* clangResult = tryFreeOperator(true, true)) return clangResult;
                return relayCxxCompoundRefusal();
            }
            // A scalar left operand still reaches a class operator through the C++20 reversed
            // candidate: `5 == ops` selects the member `operator==(int)` with swapped operands.
            if (llvm::Value* rewritten = tryRewrites()) return rewritten;
            if (cxxOperatorRewriteDepth_ == 0 && IsComparisonOperatorText(op) && rvalue != nullptr
                && rvalue->getType()->isPointerTy()
                && !CxxImportedEnumKey(compiler, lhsTypeName, lhsPointerDepth, lvalue).empty())
                LogErrorContext(ctx, std::format(
                    "no viable C++ operator '{}' for imported enum and pointer operands",
                    "operator" + op));
            if (rvalue != nullptr && rvalue->getType()->isStructTy())
            {
                auto* rhsStruct = llvm::cast<llvm::StructType>(rvalue->getType());
                if (!rhsStruct->isLiteral() && rhsStruct->hasName())
                    return reportNoOperator(rhsStruct->getName().str());
            }
            return nullptr;
        }
        auto* structTy = llvm::cast<llvm::StructType>(ty);
        if (structTy->isLiteral() || !structTy->hasName()) return nullptr;
        std::string typeName = structTy->getName().str();
        // Fat-ptr types compare by extracted field - let CreateOperation handle it.
        if (typeName == "__iface_fat_ptr" || typeName == "__closure_fat_ptr") return nullptr;

        std::string opName = "operator" + op;
        bool triedCandidateSetBeforeMemberTemplate = false;
        if (compiler->IsCxxRecord(typeName)
            && compiler->HasCxxFunctionTemplateMember(typeName, opName))
        {
            LLVMBackend::NamedVariable receiver;
            receiver.Primary = lhsStorage != nullptr ? lhsStorage : lvalue;
            receiver.Storage = receiver.Primary;
            receiver.BaseType = receiver.Primary->getType();
            receiver.TypeAndValue.TypeName = typeName;
            receiver.TypeAndValue.Pointer = true;
            receiver.IsRvalue = lhsIsRvalue;
            LLVMBackend::NamedVariable operand;
            operand.Primary = rvalue;
            operand.Storage = rhsStorage;
            operand.BaseType = rvalue != nullptr ? rvalue->getType() : nullptr;
            operand.TypeAndValue.TypeName = rhsTypeName;
            operand.IsRvalue = rhsIsRvalue;
            operand.IsExplicitMove = rhsExplicitMove;
            operand.CxxLvalueKind = rhsOperandCategory();
            operand.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::BitfieldStorage, rhsBitfieldStorage);
            // A pointer operand deduces `T*&` / `T*` from its pointee, as a named call argument does.
            if (rhsPointerDepth >= 1 && rvalue != nullptr && rvalue->getType()->isPointerTy())
            {
                operand.TypeAndValue.Pointer = true;
                operand.TypeAndValue.PointerDepth = rhsPointerDepth;
                operand.TypeAndValue.ElemPointer = rhsElemPointer;
                operand.TypeAndValue.SetPointeeConstBit(rhsCxxPointeeConst);
            }
            std::vector<LLVMBackend::NamedVariable> templateArguments = { receiver, operand };
            std::string registeredName, templateError;
            if (HasCxxFreeOperatorForLeftClass(typeName, opName))
            {
                triedCandidateSetBeforeMemberTemplate = true;
                adlClangRefusal.clear();
                if (llvm::Value* resolved = tryClangForCxx20CandidateSet()) return resolved;
                if (adlClangAmbiguous) return nullptr;
                if (!adlClangRefusal.empty())
                {
                    logAdlClangRefusal(ctx);
                    return nullptr;
                }
            }
            // Clang refusing the member call itself (a selected body, an ambiguity) is the answer;
            // no viable candidate at the request leaves the non-template members to CFlat.
            if (!compiler->RequestCxxFunctionTemplate(opName, typeName, {}, templateArguments,
                    {}, registeredName, templateError)
                && compiler->LastCxxRequestClangRejected() && !templateError.empty()
                && !compiler->LastCxxRequestNoViableAtRequest())
            {
                const std::string diagnostic = templateError.starts_with("clang: ")
                    ? templateError : "clang: " + templateError;
                LogErrorContext(ctx, withWrittenOperatorRewrite(diagnostic));
                return nullptr;
            }
            if (!deferredCompoundTemplateRefusal.empty())
            {
                LogErrorContext(ctx, deferredCompoundTemplateRefusal);
                return nullptr;
            }
        }

        if (!triedCandidateSetBeforeMemberTemplate)
            if (llvm::Value* exact = tryClangForCxx20CandidateSet()) return exact;

        auto isReceiverCandidate = [&](const LLVMBackend::FunctionSymbol& candidate) {
            const bool cxxFree = isFreeCxxCandidate(candidate);
            return candidate.SourceName == opName && !cxxFree;
        };
        if ((op == "+=" || op == "-=" || op == "*=" || op == "/=" || op == "%="
             || op == "<<=" || op == ">>=" || op == "&=" || op == "|=" || op == "^=")
            && compiler->IsCxxRecord(typeName)
            && !HasOperatorOverloadForFirstParam(opName, typeName))
            if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
        if (compiler->IsCxxRecord(typeName))
            compiler->EnsureCxxMemberProjected(typeName, opName);
        if (compiler->IsCxxRecord(rhsTypeName))
            compiler->EnsureCxxMemberProjected(rhsTypeName, opName);
        if (compiler->IsCxxRecord(typeName))
            compiler->TryBindRefusedCxxBaseMember(typeName, opName);
        auto isMutableReferenceParam = [&](const LLVMBackend::FunctionSymbol& candidate,
                                           size_t index) {
            if (!candidate.IsCxx) return false;
            auto rawIt = compiler->cxxFunctionSignatures_.find(candidate.SourceName);
            if (rawIt != compiler->cxxFunctionSignatures_.end())
                for (const auto& raw : rawIt->second)
                    if (raw.linkageName == candidate.UniqueName
                        && index < raw.paramSpellings.size())
                    {
                        const auto& spelling = raw.paramSpellings[index];
                        return spelling.find('&') != std::string::npos
                            && spelling.find("&&") == std::string::npos
                            && spelling.find("const") == std::string::npos;
                    }
            return index < candidate.Parameters.size()
                && candidate.Parameters[index].IsAlias
                && !candidate.Parameters[index].CxxConstRef()
                && !candidate.Parameters[index].IsRvalueRef
                && !candidate.Parameters[index].IsCxxRefToPointer;
        };
        /*
         * `c OP s` for a C++ class c with an implicit scalar conversion and a C++ free (c, arithmetic)
         * operator: the built-in `OP(int, ...)` through the conversion competes. When no free operator
         * ranks with the built-in on the scalar, clang decides (ambiguous -> refused, never a fallback).
         */
        auto cxxFreeScalarRelationalNeedsClang = [&]() -> bool {
            static const std::set<std::string> scalarRelationalOps = { "<", "<=", ">", ">=", "==", "!=" };
            if (!scalarRelationalOps.contains(op) || cxxOperatorRewriteDepth_ > 0 || rvalue == nullptr
                || rvalue->getType()->isStructTy() || rvalue->getType()->isPointerTy()
                || !compiler->IsCxxRecord(typeName)
                || !compiler->HasImplicitScalarConversionOperator(typeName))
                return false;
            std::string rhsIdentity = CxxScalarOperandIdentity(compiler, rhsArithIdentity, rhsTypeName, rvalue);
            if (rhsIdentity.empty() && ctx->children.size() == 3
                && TreeAs<antlr4::tree::TerminalNode>(ctx->children[1]) != nullptr)
                if (auto* rhsCtx = TreeAs<antlr4::ParserRuleContext>(ctx->children[2]))
                    rhsIdentity = CxxLiteralOperandIdentity(rhsCtx);
            const std::string rhsCanon = CxxScalarCanonicalName(rhsIdentity);
            const int builtinRank = CxxScalarBuiltinRank(rhsCanon);
            if (builtinRank < 0) return false;
            bool scalarCandidate = false;
            for (const std::string& source : CxxFreeOperatorSources(typeName, opName))
            {
                if (compiler->cxxFunctionSignatures_.count(source) == 0) continue;
                compiler->TryBindCxxFunction(source);
                auto it = compiler->functionTable.find(source == opName ? "__cxx_free." + opName : source);
                if (it == compiler->functionTable.end()) continue;
                for (const auto& candidate : it->second)
                {
                    if (!candidate.IsCxx || candidate.IsMethod || candidate.Variadic
                        || candidate.SourceName != source || candidate.Parameters.size() != 2
                        || (candidate.Parameters[0].TypeName != typeName
                            && !compiler->IsCxxBaseOf(candidate.Parameters[0].TypeName, typeName)))
                        continue;
                    const auto& right = candidate.Parameters[1];
                    if (right.ElemPointer || right.IsRvalueRef
                        || (right.Pointer && !(right.IsAlias && right.CxxConstRef())))
                        continue;
                    const auto referent = right.IsAlias
                        ? LLVMBackend::ScalarArgumentReferent(right) : right;
                    const std::string paramCanon = CxxScalarCanonicalName(
                        compiler->ResolveTypeAlias(referent.TypeName));
                    if (paramCanon.empty()) continue;
                    if (CxxScalarRank(paramCanon, rhsCanon) <= builtinRank) return false;
                    scalarCandidate = true;
                }
            }
            return scalarCandidate;
        };
        auto cxxFreeScalarRelationalByClang = [&](bool& refused) -> llvm::Value* {
            refused = false;
            if (!cxxFreeScalarRelationalNeedsClang()) return nullptr;
            adlClangRefusal.clear();
            adlClangAmbiguous = false;
            if (llvm::Value* decided = tryFreeOperator(true, true)) return decided;
            refused = adlClangAmbiguous;
            return nullptr;
        };
        if (!compiler->GetFunction(opName))
        {
            if (cxxCompoundStrictLookup && isCxxRecordValue(lvalue)
                && cxxCompoundBinaryFallbackMayBind())
            {
                if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
                adlClangRefusal.clear();
                if (llvm::Value* clangResult = tryFreeOperator(true, true)) return clangResult;
                return relayCxxCompoundRefusal();
            }
            bool scalarRelationalRefused = false;
            if (llvm::Value* decided = cxxFreeScalarRelationalByClang(scalarRelationalRefused))
                return decided;
            if (scalarRelationalRefused) return nullptr;
            if (llvm::Value* adl = tryFreeOperator(true)) return adl;
            llvm::Value* freeResult = tryFreeOperator();
            if (freeResult != nullptr) return freeResult;
            if (llvm::Value* rewritten = tryRewrites()) return rewritten;
            return reportNoOperator(typeName);
        }

        auto takesDerivedReceiver = [&](const LLVMBackend::FunctionSymbol& candidate) {
            return CflatBaseParamTakesDerived(compiler, candidate, typeName);
        };
        bool receiverFound = false;
        bool binaryReceiverFound = false;
        bool receiverConsumes = false;
        bool receiverSinkConsumes = false;
        std::vector<std::string> consumingOverloads;
        if (auto it = compiler->functionTable.find(opName); it != compiler->functionTable.end())
            for (const auto& candidate : it->second)
                if (isReceiverCandidate(candidate) && !candidate.Parameters.empty()
                    && (candidate.Parameters[0].TypeName == typeName || takesDerivedReceiver(candidate)))
                {
                    receiverFound = true;
                    if (candidate.Parameters.size() == 2) binaryReceiverFound = true;
                    if (!candidate.Parameters[0].Pointer && candidate.Parameters[0].IsMove)
                    {
                        receiverConsumes = true;
                        consumingOverloads.push_back(candidate.UniqueName);
                    }
                    // A by-value left operand the body consumes (an inferred sink, `return x;`).
                    const auto& param = candidate.Parameters[0];
                    const bool aliasReturnSlot = !candidate.IsCxx
                        && compiler->ParamIsAliasReturnSlot(candidate.ReturnType, param);
                    LLVMBackend::NamedVariable receiverArg;
                    receiverArg.Primary = lvalue;
                    receiverArg.BaseType = structTy;
                    receiverArg.TypeAndValue.TypeName = typeName;
                    receiverArg.TypeAndValue.Pointer = false;
                    receiverArg.Storage = lhsStorage;
                    receiverArg.CallerName = lhsCallerName;
                    receiverArg.FieldName = lhsFieldName;
                    receiverArg.IsElementAccess = lhsIsElementAccess;
                    receiverArg.IsRvalue = lhsIsRvalue;
                    const bool sinkConsumes = aliasReturnSlot
                        ? compiler->BorrowedOwningStructTempQualifies(receiverArg)
                        : compiler->OwningSinkConsumesConcrete(param);
                    if (!param.Pointer && sinkConsumes
                        && compiler->IsOwningValueType(param.TypeName))
                    {
                        receiverSinkConsumes = true;
                        consumingOverloads.push_back(candidate.UniqueName);
                    }
                }
        // Clang's rule for `a OP s` with a CFlat user operator on the left: the user operator wins
        // arg 1 (exact class) and must also rank no worse than the built-in on arg 2, else ambiguous.
        // Decided from the resolved right operand type, not its spelling.
        static const std::set<std::string> relationalOps = { "<", "<=", ">", ">=", "==", "!=" };
        if (receiverFound && relationalOps.contains(op) && compiler->IsCxxRecord(typeName)
            && compiler->HasImplicitScalarConversionOperator(typeName))
        {
            std::string rhsIdentity = CxxScalarOperandIdentity(compiler, rhsArithIdentity, rhsTypeName, rvalue);
            // A literal operand carries its C++ type in its spelling (`5u`, `'a'`); the operator token
            // is identified by its parse-node kind, not its text.
            if (rhsIdentity.empty() && ctx->children.size() == 3
                && TreeAs<antlr4::tree::TerminalNode>(ctx->children[1]) != nullptr)
                if (auto* rhsCtx = TreeAs<antlr4::ParserRuleContext>(ctx->children[2]))
                    rhsIdentity = CxxLiteralOperandIdentity(rhsCtx);
            const std::string rhsCanon = CxxScalarCanonicalName(rhsIdentity);
            const int builtinRank = CxxScalarBuiltinRank(rhsCanon);
            bool hasIntegralCandidate = false;
            bool userRanksWithBuiltin = false;
            if (builtinRank >= 0)
                if (auto table = compiler->functionTable.find(opName);
                    table != compiler->functionTable.end())
                    for (const auto& candidate : table->second)
                    {
                        if (!isReceiverCandidate(candidate) || candidate.IsCxx || candidate.Variadic
                            || candidate.Parameters.size() != 2)
                            continue;
                        const auto& left = candidate.Parameters[0];
                        const auto& right = candidate.Parameters[1];
                        if (!(left.TypeName == typeName || takesDerivedReceiver(candidate))
                            || left.Pointer || left.IsAlias || right.Pointer || right.IsAlias
                            || right.IsRvalueRef)
                            continue;
                        const std::string paramCanon = CxxScalarCanonicalName(
                            compiler->ResolveTypeAlias(right.TypeName));
                        if (paramCanon.empty()) continue;
                        hasIntegralCandidate |= paramCanon != "double" && paramCanon != "float"
                            && paramCanon != "ldouble";
                        userRanksWithBuiltin |= CxxScalarRank(paramCanon, rhsCanon) <= builtinRank;
                    }
            if (hasIntegralCandidate && !userRanksWithBuiltin)
            {
                LogErrorContext(ctx, std::format(
                    "use of overloaded operator '{}' is ambiguous", op));
                return nullptr;
            }
        }
        // Only a unary member of this name (MSVC valarray's `operator+()`): it does not hide the
        // namespace-scope binary templates. Nothing free binds -> the member path reports.
        if (receiverFound && !binaryReceiverFound && compiler->IsCxxRecord(typeName))
        {
            if (llvm::Value* adl = tryFreeOperator(true)) return adl;
            if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
        }
        /*
         * `a - 5`, a C++ class with operator int, and a CFlat receiver whose right parameter is a
         * C++ class the scalar cannot reach (explicit-only ctor): when no candidate is viable, the
         * built-in through the conversion is the answer (clang never sees the CFlat functions).
         */
        if (receiverFound && compiler->IsCxxRecord(typeName) && cxxOperatorRewriteDepth_ == 0
            && rvalue != nullptr
            && (rvalue->getType()->isIntegerTy() || rvalue->getType()->isFloatingPointTy())
            && compiler->HasImplicitScalarConversionOperator(typeName)
            && std::none_of(compiler->cxxFunctionTemplates_.begin(), compiler->cxxFunctionTemplates_.end(),
                [&](const auto& item) {
                    // A member operator template of this class (or a base) could take the scalar.
                    return std::any_of(item.second.begin(), item.second.end(), [&](const auto& entry) {
                        return entry.kind != cflat_cinterop::RawFunctionTemplate::Free
                            && entry.memberName == opName
                            && (entry.owner == typeName || compiler->IsCxxBaseOf(entry.owner, typeName));
                    });
                }))
        {
            // Proven not viable (shared predicate) or a C++ enum on the class side. Anything
            // unproven keeps the call.
            auto blocked = [&](const LLVMBackend::FunctionSymbol& candidate) {
                if (candidate.Parameters.size() != 2) return !candidate.Variadic;
                const auto& left = candidate.Parameters[0];
                if (candidate.IsCxx && (!compiler->ResolveEnumTypeName(left.TypeName).empty()
                        || compiler->IsScopedEnumTypeName(left.TypeName)))
                    return true;
                return ScalarOperandProvablyUnviable(compiler, candidate, 0, 1, typeName, rvalue, rhsTypeName);
            };
            auto table = compiler->functionTable.find(opName);
            if (table != compiler->functionTable.end() && !table->second.empty()
                && std::all_of(table->second.begin(), table->second.end(), blocked))
                return reportNoOperator(typeName);
        }
        // A C++ iterator often has only the member `operator-(difference_type)`, while the
        // iterator-pair subtraction is a hidden friend. Let clang resolve the full infix set
        // when no member accepts the other class directly; keep matching class-member operators
        // on the existing path.
        auto isBinaryArithmeticOperator = [&]() {
            return op == "+" || op == "-" || op == "*" || op == "/" || op == "%";
        };
        if (isBinaryArithmeticOperator() && compiler->IsCxxRecord(typeName)
            && isCxxRecordValue(rvalue))
        {
            const std::string rhsClassType =
                llvm::cast<llvm::StructType>(rvalue->getType())->getName().str();
            bool memberAcceptsClassRhs = false;
            if (auto it = compiler->functionTable.find(opName); it != compiler->functionTable.end())
                for (const auto& candidate : it->second)
                    if (isReceiverCandidate(candidate) && candidate.Parameters.size() >= 2
                        && (candidate.Parameters[0].TypeName == typeName || takesDerivedReceiver(candidate)))
                    {
                        const std::string& paramType = candidate.Parameters[1].TypeName;
                        if (paramType == rhsClassType
                            || (compiler->IsCxxRecord(paramType)
                                && compiler->IsCxxBaseOf(paramType, rhsClassType)))
                        {
                            memberAcceptsClassRhs = true;
                            break;
                        }
                    }
            if (!memberAcceptsClassRhs)
            {
                if (llvm::Value* adl = tryFreeOperator(true)) return adl;
                if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
            }
        }
        if (!receiverFound)
        {
            if (cxxCompoundStrictLookup && isCxxRecordValue(lvalue)
                && cxxCompoundBinaryFallbackMayBind())
            {
                if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
                adlClangRefusal.clear();
                if (llvm::Value* clangResult = tryFreeOperator(true, true)) return clangResult;
                return relayCxxCompoundRefusal();
            }
            bool scalarRelationalRefused = false;
            if (llvm::Value* decided = cxxFreeScalarRelationalByClang(scalarRelationalRefused))
                return decided;
            if (scalarRelationalRefused) return nullptr;
            if (mixedFriendOperands())
                if (llvm::Value* adl = tryFreeOperator(true)) return adl;
            llvm::Value* freeResult = tryFreeOperator();
            if (freeResult != nullptr) return freeResult;
            // A C++20 rewrite (`a != b` -> `!(a == b)`) is a declared operator; it beats operator bool.
            if (llvm::Value* rewritten = tryRewrites()) return rewritten;
            if (llvm::Value* converted = tryBoolComparisonConversion()) return converted;
            return reportNoOperator(typeName);
        }
        // A ternary PHI inside a call argument is either covered per arm or by this operator;
        // keep the receiver's cleanup identity single-source.
        bool receiverArmsAlreadyRegistered = inCallArgument_ && llvm::isa<llvm::PHINode>(lvalue)
            && !ParseTreeContainsTernary(ctx);

        // Determine whether to pass lvalue by pointer or by value by inspecting the
        // registered candidates - check if any candidate's first param is a pointer to
        // this struct type. If so use pointer dispatch; otherwise use value dispatch.
        bool usePointer = false;
        bool lhsMutableReference = false;
        bool rhsMutableReference = false;
        bool rhsPointerReference = false;
        std::string rhsPointerReferenceName;
        bool lhsBindsRvalue = false;
        bool rhsBindsRvalue = false;
        {
            auto funcSym = compiler->functionTable.find(opName);
            if (funcSym != compiler->functionTable.end())
            {
                for (const auto& candidate : funcSym->second)
                {
                    if (isReceiverCandidate(candidate) && !candidate.Parameters.empty()
                        && candidate.Parameters[0].TypeName == typeName
                        && candidate.Parameters[0].Pointer)
                    {
                        usePointer = true;
                        break;
                    }
                }
            }
        }
        bool receiverTempAlreadyRegistered = receiverArmsAlreadyRegistered;
        // The owned slot of a temporary receiver: the operator runs on it, so it is destroyed once.
        llvm::Value* receiverTempSlot = nullptr;
        // A by-VALUE receiver that is not a ternary join is registered by the call itself
        // (CreateOverloadedFunctionCall); registering it here too destroyed a temp twice.
        // A named lvalue is not a temporary: registering it destroyed the variable a second time.
        const bool lvalueReceiver = !lhsIsRvalue && lhsStorage != nullptr && lhsPointerDepth == 0
            && !llvm::isa<llvm::PHINode>(lvalue) && !compiler->IsCxxRecord(typeName);
        // Beside a member or `T*` overload a consuming one decides nothing: overload selection does.
        const bool ownerDecidedByOverload = (receiverConsumes || receiverSinkConsumes)
            && usePointer && !compiler->IsCxxRecord(typeName);
        if (lhsHome != nullptr && lhsPointerDepth == 0 && !compiler->IsCxxRecord(typeName))
        {
            receiverTempSlot = lhsHome;
            receiverTempAlreadyRegistered = true;
            compiler->NoteOperandTempRegistered(lvalue, typeName);
        }
        else if ((ownerDecidedByOverload || (!receiverConsumes && !receiverSinkConsumes))
            && !receiverArmsAlreadyRegistered
            && !IsOperatorReceiverJoin(lhsStorage) && !lvalueReceiver
            && (usePointer || llvm::isa<llvm::PHINode>(lvalue)))
        {
            LLVMBackend::NamedVariable receiverNV;
            receiverNV.Primary = lvalue;
            receiverNV.BaseType = structTy;
            receiverNV.TypeAndValue.TypeName = typeName;
            receiverTempSlot = compiler->OperatorReceiverTempSlot(receiverNV);
            receiverTempAlreadyRegistered = true;
            if (receiverTempSlot != nullptr)
            {
                if (!ownerDecidedByOverload) compiler->OwnOperatorReceiverTemp(receiverTempSlot, typeName, lvalue);
                compiler->NoteOperandTempRegistered(lvalue, typeName);
            }
        }

        bool rhsConsumes = false;
        bool rhsIsAlias = false;
        bool rhsXvalue = false;
        LLVMBackend::NamedVariable rhsArg;
        rhsArg.Primary = rvalue;
        rhsArg.BaseType = rvalue ? rvalue->getType() : nullptr;
        rhsArg.Storage = rhsStorage;
        rhsArg.TypeAndValue.TypeName = rhsTypeName;
        rhsArg.TypeAndValue.Pointer = false;
        if (rvalue && rvalue->getType()->isStructTy())
        {
            auto* rhsStruct = llvm::cast<llvm::StructType>(rvalue->getType());
            if (!rhsStruct->isLiteral() && rhsStruct->hasName())
                rhsArg.TypeAndValue.TypeName = rhsStruct->getName().str();
        }
        if (auto it = compiler->functionTable.find(opName); it != compiler->functionTable.end())
        {
            for (const auto& candidate : it->second)
            {
                if (!isReceiverCandidate(candidate) || candidate.Parameters.size() < 2
                    || candidate.Parameters[0].TypeName != typeName
                    || (candidate.Parameters[0].Pointer != usePointer
                        && (!usePointer || candidate.IsCxx || candidate.IsMethod)))
                    continue;
                const auto& rhsParam = candidate.Parameters[1];
                const std::string templatePointerReferenceName = candidate.IsCxxTemplateSpecialization
                    ? cxxTemplatePointerReferenceName(candidate.SourceName, 1, 2, {}, opName) : std::string();
                rhsIsAlias = rhsIsAlias || compiler->ParameterIsAliasByPointer(rhsParam);
                rhsXvalue = rhsXvalue || rhsXvalueSink(rhsParam);
                if (rhsParam.IsMove
                    || (compiler->OwningSinkConsumesConcrete(rhsParam)
                        && (rhsParam.TypeName == "string"
                            || compiler->IsOwningValueType(rhsParam.TypeName)))
                    || (!candidate.IsCxx
                        && compiler->ParamIsAliasReturnSlot(candidate.ReturnType, rhsParam)
                        && compiler->BorrowedOwningStructTempQualifies(rhsArg)))
                    rhsConsumes = true;
                // The receiver is an implicit object, not a free non-const reference parameter.
                // Its ref-qualifier is checked when the member call is emitted.
                lhsBindsRvalue = true;
                const bool rhsPointerLvalueReference = rhsParam.IsCxxRefToPointer
                    && !rhsParam.CxxConstRef() && !rhsParam.IsRvalueRef;
                if (isMutableReferenceParam(candidate, 1) || rhsPointerLvalueReference
                    || !templatePointerReferenceName.empty())
                {
                    rhsMutableReference = true;
                    if (rhsParam.IsCxxRefToPointer || (rhsParam.Pointer && rhsParam.IsAlias)
                        || !templatePointerReferenceName.empty())
                    {
                        rhsPointerReference = true;
                        rhsPointerReferenceName = templatePointerReferenceName.empty()
                            ? rhsParam.VariableName : templatePointerReferenceName;
                    }
                }
                else rhsBindsRvalue = true;
            }
        }

        // A class that declares this operator for its own receiver resolves through it, as in
        // C++; only a class WITHOUT one (the vector<bool> proxy) compares through operator bool.
        bool declaresOperator = false;
        if (auto it = compiler->functionTable.find(opName); it != compiler->functionTable.end())
            for (const auto& candidate : it->second)
                if (isReceiverCandidate(candidate) && candidate.Parameters.size() >= 2
                    && candidate.Parameters[0].TypeName == typeName
                    && candidate.Parameters[0].Pointer == usePointer)
                {
                    declaresOperator = true;
                    break;
                }

        if (!declaresOperator)
            if (llvm::Value* converted = tryBoolComparisonConversion()) return converted;

        if (lhsIsRvalue && lhsMutableReference && !lhsBindsRvalue)
            LogErrorContext(ctx, std::format(
                "C++ '{}' cannot bind its left operand because the CFlat expression is an rvalue and the parameter is a non-const reference.",
                opName));
        if (rhsIsRvalue && rhsMutableReference && !rhsBindsRvalue)
        {
            if (rhsPointerReference)
                LogErrorContext(ctx, std::format("the parameter '{}' is a non-const reference to a pointer and "
                    "cannot bind a pointer rvalue (it is a non-const lvalue reference and cannot bind an rvalue; "
                    "C++ '{}' cannot bind its right operand because the CFlat expression is an rvalue and the "
                    "parameter is a non-const reference); "
                    "pass an lvalue",
                    rhsPointerReferenceName.empty() ? "argument" : rhsPointerReferenceName, opName));
            else
                LogErrorContext(ctx, std::format(
                    "C++ '{}' cannot bind its right operand because the CFlat expression is an rvalue and the parameter is a non-const reference.",
                    opName));
        }

        auto makeRightNV = [&]() {
            LLVMBackend::NamedVariable rightNV;
            rightNV.Primary  = rvalue;
            rightNV.BaseType = rvalue ? rvalue->getType() : nullptr;
            rightNV.CxxOperatorFloatToInteger = true;
            rightNV.CxxArithIdentity = rhsArithIdentity;
            // As above: only a C++ operator reads the literal's int.
            if (LLVMBackend::IsCxxIntStoredNarrow(rightNV, rightNV.BaseType) && !compiler->IsCxxRecord(typeName))
                rightNV.CxxArithIdentity = rhsTypeName;
            std::vector<antlr4::ParserRuleContext*> operandContexts;
            for (auto* child : ctx->children)
                if (auto* rule = TreeAs<antlr4::ParserRuleContext>(child))
                    operandContexts.push_back(rule);
            if (operandContexts.size() == 2)
            {
                if (std::string identity = CxxLiteralOperandIdentity(operandContexts[1]);
                    !identity.empty())
                    rightNV.CxxArithIdentity = identity;
                bool wideDecimal = false;
                rightNV.LiteralIdentity = LLVMBackend::LiteralIdentityForOverload(
                    operandContexts[1]->getText(), &rightNV.LiteralIdentitySuffixed, &wideDecimal);
                rightNV.LiteralSigned = LLVMBackend::LiteralTextHasSign(
                    operandContexts[1]->getText());
                rightNV.LiteralIdentityWideDecimal = wideDecimal;
            }
            if (ctx->children.size() == 3 && operandContexts.size() == 3
                && RuleAs<CFlatParser::AssignmentOperatorContext>(ctx->children[1]) != nullptr)
            {
                const std::string literalIdentity = LLVMBackend::LiteralIdentityForOverload(
                    operandContexts[2]->getText(), &rightNV.CFlatOperatorLiteralIdentitySuffixed);
                if (!literalIdentity.empty() || rightNV.RareFields.engaged())
                    rightNV.RareFields.mut().CFlatOperatorLiteralIdentity = literalIdentity;
                // On a native receiver the literal also ranks class overloads by identity, as `o + 0` does;
                // for an imported C++ receiver clang gives the verdict.
                if (!compiler->IsCxxRecord(lhsTypeName))
                    LLVMBackend::StampLiteralIdentity(rightNV, operandContexts[2]->getText());
            }
            rightNV.CallerName = rhsCallerName;
            rightNV.FieldName = rhsFieldName;
            rightNV.IsElementAccess = rhsIsElementAccess;
            rightNV.ConditionalMoveSources = rhsConditionalMoves;
            rightNV.ForceOperatorConsume = rhsConsumes;
            markOperand(rightNV, rhsData);
            if ((rhsObjectCv & 1) != 0) rightNV.TypeAndValue.SetPointeeConstBit(true);
            // A scalar variable or call result: its declared CFlat name is the proof (never the width),
            // kept only when it lowers to the value's own type.
            if (rightNV.CxxArithIdentity.empty() && rvalue != nullptr
                && !rvalue->getType()->isStructTy() && !rvalue->getType()->isPointerTy()
                && IsCflatArithmeticName(rhsTypeName))
            {
                LLVMBackend::TypeAndValue declared;
                declared.TypeName = rhsTypeName;
                if (compiler->GetType(declared, nullptr, false) == rvalue->getType())
                    rightNV.CxxArithIdentity = rhsTypeName;
            }
            if (rvalue && rvalue->getType()->isStructTy())
            {
                auto* rst = llvm::cast<llvm::StructType>(rvalue->getType());
                if (!rst->isLiteral() && rst->hasName())
                    rightNV.TypeAndValue.TypeName = rst->getName().str();
                if (rhsExplicitMove && rhsStorage != nullptr
                    && compiler->IsLoweredCFlatOnlyStruct(rightNV.TypeAndValue.TypeName)
                    && compiler->HasForeignNontrivialCxxField(rightNV.TypeAndValue.TypeName))
                {
                    rightNV.Storage = rhsStorage;
                    rightNV.TypeAndValue.IsMove = true;
                    rightNV.IsRvalue = true;
                }
                // A C++ derived operand binds to a `const Base&` parameter (an operator==
                // inherited from a base) from its own storage, adjusted to the base subobject. A
                // temporary (`it != m.end()`) is materialized first, as C++ does for a reference.
                if (compiler->IsCxxRecord(rightNV.TypeAndValue.TypeName))
                {
                    llvm::Value* storage = rhsStorage;
                    if (storage == nullptr)
                        if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(rvalue))
                            if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(
                                    load->getPointerOperand());
                                slot != nullptr && compiler->FindVariableByStorage(slot) == nullptr)
                            {
                                storage = slot;
                                rightNV.IsRvalue = true;
                                rightNV.IsCxxPrvalueTemp = true;
                                LLVMBackend::NamedVariable tempProbe = rightNV;
                                tempProbe.Storage = slot;
                                if (!compiler->IsOwnedTempValue(tempProbe))
                                    compiler->RegisterOwnedStructTemp(slot,
                                        rightNV.TypeAndValue.TypeName);
                            }
                    if (storage == nullptr)
                    {
                        storage = compiler->CreateAlloca(rst);
                        compiler->CreateAssignment(rvalue, storage);
                        // An xvalue (`move d`) read from its source slot must bind `T&&` as the
                        // temp; a load from the source would hand the callee the zeroed slot.
                        if (rhsIsRvalue && llvm::isa<llvm::LoadInst>(rvalue))
                        {
                            rightNV.Primary = compiler->builder->CreateLoad(rst, storage);
                            rightNV.IsExplicitMove = true;
                        }
                    }
                    else if (rhsXvalue)
                    {
                        // The named source is marked moved after the call, as for `f(move d)`.
                        rightNV.IsExplicitMove = true;
                        rightNV.IsRvalue = true;
                        rightNV.CallerName = compiler->FindVariableNameByStorage(storage);
                    }
                    rightNV.Storage = storage;
                }
                else if (rhsStorage != nullptr && !rhsIsRvalue && !rhsExplicitMove)
                {
                    rightNV.Storage = rhsStorage;
                    rightNV.IsBorrowed = true;
                }
            }
            else if (rvalue && rvalue->getType()->isPointerTy())
            {
                // If the RHS is a string literal (ptr to global constant), wrap it
                // as a %string struct so operator+(string, string) can match.
                /*
                 * A C++ receiver is the exception: its operators are declared over `const char*`,
                 * and a CFlat `string` argument can never rank against one. Keep the literal as
                 * the `char*` it is and flag it, exactly as an ordinary C++ call argument does,
                 * so the shared char*-literal ranking in CreateOverloadedFunctionCall applies.
                 */
                if (auto* c = llvm::dyn_cast<llvm::Constant>(rvalue))
                {
                    if (compiler->stringLiteralLenByPtr.count(c))
                    {
                        if (compiler->IsCxxRecord(typeName))
                            rightNV.IsStringLiteral = true;
                        else
                        {
                            rightNV.Primary  = compiler->WrapStringLiteralAsString(rvalue);
                            rightNV.BaseType = rightNV.Primary->getType();
                            rightNV.TypeAndValue.TypeName = "string";
                        }
                    }
                }
                // A recorded operand depth is the only thing that survives the reduction to a raw
                // llvm::Value; stamped ONLY when positive, so an unproven pointer claims nothing.
                if (rightNV.TypeAndValue.TypeName.empty() && rhsPointerDepth >= 1)
                {
                    rightNV.TypeAndValue.Pointer      = true;
                    rightNV.TypeAndValue.PointerDepth = rhsPointerDepth;
                    rightNV.TypeAndValue.ElemPointer  = rhsElemPointer;
                    // Keep a primitive pointee aside, as a call argument does (`int*` into P(int*)).
                    // Its const too: `c_str()` never binds a C++ `char*` parameter.
                    if (LLVMBackend::IsPrimitiveTypeName(rhsTypeName))
                    {
                        rightNV.InferSourceTypeName = rhsTypeName;
                        rightNV.TypeAndValue.SetPointeeConstBit(rhsCxxPointeeConst);
                    }
                    // A C++ record pointee is named with its const, so `T*` / `const T*`
                    // operator siblings rank (and refuse) exactly as a call argument does.
                    else if (compiler->IsCxxRecord(typeName) && compiler->IsCxxRecord(rhsTypeName))
                    {
                        rightNV.TypeAndValue.TypeName = rhsTypeName;
                        rightNV.TypeAndValue.SetPointeeConstBit(rhsCxxPointeeConst);
                        rightNV.AllowCxxClassPointerCtorConversion = true;
                    }
                }
            }
            else if (rvalue && rhsStorage != nullptr && !rhsIsRvalue && rhsIsAlias)
            {
                // A scalar lvalue keeps its storage, so a reference parameter binds it as an lvalue.
                rightNV.Storage = rhsStorage;
            }
            // `c op= (g ? p : q)`: a pointer `?:` join's parallel storage names the selected slot (`T*&`).
            if (rvalue && rvalue->getType()->isPointerTy() && rhsStorage != nullptr && !rhsIsRvalue
                && rhsIsAlias && isCxxRecordValue(lvalue) && isParallelStorageJoin(rvalue, rhsStorage))
                rightNV.Storage = rhsStorage;
            // An enum operand is its enum type, never the `int` it lowers to; without one the
            // unnamed integer cannot bind a C++ enum parameter (CxxEnumParameterRefusesArgument).
            if (rvalue && rvalue->getType()->isIntegerTy() && rightNV.TypeAndValue.TypeName.empty())
            {
                if (compiler->IsScopedEnumTypeName(rhsTypeName))
                    rightNV.TypeAndValue.TypeName = rhsTypeName;
                else if (std::string enumKey = compiler->ResolveEnumTypeName(rhsTypeName);
                         !enumKey.empty())
                {
                    rightNV.TypeAndValue.TypeName = enumKey;
                    rightNV.TypeAndValue.Rare.assign(&LLVMBackend::TypeAndValue::RareFieldGroup::EnumBacking,
                        compiler->GetEnumBackingType(enumKey));
                }
            }
            rightNV.IsRvalue = rhsIsRvalue;
            if (currentRhsOperandRule != nullptr
                && IsSameTypeCastOfDefault(currentRhsOperandRule, rhsTypeName)
                && compiler->IsForeignNontrivialCxxClass(rightNV.TypeAndValue.TypeName)
                && rightNV.Storage != nullptr)
            {
                rightNV.IsCxxPrvalueTemp = true;
                LLVMBackend::NamedVariable tempProbe = rightNV;
                tempProbe.Primary = rvalue;
                if (!compiler->IsOwnedTempValue(tempProbe))
                    if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(rightNV.Storage))
                        compiler->RegisterOwnedStructTemp(slot, rightNV.TypeAndValue.TypeName);
            }
            if (rhsIsRvalue && !rhsExplicitMove && rightNV.Storage != nullptr
                && compiler->IsForeignNontrivialCxxClass(rightNV.TypeAndValue.TypeName))
            {
                LLVMBackend::NamedVariable tempProbe = rightNV;
                tempProbe.Primary = rvalue;
                if (compiler->IsOwnedTempValue(tempProbe)) rightNV.IsCxxPrvalueTemp = true;
            }
            rightNV.TernaryTempAlreadyRegistered = inCallArgument_
                && rvalue != nullptr && llvm::isa<llvm::PHINode>(rvalue)
                && !ParseTreeContainsTernary(ctx);
            // A named native owner into a consuming by-value operand (`O operator+(O o) { return
            // o; }`) is surrendered like `f(b)`: name the source so the call nulls and retires it.
            if (rhsConsumes && !rhsIsRvalue && rhsStorage != nullptr
                && rvalue != nullptr && rvalue->getType()->isStructTy()
                && !compiler->IsCxxRecord(rightNV.TypeAndValue.TypeName))
            {
                std::string source = rhsCallerName.empty()
                    ? compiler->FindVariableNameByStorage(rhsStorage) : rhsCallerName;
                if (!source.empty())
                {
                    rightNV.Storage = rhsStorage;
                    rightNV.CallerName = source;
                }
            }
            return rightNV;
        };

        auto rightNV = makeRightNV();
        if (rhsExplicitMove) rightNV.IsExplicitMove = true;
        rightNV.CxxLvalueKind = rhsOperandCategory();
        rightNV.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::BitfieldStorage, rhsBitfieldStorage);
        // A bitfield reads as its storage width; its declared type names the C++ referent.
        if (rhsBitfieldStorage != nullptr && rightNV.TypeAndValue.TypeName.empty()
            && IsCflatArithmeticName(rhsTypeName))
            rightNV.TypeAndValue.TypeName = rhsTypeName;
        // A scalar (or, for a C++ receiver, pointer) lvalue operand keeps its own slot: a `T&&` / `T&`
        // parameter binds the variable; a slotless one reads as a temporary (refused, or a worse pick).
        const bool rhsPointerValue = rvalue != nullptr && rvalue->getType()->isPointerTy();
        if (rightNV.CxxLvalueKind == 1 && rhsStorage != nullptr
            && (rightNV.Storage == nullptr || rightNV.Storage == rhsStorage)
            && !rhsIsRvalue && rvalue != nullptr && !rvalue->getType()->isStructTy()
            && (!rhsPointerValue || compiler->IsCxxRecord(typeName)))
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(rvalue);
                load != nullptr && load->getPointerOperand() == rhsStorage)
            {
                rightNV.Storage = rhsStorage;
                if (!rhsPointerValue && rightNV.TypeAndValue.TypeName.empty())
                    rightNV.TypeAndValue.TypeName = rightNV.CxxArithIdentity;
            }
        // C++ class receiver: members and frees compete on the whole argument list, as the unary rule does
        // (T275). A free-only winner goes to the free path; a member winner pins the member set; a member
        // and a free that tie are ambiguous (clang). Not inside a C++20 rewrite (operands are reversed).
        std::vector<std::string> cxxPinnedMembers;
        bool lhsMutableFieldReceiver = false;
        int8_t receiverCategory = -1;
        bool receiverRvalue = lhsIsRvalue;
        // Compound assignments rank their inherited member and free candidates as one set.
        const bool plainBinaryOperator = op == "==" || op == "!=" || op == "<=" || op == ">="
            || (op != "=" && (op.back() != '=' || op.size() == 1));
        // Set when a member of the operator was found but none is viable (explicit ctor, etc.).
        bool memberNoViable = false;
        if ((plainBinaryOperator || isCxxCompoundOperator(op)) && compiler->IsCxxRecord(typeName)
            && cxxOperatorRewriteDepth_ == 0)
        {
            auto operandRules = collectOperatorOperandRules();
            if (operandRules.size() == 2)
            {
                receiverCategory = CxxArgumentLvalueKind(operandRules[0]);
                if (receiverCategory == 1) receiverRvalue = false;
                else if (receiverCategory == 0) receiverRvalue = true;
            }
            // Inherited members are projected on demand: an unprojected base member would never reach the
            // candidate set, and a viable free would win against nothing (clang ranks it against the member).
            compiler->EnsureCxxMemberProjected(typeName, opName);
            // Namespace-scope frees are bound lazily under "ns.operatorX"; bind them before ranking.
            std::vector<std::string> tables = { opName };
            {
                const std::string base = typeName.substr(0, typeName.find('$'));
                const size_t dot = base.rfind('.');
                if (dot != std::string::npos)
                {
                    const std::string nsOperator = base.substr(0, dot) + "." + opName;
                    compiler->TryBindCxxFunction(nsOperator);
                    tables.push_back(nsOperator);
                }
            }
            auto hasInaccessibleBaseFree = [&]() {
                for (const std::string& table : tables)
                    if (auto it = compiler->functionTable.find(table);
                        it != compiler->functionTable.end())
                        for (const auto& candidate : it->second)
                        {
                            if (!candidate.IsCxx || isMemberCandidate(candidate)
                                || candidate.SourceName != table || candidate.Parameters.size() != 2)
                                continue;
                            for (size_t i = 0; i < 2; ++i)
                            {
                                const std::string& sourceType = i == 0 ? typeName : rhsTypeName;
                                const std::string& targetType = candidate.Parameters[i].TypeName;
                                if (sourceType.empty() || targetType.empty()
                                    || sourceType == targetType
                                    || !compiler->IsCxxRecord(sourceType)
                                    || !compiler->IsCxxRecord(targetType))
                                    continue;
                                uint64_t offset = 0;
                                bool inaccessible = false;
                                compiler->FindCxxBaseOffset(sourceType, targetType,
                                                            offset, inaccessible);
                                if (inaccessible)
                                    return true;
                            }
                        }
                return false;
            };
            if (hasInaccessibleBaseFree())
            {
                adlClangRefusal.clear();
                if (llvm::Value* exact = tryFreeOperator(true, true)) return exact;
                if (!adlClangRefusal.empty())
                {
                    logAdlClangRefusal(ctx);
                    return nullptr;
                }
            }
            lhsMutableFieldReceiver = isCxxRecordValue(lvalue)
                && compiler->IsCxxMutableFieldAccess(lhsStorage);
            LLVMBackend::NamedVariable objectArg;
            objectArg.Primary = lvalue;
            objectArg.Storage = lhsStorage;
            objectArg.BaseType = structTy;
            objectArg.TypeAndValue.TypeName = typeName;
            objectArg.TypeAndValue.IsCxxMutableField = lhsMutableFieldReceiver;
            objectArg.IsRvalue = receiverRvalue;
            objectArg.CxxLvalueKind = receiverCategory;
            if ((lhsObjectCv & 1) != 0) objectArg.TypeAndValue.SetPointeeConstBit(true);
            const int receiverCv = compiler->CxxReceiverCv(objectArg);
            // Parameter binding of a free operator's first operand: 0 by value, 1 `T&`, 2 `const T&`, 3 `T&&`.
            auto freeParamRefKind = [&](const LLVMBackend::FunctionSymbol& candidate) {
                auto rawIt = compiler->cxxFunctionSignatures_.find(candidate.SourceName);
                if (rawIt != compiler->cxxFunctionSignatures_.end())
                    for (const auto& raw : rawIt->second)
                        if (raw.linkageName == candidate.UniqueName && !raw.paramSpellings.empty())
                        {
                            const auto& spelling = raw.paramSpellings[0];
                            if (spelling.find("&&") != std::string::npos) return 3;
                            if (spelling.find('&') != std::string::npos)
                                return spelling.find("const") != std::string::npos ? 2 : 1;
                            return 0;
                        }
                if (candidate.Parameters.empty()) return 0;
                if (candidate.Parameters[0].IsRvalueRef) return 3;
                if (candidate.Parameters[0].CxxConstRef()) return 2;
                return candidate.Parameters[0].IsAlias ? 1 : 0;
            };
            // A free over a base of the receiver's class, by value or by any reference: clang ranks it
            // beside the members, so it must be a candidate (not only `T&` / `const T&`).
            auto isInheritedBaseReferenceFree = [&](const LLVMBackend::FunctionSymbol& candidate) {
                if (isMemberCandidate(candidate) || candidate.Parameters.empty()) return false;
                const auto& param = candidate.Parameters[0];
                if (param.Pointer && !param.IsAlias && !param.IsRvalueRef) return false;
                const std::string& paramType = param.TypeName;
                return paramType != typeName && compiler->IsCxxBaseOf(paramType, typeName);
            };
            struct RankedOperator
            {
                std::string uniqueName;
                std::vector<LLVMBackend::CxxConversionRank> ranks;
                bool member = false;
            };
            std::vector<RankedOperator> viable;
            std::set<std::string> seen;
            bool hasMember = false;
            bool hasFree = false;
            bool objectOnlyFailure = false;
            for (const std::string& table : tables)
                if (auto it = compiler->functionTable.find(table); it != compiler->functionTable.end())
                    for (const auto& candidate : it->second)
                    {
                        if (!candidate.IsCxx || candidate.Parameters.size() != 2
                            || (candidate.Parameters[0].TypeName != typeName
                                && !isInheritedBaseReferenceFree(candidate))
                            || !seen.insert(candidate.UniqueName).second) continue;
                        if (isMemberCandidate(candidate) && table != opName) continue;
                        if (!isMemberCandidate(candidate) && candidate.SourceName != table) continue;
                        (isMemberCandidate(candidate) ? hasMember : hasFree) = true;
                        // The object's binding is decided here, from the parameter spelling: the rank leaves a
                        // non-const lvalue reference to an rvalue and an rvalue reference unranked (-1).
                        const int refKind = isMemberCandidate(candidate) ? 0 : freeParamRefKind(candidate);
                        const bool objectOk = isMemberCandidate(candidate)
                            ? compiler->CxxImplicitObjectViable(receiverCv, receiverRvalue, candidate)
                            : refKind == 0 || refKind == 2
                              || (refKind == 1 && !receiverRvalue
                                  && !LLVMBackend::CxxReferenceDropsCv(receiverCv & 1, 0))
                              || (refKind == 3 && receiverRvalue
                                  && !LLVMBackend::CxxReferenceDropsCv(receiverCv & 1, 0));
                        auto ranks = compiler->RankCxxConversionSequences({ objectArg, rightNV }, candidate);
                        if (ranks.size() != 2) continue;
                        if (refKind == 3 && ranks[0].rank == -1)
                        {
                            // An rvalue reference to the object's class: [over.ics.rank] 3.2.3 against a member.
                            ranks[0].rank = 0;
                            ranks[0].cvBase = typeName;
                            ranks[0].refTarget = typeName;
                            ranks[0].refBind = 1;
                        }
                        auto rankOk = [&](size_t i) {
                            if (ranks[i].rank == LLVMBackend::kCxxNonViableRank) return false;
                            if (i == 0 && isMemberCandidate(candidate)) return ranks[i].rank == -2;
                            return ranks[i].rank >= 0;
                        };
                        const bool rhsOk = rankOk(1);
                        if (rhsOk && !objectOk) objectOnlyFailure = true;
                        if (objectOk && rhsOk && rankOk(0))
                            viable.push_back({ candidate.UniqueName, ranks, isMemberCandidate(candidate) });
                    }
            memberNoViable = hasMember && viable.empty();
            if (isCxxCompoundOperator(op) && viable.empty())
            {
                if (llvm::Value* freeResult = tryFreeOperator()) return freeResult;
                if (refuseConstWriteOnNoViable) return nullptr;
                if (cxxCompoundBinaryFallbackMayBind())
                {
                    adlClangRefusal.clear();
                    if (llvm::Value* clangResult = tryFreeOperator(true, true)) return clangResult;
                    return relayCxxCompoundRefusal();
                }
            }
            // Nothing viable, and the object alone is why (the right operand binds): clang refuses too.
            if (hasMember && hasFree && viable.empty() && objectOnlyFailure)
            {
                LogErrorContext(ctx, std::format(
                    "no overload of 'operator{}' matches the given arguments{}.",
                    operatorForDiagnostic, rewrittenCandidateNote));
                return nullptr;
            }
            if ((hasMember && hasFree || isCxxCompoundOperator(op)) && !viable.empty())
            {
                std::vector<const RankedOperator*> winners;
                for (const auto& c : viable)
                {
                    bool beaten = false;
                    for (const auto& d : viable)
                    {
                        bool crossing = false;
                        if (&c != &d && compiler->CompareCxxConversionRanks(d.ranks, c.ranks, crossing) == -1
                            && !crossing)
                        {
                            beaten = true;
                            break;
                        }
                    }
                    if (!beaten) winners.push_back(&c);
                }
                if (isCxxCompoundOperator(op) && winners.size() > 1)
                {
                    adlClangRefusal.clear();
                    if (llvm::Value* clangResult = tryFreeOperator(true, true)) return clangResult;
                    return relayCxxCompoundRefusal();
                }
                bool winnerMember = false;
                bool winnerFree = false;
                for (const auto* w : winners) (w->member ? winnerMember : winnerFree) = true;
                if (winnerMember && winnerFree)
                {
                    if (isCxxCompoundOperator(op))
                    {
                        adlClangRefusal.clear();
                        if (llvm::Value* clangResult = tryFreeOperator(true, true)) return clangResult;
                        return relayCxxCompoundRefusal();
                    }
                    LogErrorContext(ctx, std::format(
                        "ambiguous C++ binary operator '{}': a member and a free overload are both viable and rank equally",
                        opName));
                    return nullptr;
                }
                if (winnerFree && !winnerMember) return tryFreeOperator();
                for (const auto* w : winners) cxxPinnedMembers.push_back(w->uniqueName);
            }
        }
        // C++20: a member that takes the scalar operand through an implicit class ctor ties the
        // receiver's built-in conversion candidate (clang: ambiguous). With no viable member, the
        // built-in candidate through the conversion operator is the one clang picks. Clang decides.
        if (compiler->IsCxxRecord(typeName) && cxxOperatorRewriteDepth_ == 0 && rvalue != nullptr
            && (rvalue->getType()->isIntegerTy() || rvalue->getType()->isFloatingPointTy())
            && compiler->HasImplicitScalarConversionOperator(typeName))
        {
            bool scalarCtorMember = false;
            compiler->EnsureCxxMemberProjected(typeName, opName);
            if (auto it = compiler->functionTable.find(opName); it != compiler->functionTable.end())
                for (const auto& candidate : it->second)
                    if (candidate.IsCxx && isMemberCandidate(candidate)
                        && candidate.Parameters.size() == 2
                        && candidate.Parameters[0].TypeName == typeName
                        && !candidate.Parameters[1].Pointer
                        && compiler->IsCxxRecord(candidate.Parameters[1].TypeName)
                        && compiler->HasCxxImplicitConvertingCtor(candidate.Parameters[1].TypeName, true))
                        scalarCtorMember = true;
            if (scalarCtorMember || memberNoViable)
            {
                adlClangRefusal.clear();
                adlClangAmbiguous = false;
                if (llvm::Value* ranked = tryFreeOperator(true, true)) return ranked;
                if (!adlClangRefusal.empty())
                {
                    if (adlClangAmbiguous && ctx != nullptr) cxxAdlAmbiguousCtx_ = ctx;
                    logAdlClangRefusal(ctx);
                    return nullptr;
                }
            }
        }
        // T85: a member dropped for an unrelated pointee may leave a member operator template (not
        // harvested) to rank beside the rest; clang decides that set, and its refusal stands.
        if (compiler->IsCxxRecord(typeName)
            && compiler->CxxOperatorDropsUnrelatedPointee(opName, rightNV, 1, typeName))
        {
            adlClangRefusal.clear();
            if (llvm::Value* ranked = tryFreeOperator(true, true)) return ranked;
            if (!adlClangRefusal.empty())
            {
                logAdlClangRefusal(ctx);
                return nullptr;
            }
        }
        if (rhsDepthUnproven && rightNV.TypeAndValue.TypeName.empty() && !rightNV.IsStringLiteral)
            if (auto it = compiler->functionTable.find(opName); it != compiler->functionTable.end())
                for (const auto& candidate : it->second)
                    if (isReceiverCandidate(candidate) && candidate.Parameters.size() >= 2
                        && candidate.Parameters[0].TypeName == typeName
                        && isTypedPointerParam(candidate, 1))
                    {
                        refuseUnprovenPointer(opName);
                        return nullptr;
                    }
        if (!rhsConsumes && !rhsIsAlias && llvm::isa<llvm::PHINode>(rvalue)
            && !rightNV.TernaryTempAlreadyRegistered && compiler->FindOperandHome(rvalue) == nullptr)
        {
            if (compiler->RegisterBorrowedOwningStructTemp(rightNV, true) != nullptr)
                compiler->NoteOperandTempRegistered(rvalue, rightNV.TypeAndValue.TypeName);
            rightNV.TernaryTempAlreadyRegistered = true;
        }

        auto makeValueOperatorReceiver = [&]() {
            LLVMBackend::NamedVariable thisNV;
            thisNV.TypeAndValue.TypeName = typeName;
            thisNV.TypeAndValue.Pointer = false;
            thisNV.TypeAndValue.IsCxxMutableField = lhsMutableFieldReceiver;
            thisNV.Primary = lvalue;
            thisNV.BaseType = structTy;
            thisNV.TernaryTempAlreadyRegistered = receiverTempAlreadyRegistered;
            if (compiler->IsCxxRecord(typeName) || compiler->NeedsCxxLoweringType(typeName))
                thisNV.Storage = lhsStorage;
            thisNV.CallerName = lhsCallerName;
            if (lhsExplicitMove)
            {
                thisNV.Storage = lhsStorage;
                if (thisNV.CallerName.empty())
                    thisNV.CallerName = compiler->FindVariableNameByStorage(lhsStorage);
                thisNV.IsExplicitMove = true;
                thisNV.IsRvalue = true;
            }
            if ((lhsObjectCv & 1) != 0) thisNV.TypeAndValue.SetPointeeConstBit(true);
            thisNV.FieldName = lhsFieldName;
            thisNV.IsElementAccess = lhsIsElementAccess;
            thisNV.ConditionalMoveSources = lhsConditionalMoves;
            if (receiverSinkConsumes && !lhsIsRvalue && lhsStorage != nullptr
                && !llvm::isa<llvm::PHINode>(lvalue) && !compiler->IsCxxRecord(typeName))
            {
                std::string source = lhsCallerName.empty()
                    ? compiler->FindVariableNameByStorage(lhsStorage) : lhsCallerName;
                if (!source.empty())
                {
                    thisNV.Storage = lhsStorage;
                    thisNV.CallerName = source;
                    thisNV.ForceOperatorConsume = true;
                }
            }
            if (!cxxPinnedMembers.empty())
                thisNV.RareFields.mut().CxxPinnedMemberNames = cxxPinnedMembers;
            if (receiverCategory >= 0)
            {
                thisNV.CxxLvalueKind = receiverCategory;
                thisNV.IsRvalue = receiverRvalue;
            }
            return thisNV;
        };

        if (usePointer)
        {
            // By-pointer dispatch: conventional user-defined struct operators (T* this).
            /*
             * OPSELF: a pointer-selected operator binds an lvalue left operand's own storage for every
             * operator, CFlat or C++ (C++ never copies for `this`). Only a temporary gets a copy, so
             * it is still destroyed once. A by-VALUE parameter is not a pointer: it keeps its copy.
             */
            llvm::Value* tempAlloca = nullptr;
            if (lhsIsAlias && !compiler->IsCxxRecord(typeName)
                && lhsPointerDepth == 0 && lhsStorage != nullptr)
                tempAlloca = lhsStorage;
            else if ((!lhsIsRvalue || lhsExplicitMove) && lhsStorage != nullptr
                && (compiler->IsCxxRecord(typeName)
                    || compiler->generatedCxxRecords_.count(typeName) != 0))
                tempAlloca = lhsStorage;
            else if (!lhsIsRvalue && lhsStorage != nullptr && lhsPointerDepth == 0)
                tempAlloca = lhsStorage; // OPSELF: an lvalue receiver is the object itself, as for unary and +=
            else if ((lhsIsRvalue || lhsStorage == nullptr) && receiverTempSlot != nullptr
                && !compiler->IsCxxRecord(typeName) && compiler->generatedCxxRecords_.count(typeName) == 0)
                tempAlloca = receiverTempSlot; // OPSELF: a temporary receiver is the object its owned slot destroys
            else
            {
                tempAlloca = compiler->CreateAlloca(structTy);
                compiler->CreateAssignment(lvalue, tempAlloca);
            }

            LLVMBackend::NamedVariable thisNV;
            thisNV.TypeAndValue.TypeName = typeName;
            thisNV.TypeAndValue.Pointer  = true;
            thisNV.TypeAndValue.IsCxxMutableField = lhsMutableFieldReceiver;
            thisNV.BaseType = structTy;
            thisNV.Primary = tempAlloca;
            if (lhsExplicitMove)
            {
                thisNV.Storage = lhsStorage;
                thisNV.CallerName = lhsCallerName.empty()
                    ? compiler->FindVariableNameByStorage(lhsStorage) : lhsCallerName;
                thisNV.FieldName = lhsFieldName;
                thisNV.IsElementAccess = lhsIsElementAccess;
                thisNV.ConditionalMoveSources = lhsConditionalMoves;
                if (lhsSourceNV != nullptr)
                {
                    thisNV.PointeeMove = lhsSourceNV->PointeeMove;
                    thisNV.OwningStructName = lhsSourceNV->OwningStructName;
                    thisNV.MovePathKey = lhsSourceNV->MovePathKey;
                    thisNV.MovePathHasDynamicIndex = lhsSourceNV->MovePathHasDynamicIndex;
                    thisNV.FieldPathText = lhsSourceNV->FieldPathText;
                    thisNV.FieldPathRoot = lhsSourceNV->FieldPathRoot;
                    thisNV.FieldPathThroughPointer = lhsSourceNV->FieldPathThroughPointer;
                    thisNV.FieldPathHasPointerDereference = lhsSourceNV->FieldPathHasPointerDereference;
                    if (lhsSourceNV->TypeAndValue.Rare.engaged() || thisNV.TypeAndValue.Rare.engaged())
                        thisNV.TypeAndValue.Rare.mut().ParentVariableName =
                            lhsSourceNV->TypeAndValue.Rare.get().ParentVariableName;
                    if (!lhsSourceNV->FieldPathRoot.empty())
                        thisNV.CallerName = lhsSourceNV->FieldPathRoot;
                    else if (!lhsSourceNV->FieldName.empty()
                        && !lhsSourceNV->TypeAndValue.Rare.get().ParentVariableName.empty())
                        thisNV.CallerName = lhsSourceNV->TypeAndValue.Rare.get().ParentVariableName;
                    else if (!lhsSourceNV->CallerName.empty())
                        thisNV.CallerName = lhsSourceNV->CallerName;
                }
                thisNV.IsExplicitMove = true;
            }
            else if (lhsCallerName == "this")
            {
                thisNV.CallerName = lhsCallerName;
                thisNV.FieldName = lhsFieldName;
            }
            if (!lhsIsRvalue && !lhsCallerName.empty()) thisNV.ConstReceiverText = lhsCallerName;
            if (tempAlloca != lhsStorage && !lhsIsRvalue) thisNV.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::ConstReceiverStorage, lhsStorage);
            thisNV.TernaryTempAlreadyRegistered = receiverTempAlreadyRegistered;
            // The caller's own storage is an lvalue: a ref-qualified C++ member ranks it as one.
            thisNV.CxxLvalueReceiver = tempAlloca == lhsStorage && lhsStorage != nullptr
                && !lhsMaterializedPrvalue;

            if (!cxxPinnedMembers.empty())
                thisNV.RareFields.mut().CxxPinnedMemberNames = cxxPinnedMembers;
            if (receiverCategory >= 0)
            {
                thisNV.CxxLvalueKind = receiverCategory;
                thisNV.IsRvalue = receiverRvalue;
            }
            FlushCallPostfix();
            // The operator expression is the site key codegen's choice is recorded under.
            compiler->pendingCallSite_ = ctx;
            auto freeReceiverNV = makeValueOperatorReceiver();
            // The free overload's value and `this` are one object: the lvalue itself, or the
            // temporary's owned slot (so an `alias` parameter writes it and it is freed once).
            if (!compiler->IsCxxRecord(typeName))
            {
                if (receiverTempSlot != nullptr) freeReceiverNV.Storage = receiverTempSlot;
                else if (!lhsIsRvalue && lhsStorage != nullptr && lhsPointerDepth == 0)
                    freeReceiverNV.Storage = lhsStorage;
            }
            if (ownerDecidedByOverload && receiverTempSlot != nullptr && receiverTempSlot != lhsHome)
                compiler->pendingOperatorReceiver_ = { receiverTempSlot, typeName, consumingOverloads, lvalue };
            auto* result = compiler->CreateOverloadedFunctionCall(opName, { thisNV, rightNV },
                false, {}, {}, false, {}, /*allowOperatorAliasReturnStringTemp*/ true, lhsStorage,
                nullptr, {}, nullptr, false, nullptr,
                hasWrittenOperatorRewrite ? operatorForDiagnostic : std::string(),
                hasWrittenOperatorRewrite ? rewrittenCandidateOperator : std::string(),
                nullptr, !compiler->IsCxxRecord(typeName), op, &freeReceiverNV);
            compiler->pendingCallSite_ = nullptr;
            TrackOwnedStringOperatorResult(compiler, result);
            return result;
        }
        else
        {
            // By-value dispatch: built-in value types like string whose operators
            // are defined as operator+(T a, ...) rather than operator+(T* a, ...).
            LLVMBackend::NamedVariable thisNV;
            thisNV.TypeAndValue.TypeName = typeName;
            thisNV.TypeAndValue.Pointer  = false;
            thisNV.TypeAndValue.IsCxxMutableField = lhsMutableFieldReceiver;
            thisNV.Primary  = lvalue;
            thisNV.BaseType = structTy;
            thisNV.TernaryTempAlreadyRegistered = receiverTempAlreadyRegistered;
            // CFlat structs holding a non-trivial C++ field get the same copy path as C++ records.
            if (compiler->IsCxxRecord(typeName) || compiler->NeedsCxxLoweringType(typeName))
                thisNV.Storage = lhsStorage;
            // An `alias` left parameter writes the caller's object, as `f(a, b)` does (`a += b`).
            else if (!lhsIsRvalue && lhsStorage != nullptr && lhsPointerDepth == 0
                && !llvm::isa<llvm::PHINode>(lvalue))
                if (auto it = compiler->functionTable.find(opName); it != compiler->functionTable.end()
                    && std::any_of(it->second.begin(), it->second.end(),
                           [&](const LLVMBackend::FunctionSymbol& c) {
                               return !c.IsCxx && !c.IsMethod && !c.Parameters.empty()
                                   && c.Parameters[0].TypeName == typeName
                                   && c.Parameters[0].IsAlias && !c.Parameters[0].Pointer;
                           }))
                    thisNV.Storage = lhsStorage;
            thisNV.CallerName = lhsCallerName;
            if (lhsExplicitMove)
            {
                thisNV.Storage = lhsStorage;
                if (thisNV.CallerName.empty())
                    thisNV.CallerName = compiler->FindVariableNameByStorage(lhsStorage);
                thisNV.IsExplicitMove = true;
                thisNV.IsRvalue = true;
            }
            if ((lhsObjectCv & 1) != 0) thisNV.TypeAndValue.SetPointeeConstBit(true);
            thisNV.FieldName = lhsFieldName;
            thisNV.IsElementAccess = lhsIsElementAccess;
            thisNV.ConditionalMoveSources = lhsConditionalMoves;
            // A named native owner into a consuming by-value left operand is surrendered like
            // `f(a)`: name the source so the call nulls and retires it.
            if (receiverSinkConsumes && !lhsIsRvalue && lhsStorage != nullptr
                && !llvm::isa<llvm::PHINode>(lvalue) && !compiler->IsCxxRecord(typeName))
            {
                std::string source = lhsCallerName.empty()
                    ? compiler->FindVariableNameByStorage(lhsStorage) : lhsCallerName;
                if (!source.empty())
                {
                    thisNV.Storage = lhsStorage;
                    thisNV.CallerName = source;
                    thisNV.ForceOperatorConsume = true;
                }
            }

            if (!cxxPinnedMembers.empty())
                thisNV.RareFields.mut().CxxPinnedMemberNames = cxxPinnedMembers;
            if (receiverCategory >= 0)
            {
                thisNV.CxxLvalueKind = receiverCategory;
                thisNV.IsRvalue = receiverRvalue;
            }
            FlushCallPostfix();
            // The operator expression is the site key codegen's choice is recorded under.
            compiler->pendingCallSite_ = ctx;
            auto* result = compiler->CreateOverloadedFunctionCall(opName, { thisNV, rightNV },
                false, {}, {}, false, {}, /*allowOperatorAliasReturnStringTemp*/ true,
                nullptr, nullptr, {}, nullptr, false, nullptr,
                hasWrittenOperatorRewrite ? operatorForDiagnostic : std::string(),
                hasWrittenOperatorRewrite ? rewrittenCandidateOperator : std::string(),
                nullptr, !compiler->IsCxxRecord(typeName), op);
            compiler->pendingCallSite_ = nullptr;
            TrackOwnedStringOperatorResult(compiler, result);
            return result;
        }

        return nullptr;
    }

// A cast that is a whole operand: no multiplicative level applies to it.
LLVMBackend::TypedValue MainListener::ParseSoleCastOperand(CFlatParser::CastExpressionContext* ctx, ResultUse use) {
        CallPostfixScope operatorPostfix(this);
        auto namedVar = ParseCastExpression(ctx, false, use);
        return TypedValueOfNamedOperand(namedVar, ctx);
}

LLVMBackend::TypedValue MainListener::ParseMultiplicativeExpression(CFlatParser::MultiplicativeExpressionContext* ctx, ResultUse use) {
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        auto nextCtxs = ctx->castExpression();

        if (nextCtxs.size() == 1) return ParseSoleCastOperand(nextCtxs[0], use);
        else if (nextCtxs.size() > 1)
        {
            auto firstNV = ParseCxxFoldOperand(Compiler(ctx), [&] {
                return ParseCastExpression(nextCtxs[0], false, ResultUse::Value);
            });
            ResolveGenericFunctionValueOperand(firstNV, nextCtxs[0]);
            NormalizeCxxReferenceNamed(ctx, firstNV);
            BindNullConditionalReceiver(firstNV, nextCtxs[0]);
            bool lu = firstNV.TypeAndValue.IsUnsignedInteger() != -1;
            bool lhsIsRvalue = firstNV.IsRvalue;
            llvm::Value* lvalue = LoadNamedVariable(firstNV);
            LLVMBackend::TypedValue arithRunning = NamedArithOperand(firstNV, lvalue);
            bool lhsCxxBraceInvalidConstant = firstNV.CxxBraceInvalidConstant;
            llvm::Value* lhsStorage = firstNV.Storage;
            llvm::Type* lhsRefType = nullptr;
            std::string lhsSourceTypeName = firstNV.TypeAndValue.TypeName;
            int firstPointerDepth = 0;
            bool firstElemPointer = false;
            std::string lhsArithIdentity = CxxScalarOperandIdentity(
                Compiler(ctx), firstNV.CxxArithIdentity, firstNV.TypeAndValue.TypeName, lvalue);
            std::string lhsNativeArithmeticTypeName;
            std::string leftLiteralIdentity = inCxxCallArgument_
                ? CxxArithmeticLiteralIdentity(nextCtxs[0])
                : CxxLiteralOperandIdentity(nextCtxs[0]);
            bool unsignedStorage = false;

            for (size_t i = 1; i < nextCtxs.size(); i++)
            {
                // Set again only by the built-in arithmetic arm below.
                std::string leftArith = !leftLiteralIdentity.empty() ? leftLiteralIdentity : lhsArithIdentity;
                std::string leftIdentity = !leftLiteralIdentity.empty() ? leftLiteralIdentity
                    : !lhsArithIdentity.empty() ? lhsArithIdentity : lhsSourceTypeName;
                std::string leftNativeIdentity = !lhsNativeArithmeticTypeName.empty()
                    ? lhsNativeArithmeticTypeName : lhsSourceTypeName;
                leftLiteralIdentity.clear();
                lhsArithIdentity.clear();
                const bool cxxOperatorArgument = inCxxCallArgument_
                    || (IsCxxOperatorClassOperand(Compiler(ctx), lvalue, lhsSourceTypeName)
                        && SoleTernaryExpression(nextCtxs[i]) != nullptr);
                auto rightNV = [&] {
                    CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                    return ParseCxxFoldOperand(Compiler(ctx), [&] {
                        return ParseCastExpression(nextCtxs[i], false, ResultUse::Value);
                    });
                }();
                ResolveGenericFunctionValueOperand(rightNV, nextCtxs[i]);
                NormalizeCxxReferenceNamed(ctx, rightNV);
                bool ru = rightNV.TypeAndValue.IsUnsignedInteger() != -1;
                llvm::Value* rvalue = LoadNamedVariable(rightNV);
                // A bit-field beside a scalar is a promoted int operand (C 6.3.1.1p2, clang).
                if (i == 1)
                {
                    const std::string promoted = PromoteBitfieldOperand(Compiler(ctx), firstNV, lvalue, lu,
                        rvalue, rightNV.TypeAndValue.TypeName);
                    if (!promoted.empty())
                    {
                        lhsSourceTypeName = leftArith = leftIdentity = leftNativeIdentity = promoted;
                        lhsStorage = nullptr;
                        lhsIsRvalue = true;
                    }
                }
                PromoteBitfieldOperand(Compiler(ctx), rightNV, rvalue, ru, lvalue, lhsSourceTypeName);
                CxxFoldSretScope foldSret(Compiler(ctx), i + 1 < nextCtxs.size());
                unsigned leftBits = BinaryOperandBits(lvalue);
                unsigned rightBits = BinaryOperandBits(rvalue);
                std::string op = ctx->children[i * 2 - 1]->getText();

                int rightDepth = 0;
                bool rightElemPointer = false;
                OperandPointerDepth(rightNV, rvalue, rightDepth, rightElemPointer);
                if (i == 1 && lvalue->getType()->isPointerTy())
                    OperandPointerDepth(firstNV, lvalue, firstPointerDepth, firstElemPointer);
                auto* overload = TryBinaryOperatorOverload(lvalue, op, rvalue, ctx, nullptr,
                                                              rightDepth, rightElemPointer,
                                                              lhsStorage, rightNV.Storage,
                                                              true, true, lhsIsRvalue,
                                                              rightNV.IsRvalue,
                                                              i == 1 ? firstNV.TypeAndValue.TypeName
                                                                     : std::string(),
                                                              rightNV.TypeAndValue.TypeName,
                                                              i == 1 ? firstPointerDepth : 0,
                                                              i == 1 && firstElemPointer,
                                                              std::string(), std::string(),
                                                              false, std::string(), std::string(),
                                                              false, {}, {}, false, leftArith,
                                                              rightNV.CxxArithIdentity, rightNV.IsExplicitMove, i == 1 && firstNV.IsExplicitMove,
                                                              i == 1 && firstNV.TypeAndValue.IsCxxNullptrT,
                                                              rightNV.TypeAndValue.IsCxxNullptrT,
                                                              false, i == 1 && firstNV.TypeAndValue.PointeeConstBit(),
                                                              i == 1 ? Compiler(ctx)->CxxOperandObjectCv(firstNV) : 0,
                                                              Compiler(ctx)->CxxOperandObjectCv(rightNV),
                                                              false, false, nullptr, nextCtxs[i],
                                                              rightNV.RarePtrs.get().BitfieldStorage);
                if (overload)
                {
                    LLVMBackend::NamedVariable resultNV;
                    resultNV.Primary = overload;
                    resultNV.TypeAndValue = Compiler(ctx)->lastCallReturnType;
                    DiagnoseVoidResultConsumed(ctx, resultNV, use, std::format("'operator{}'", op));
                }
                if (overload != nullptr)
                {
                    lhsCxxBraceInvalidConstant = lhsCxxBraceInvalidConstant
                        || rightNV.CxxBraceInvalidConstant;
                    lhsNativeArithmeticTypeName.clear();
                    CarryCxxOperatorResult(ctx, overload, i + 1 < nextCtxs.size(), lvalue,
                                           lhsStorage, lhsIsRvalue, lhsRefType,
                                           lhsSourceTypeName);
                    lhsNativeArithmeticTypeName = FloatingOperatorReturnName(
                        Compiler(ctx)->lastCallReturnType);
                    if (lhsNativeArithmeticTypeName == "longdouble") lhsArithIdentity = "longdouble";
                }
                else
                {
                    LLVMBackend::TypedValue arithLhs = ArithRunningOperand(arithRunning, lvalue);
                    arithLhs.isUnsigned = lu;
                    arithLhs.cxxBraceInvalidConstant = lhsCxxBraceInvalidConstant;
                    auto rightArith = NamedArithOperand(rightNV, rvalue);
                    rightArith.isUnsigned = ru;
                    const bool operationUnsigned = BinaryJoinIsUnsigned(lu, leftBits, ru, rightBits);
                    bool pureOperands = true;
                    for (size_t k = 0; k <= i; k++)
                        pureOperands = pureOperands && LLVMBackend::IsLiteralOperandText(nextCtxs[k]->getText());
                    const bool literalDivisor = LLVMBackend::IsLiteralOperandText(nextCtxs[i]->getText());
                    llvm::SaveAndRestore pureScope(Compiler(ctx)->pureLiteralDivide_, pureOperands);
                    llvm::SaveAndRestore divisorScope(Compiler(ctx)->literalDivisor_, literalDivisor);
                    // Only a non-literal divisor may name a type parameter; a literal one (`z / 0`) is still refused.
                    llvm::SaveAndRestore typeScope(Compiler(ctx)->typeDependentDivide_,
                        !activeTypeSubstitutions.empty() && !literalDivisor);
                    lvalue = Compiler(ctx)->CreateOperation(op, lvalue, rvalue, lu, ru);
                    const bool operationOverflow = CxxBraceSignedOperationOverflow(
                        op, arithLhs, rightArith, operationUnsigned, lvalue);
                    const auto* divisor = llvm::dyn_cast<llvm::ConstantFP>(rvalue);
                    const bool floatingDivisionByZero = op == "/"
                        && rvalue->getType()->isFloatingPointTy()
                        && divisor != nullptr && divisor->getValueAPF().isZero();
                    MarkCxxBraceBinaryUnsignedness(lvalue, operationUnsigned);
                    lhsCxxBraceInvalidConstant = lhsCxxBraceInvalidConstant
                        || rightArith.cxxBraceInvalidConstant || operationOverflow || floatingDivisionByZero;
                    arithRunning = ArithComputedOperand(lvalue, LLVMBackend::ArithResultNarrowWidth(
                        arithLhs, NamedArithOperand(rightNV, rvalue)));
                    arithRunning.cxxBraceInvalidConstant = lhsCxxBraceInvalidConstant;
                    lhsStorage = nullptr;
                    lhsIsRvalue = true;
                    lhsRefType = nullptr;
                    lhsSourceTypeName.clear();
                    lhsNativeArithmeticTypeName = lvalue != nullptr
                        ? ScalarArithmeticResultName(Compiler(ctx), leftNativeIdentity,
                            rightNV.TypeAndValue.TypeName, lvalue->getType())
                        : std::string();
                    lhsSourceTypeName = lhsNativeArithmeticTypeName;
                    if (lvalue != nullptr)
                    {
                        std::string rightIdentity = inCxxCallArgument_
                            ? CxxArithmeticLiteralIdentity(nextCtxs[i])
                            : CxxLiteralOperandIdentity(nextCtxs[i]);
                        if (rightIdentity.empty()) rightIdentity = rightNV.CxxArithIdentity;
                        if (rightIdentity.empty()) rightIdentity = rightNV.TypeAndValue.TypeName;
                        lhsArithIdentity = ScalarArithmeticResultName(Compiler(ctx), leftIdentity,
                            rightIdentity, lvalue->getType());
                    }
                }
                unsignedStorage = !overload && lvalue != nullptr && lvalue->getType()->isIntegerTy()
                    && lvalue->getType()->getIntegerBitWidth() < 32 && (lu || ru);
                // An overload's signedness is its RETURN type, not the operands' flags.
                lu = overload ? Compiler(ctx)->lastCallReturnType.IsUnsignedInteger() != -1
                              : BinaryJoinIsUnsigned(lu, leftBits, ru, rightBits);
            }

            LLVMBackend::TypedValue result{ lvalue, lu };
            result.arithNarrowWidth = ArithRunningOperand(arithRunning, lvalue).arithNarrowWidth;
            result.isRvalue = lhsIsRvalue;
            result.receiverStorage = lhsStorage;
            result.cxxRefValueType = lhsRefType;
            result.isAlias = lhsRefType != nullptr && !lhsSourceTypeName.empty();
            result.storage = result.isAlias ? lhsStorage : nullptr;
            result.sourceTypeName = lhsSourceTypeName;
            result.cxxArithIdentity = lhsArithIdentity;
            result.cxxBraceInvalidConstant = lhsCxxBraceInvalidConstant;
            if (!lhsNativeArithmeticTypeName.empty())
            {
                result.sourceType.mut().TypeName = lhsNativeArithmeticTypeName;
                result.hasSourceType = true;
            }
            result.isUnsignedStorage = unsignedStorage;
            return result;
        }

        LogErrorContext(ctx, "Multiplicative expression has no operands.");
        return {};
    }

/*
 * A cast operand can name no value at all, in which case ParseCastExpression used to reach
 * CreateCast with a null llvm::Value and SIGSEGV the compiler with zero diagnostic output.
 * Two outcomes are possible and both are handled here.
 *
 * A generic FUNCTION instantiation ('gid<double>') is the supportable one: the postfix walk
 * publishes it as an empty NamedVariable carrying only the mangled instantiation name, the
 * same convention the declarator and assignment paths already consume. It is a monomorphized
 * function symbol, so resolving it to its llvm::Function makes the cast behave exactly like a
 * cast of a plain named function - no gate is bypassed, the cast lands on the same
 * ParameterStoresData / RegisterCodeValueDataCast tail as '(void*)plainFn'.
 *
 * Everything else that reaches here (a type name, a namespace, a generic function template
 * with no type arguments) genuinely has no value, so it gets a located diagnostic.
 */
