#include "MainListener.h"
#include <charconv>
#include <optional>
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicInst.h>
#include "MainListener_ExpressionsShared.h"
#include "CxxSpelling.h"
static bool IsExplicitValueCastArmNode(antlr4::tree::ParseTree* node);

namespace {
bool IsCxxOperatorClassOperand(LLVMBackend* compiler, llvm::Value* value,
                               const std::string& sourceTypeName)
{
    if (compiler == nullptr) return false;
    if (!sourceTypeName.empty() && compiler->IsCxxRecord(sourceTypeName)) return true;
    auto* type = value != nullptr ? llvm::dyn_cast<llvm::StructType>(value->getType()) : nullptr;
    return type != nullptr && type->hasName() && compiler->IsCxxRecord(type->getName().str());
}

// HJLEFT: `ctx` is the whole (possibly parenthesized) LEFT operand of a binary operator or the
// operand of unary + - ~ !, the mirror of SoleTernaryExpression on the operand side.
bool IsSoleOperatorOperandTernary(CFlatParser::ConditionalExpressionContext* ctx,
                                  bool rightOperandToo = false,
                                  bool* compoundAssignmentLhs = nullptr)
{
    if (compoundAssignmentLhs != nullptr) *compoundAssignmentLhs = false;
    antlr4::tree::ParseTree* child = ctx;
    for (auto* node = ctx->parent; node != nullptr; child = node, node = node->parent)
    {
        auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
        if (rule == nullptr) return false;
        if (rule->children.size() == 1) continue;
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(rule);
            primary != nullptr && primary->children.size() == 3 && primary->expression() == child)
            continue;
        if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(rule);
            assignment != nullptr && assignment->unaryExpression() == child
            && assignment->assignmentOperator() != nullptr)
        {
            const bool isCompound = assignment->assignmentOperator()->getStart()->getType()
                != CFlatParser::Assign;
            if (compoundAssignmentLhs != nullptr) *compoundAssignmentLhs = isCompound;
            return isCompound && !rightOperandToo;
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(rule);
            unary != nullptr && unary->unaryOperator() != nullptr)
        {
            auto* unaryOp = unary->unaryOperator();
            return unary->castExpression() == child && unary->children.size() == 2
                && (unaryOp->Plus() || unaryOp->Minus() || unaryOp->Tilde() || unaryOp->Not());
        }
        const bool binary = RuleAs<CFlatParser::MultiplicativeExpressionContext>(rule)
            || RuleAs<CFlatParser::AdditiveExpressionContext>(rule)
            || RuleAs<CFlatParser::ShiftExpressionContext>(rule)
            || RuleAs<CFlatParser::SpaceshipExpressionContext>(rule)
            || RuleAs<CFlatParser::RelationalExpressionContext>(rule)
            || RuleAs<CFlatParser::EqualityExpressionContext>(rule)
            || RuleAs<CFlatParser::AndExpressionContext>(rule)
            || RuleAs<CFlatParser::ExclusiveOrExpressionContext>(rule)
            || RuleAs<CFlatParser::InclusiveOrExpressionContext>(rule)
            || RuleAs<CFlatParser::LogicalAndExpressionContext>(rule)
            || RuleAs<CFlatParser::LogicalOrExpressionContext>(rule);
        return binary && rule->children.size() >= 3
            && (rule->children[0] == child || rightOperandToo);
    }
    return false;
}

class ShortCircuitMovedStateScope
{
public:
    explicit ShortCircuitMovedStateScope(LLVMBackend* compiler) : compiler_(compiler)
    {
        compiler_->PushMovedStateMergeSnapshot();
    }

    ~ShortCircuitMovedStateScope()
    {
        if (compiler_ != nullptr) compiler_->DiscardMovedStateMergeSnapshot();
    }

    void Merge()
    {
        if (compiler_ == nullptr) return;
        compiler_->MergeMovedStateMergeSnapshot();
        compiler_ = nullptr;
    }

private:
    LLVMBackend* compiler_;
};

}

llvm::Value* MainListener::BoxTernaryThinArmToInterface(llvm::Value* thinValue, const std::string& interfaceName,
                                              std::string& armFailure) {
        auto* compiler = compilerLLVM;
        auto* fatTy = compiler->GetFatPtrType();
        if (auto* c = llvm::dyn_cast<llvm::Constant>(thinValue); c != nullptr && c->isNullValue())
            return llvm::Constant::getNullValue(fatTy);

        // The thin arm may itself be a slot-backed '??' (or a nested '?:'). Box that join at its
        // own resume block; the outer mixed ternary block is not a predecessor of the inner phi.
        if (!CollectPointerJoinArms(thinValue).empty())
        {
            if (auto* boxed = UpcastPointerJoinToInterface(thinValue, interfaceName,
                                                            &armFailure))
                return boxed;
            return nullptr;
        }

        ResolvedJoinArmClass resolved;
        std::string className = ResolveJoinArmClass(thinValue, resolved)
            ? resolved.Name : std::string();
        if (className.empty())
        {
            armFailure = "the arm's concrete class cannot be determined; bind the arm to a "
                         "local variable of the class type first";
            return nullptr;
        }
        if (!compiler->StructImplementsInterface(className, interfaceName))
        {
            armFailure = std::format("'{}' does not implement it", className);
            return nullptr;
        }
        auto* vtable = compiler->GetOrCreateVTable(className, interfaceName);
        auto* boxed = compiler->BuildInterfaceFatValue(vtable, thinValue);
        // Ledger which interface this box was built against, so the sibling fat arm's interface
        // (both arms now agree) survives to the eventual phi and the receiver's rebox check.
        compiler->RegisterFatInterfaceValueTypeName(boxed, interfaceName);

        // Carry the ownership verdict onto the box: a fat arm is scored owning only via the
        // owning-RETURN ledger (a struct is never an owning-POINTER temp).
        if (compiler->TernaryArmJoinsOwning(thinValue))
        {
            if (compiler->IsMovedOutPtrValue(thinValue))
                compiler->RegisterMovedOutPtrValue(boxed);
            else
                compiler->RegisterOwnedReturnTemp(boxed, "?:", LLVMBackend::TypeAndValue{});
        }
        // thinValue's move-of-borrow provenance is dropped here: unreachable today (scored
        // non-owning above already), and the ledger refuses a struct (boxed) regardless.
        return boxed;
    }

bool MainListener::RejectCodeValueTernaryStringArm(CFlatParser::ConditionalExpressionContext* ctx,
                                         llvm::Value* armValue, size_t armOccurrence) {
        auto* compiler = Compiler(ctx);
        // Runs after both arms are parsed, so the ambient id is the enclosing slot's again - the
        // arm answers under the id IT evaluated under (see joinArmOccurrences_).
        if (!compiler->JoinArmCarriesCodeValue(armValue, armOccurrence)) return false;
        LogErrorContext(ctx, "cannot convert a function-pointer or closure VALUE in a '?:' arm to "
            "'string' - code is not a NUL-terminated buffer; write an explicit '(char*)' cast if "
            "the raw code address is what you want");
        return true;
    }

static bool IsConditionalLiteralShape(antlr4::tree::ParseTree* operand)
{
    auto* node = operand;
    for (;;)
    {
        auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
        if (primary != nullptr)
        {
            if (primary->Constant() != nullptr) return true;
            if (primary->expression() != nullptr && primary->children.size() == 3)
            {
                node = primary->expression();
                continue;
            }
        }
        auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
        if (cast != nullptr && cast->DigitSequence() != nullptr) return true;
        auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
        if (unary != nullptr && unary->unaryOperator() != nullptr
            && unary->castExpression() != nullptr)
        {
            const size_t op = unary->unaryOperator()->getStart()->getType();
            if (op == CFlatParser::Plus || op == CFlatParser::Minus)
            {
                node = unary->castExpression();
                continue;
            }
        }
        auto* context = TreeAs<antlr4::ParserRuleContext>(node);
        if (context != nullptr && context->children.size() == 1)
        {
            node = context->children[0];
            continue;
        }
        return false;
    }
}

static std::string ConditionalLiteralIdentity(antlr4::tree::ParseTree* operand)
{
    auto* context = TreeAs<antlr4::ParserRuleContext>(operand);
    if (context == nullptr || !IsConditionalLiteralShape(operand)) return {};
    return CxxLiteralOperandIdentity(context);
}
static std::string ConditionalArithmeticLiteralIdentity(antlr4::tree::ParseTree* operand)
{
    auto* context = TreeAs<antlr4::ParserRuleContext>(operand);
    if (context == nullptr || !IsConditionalLiteralShape(operand)) return {};
    return CxxArithmeticLiteralIdentity(context);
}

// C typing of a native integer `?:` arm: a literal beside an int-or-wider non-literal arm is its C
// type (`k ? l : 1` is long; `k ? a8 : 1` keeps CFlat's narrow literal typing), an arithmetic arm
// its C identity when that lowers to the arm's own type.
static std::string NativeIntegerArmTypeName(LLVMBackend* compiler,
    const LLVMBackend::TypedValue& shape, antlr4::ParserRuleContext* arm,
    const LLVMBackend::TypedValue& otherShape, antlr4::ParserRuleContext* otherArm)
{
    auto integerLiteralIdentity = [](antlr4::tree::ParseTree* operand) {
        std::string literal = ConditionalLiteralIdentity(operand);
        return literal == "int" || literal == "u32" || literal == "long" || literal == "ulong"
            || literal == "i64" || literal == "u64" ? literal : std::string();
    };
    std::string literal = integerLiteralIdentity(arm);
    if (!literal.empty())
    {
        const bool otherWide = otherShape.value != nullptr && otherShape.value->getType()->isIntegerTy()
            && otherShape.value->getType()->getIntegerBitWidth() >= 32;
        const std::string otherLiteral = integerLiteralIdentity(otherArm);
        return otherWide && (otherLiteral.empty() || otherLiteral == literal) ? literal : std::string();
    }
    if (shape.cxxArithIdentity.empty() || shape.value == nullptr) return std::string();
    LLVMBackend::TypeAndValue identity;
    identity.TypeName = shape.cxxArithIdentity;
    llvm::Type* identityType = compiler->GetType(identity);
    return identityType != nullptr && identityType->isIntegerTy() && identityType == shape.value->getType()
        ? shape.cxxArithIdentity.get() : std::string();
}

// Overwrites `type` with the native C type of an integer arm (NativeIntegerArmTypeName), if any.
LLVM_ATTRIBUTE_NOINLINE static void ApplyNativeIntegerArmType(LLVMBackend* compiler,
    LLVMBackend::TypeAndValue& type, const LLVMBackend::TypedValue& shape, llvm::Value* value,
    antlr4::ParserRuleContext* arm, const LLVMBackend::TypedValue& otherShape,
    antlr4::ParserRuleContext* otherArm)
{
    if (value == nullptr || !value->getType()->isIntegerTy()) return;
    std::string name = NativeIntegerArmTypeName(compiler, shape, arm, otherShape, otherArm);
    if (name.empty()) return;
    type = LLVMBackend::TypeAndValue{};
    type.TypeName = std::move(name);
}

// A parenthesized `?:` arm returns the join just parsed by value: that join's element-borrow fact
// (set on lastTernaryJoinShape by ParseTernaryBranches) carries over to the arm.
static void CarryNestedTernaryBorrow(LLVMBackend* compiler, LLVMBackend::TypedValue& tv)
{
    const auto& nested = compiler->lastTernaryJoinShape;
    if (tv.value == nullptr || tv.value != nested.value) return;
    if (nested.stackCharBufferBorrow)
    {
        tv.stackCharBufferBorrow = true;
        tv.stackCharBufferSource = nested.stackCharBufferSource;
        tv.stackCharBufferScopeDepth = nested.stackCharBufferScopeDepth;
    }
    if (nested.borrowsOwnedElement)
    {
        tv.borrowsOwnedElement = true;
        tv.borrowedElementExternallyOwned = nested.borrowedElementExternallyOwned;
        tv.ownedElementContainer = nested.ownedElementContainer;
    }
    if (tv.viewFieldBorrow == 0) tv.viewFieldBorrow = nested.viewFieldBorrow;
}

// A view join takes the borrowed-field provenance of ANY arm that has one (true arm first), so
// a local assigned the join keeps it as `r = p->v` does (VIEWMOVE design record, 2026-11-27).
static void JoinConditionalViewFieldBorrow(LLVMBackend::TypedValue& result,
        const LLVMBackend::TypedValue& trueArm, const LLVMBackend::TypedValue& falseArm)
{
    if (result.value == nullptr || !result.value->getType()->isPointerTy()) return;
    result.viewFieldBorrow = trueArm.viewFieldBorrow != 0 ? trueArm.viewFieldBorrow
        : falseArm.viewFieldBorrow;
}

static void JoinConditionalStackCharBufferBorrow(LLVMBackend::TypedValue& result,
        const LLVMBackend::TypedValue& trueArm,
        const LLVMBackend::TypedValue& falseArm)
{
    if (result.value == nullptr) return;
    auto* stringViewType = llvm::StructType::getTypeByName(
        result.value->getType()->getContext(), "string_view");
    auto* stringType = llvm::StructType::getTypeByName(
        result.value->getType()->getContext(), "string");
    if (result.value->getType() != stringViewType && result.value->getType() != stringType)
        return;
    if (!trueArm.stackCharBufferBorrow && !falseArm.stackCharBufferBorrow) return;

    const LLVMBackend::TypedValue* source = trueArm.stackCharBufferBorrow ? &trueArm : &falseArm;
    if (falseArm.stackCharBufferBorrow
        && (!trueArm.stackCharBufferBorrow
            || falseArm.stackCharBufferScopeDepth > trueArm.stackCharBufferScopeDepth))
        source = &falseArm;
    result.stackCharBufferBorrow = true;
    result.stackCharBufferSource = source->stackCharBufferSource;
    result.stackCharBufferScopeDepth = std::max(
        trueArm.stackCharBufferBorrow ? trueArm.stackCharBufferScopeDepth : 0,
        falseArm.stackCharBufferBorrow ? falseArm.stackCharBufferScopeDepth : 0);
}

// Calls (postfix `(`) anywhere under node; an inner call of the same type would take the armed slot.
static int CountCallPostfixes(antlr4::tree::ParseTree* node)
{
    int count = 0;
    if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
        postfix != nullptr && !postfix->LeftParen().empty())
        ++count;
    if (auto* rule = TreeAs<antlr4::ParserRuleContext>(node))
        for (auto* child : rule->children)
            count += CountCallPostfixes(child);
    return count;
}

// A ternary arm that is exactly one call `f(..)` / `T(..)` with no wrapping operator and no nested call.
static bool TernaryArmIsSoleCall(antlr4::ParserRuleContext* arm)
{
    antlr4::tree::ParseTree* node = arm;
    while (auto* rule = TreeAs<antlr4::ParserRuleContext>(node))
    {
        if (rule->children.size() != 1) break;
        node = rule->children[0];
    }
    auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
    return postfix != nullptr && !postfix->RightParen().empty()
        && postfix->children.back() == postfix->RightParen().back()
        && CountCallPostfixes(arm) == 1;
}

// A sole-call arm whose callee returns, or a ctor-shaped `T(..)` constructs, exactly the declared type.
bool MainListener::SoleCallArmBuildsType(antlr4::ParserRuleContext* arm, const std::string& declaredType)
{
    auto* compiler = Compiler();
    const std::string want = compiler->ResolveTypeAlias(declaredType);
    const std::string inferred = SoleCallArmInferredType(arm);
    return !inferred.empty() && compiler->ResolveTypeAlias(inferred) == want;
}

std::string MainListener::SoleCallArmInferredType(antlr4::ParserRuleContext* arm)
{
    if (!TernaryArmIsSoleCall(arm)) return {};
    auto* compiler = Compiler();
    auto* node = static_cast<antlr4::tree::ParseTree*>(arm);
    while (auto* rule = TreeAs<antlr4::ParserRuleContext>(node))
    {
        if (rule->children.size() != 1) break;
        node = rule->children[0];
    }
    auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
    if (postfix == nullptr || postfix->primaryExpression() == nullptr
        || postfix->primaryExpression()->genericIdentifier() == nullptr
        || postfix->primaryExpression()->genericIdentifier()->Identifier() == nullptr
        || postfix->primaryExpression()->genericIdentifier()->genericTypeParameters() != nullptr
        || !postfix->Dot().empty() || !postfix->Arrow().empty() || !postfix->QuestionDot().empty()
        || !postfix->LeftBracket().empty())
        return {};
    const std::string callee = postfix->primaryExpression()->genericIdentifier()->Identifier()->getText();
    if (compiler->IsCFlatVariableBinding(callee)
        || compiler->FindScopedLocalOrArgumentNV(callee) != nullptr)
        return {};
    if (compiler->IsDataStructure(callee))
        return compiler->ResolveTypeAlias(callee);
    const auto* overloads = compiler->FindCFlatCallCandidates(callee);
    if (overloads == nullptr || overloads->empty()) return {};
    std::string result;
    for (const auto& candidate : *overloads)
    {
        if (candidate.ReturnType.Pointer || candidate.ReturnType.IsAlias
            || candidate.ReturnType.TypeName.empty())
            return {};
        const std::string candidateType = compiler->ResolveTypeAlias(candidate.ReturnType.TypeName);
        if (result.empty()) result = candidateType;
        else if (result != candidateType) return {};
    }
    return result;
}

std::string MainListener::NativeTernaryInferredType(antlr4::ParserRuleContext* arm)
{
    if (auto* cond = SoleTernaryExpression(arm))
    {
        const std::string trueType = NativeTernaryInferredType(cond->expression());
        const std::string falseType = NativeTernaryInferredType(cond->conditionalExpression());
        return !trueType.empty() && trueType == falseType ? trueType : std::string{};
    }
    return SoleCallArmInferredType(arm);
}

bool MainListener::NativeTernaryArmsBuildInPlace(antlr4::ParserRuleContext* arm,
                                                 const std::string& declaredType)
{
    if (auto* cond = SoleTernaryExpression(arm))
        return NativeTernaryArmsBuildInPlace(cond->expression(), declaredType)
            && NativeTernaryArmsBuildInPlace(cond->conditionalExpression(), declaredType);
    return SoleCallArmBuildsType(arm, declaredType);
}

// A `move x` ternary arm: the moved value, carrying any stack-buffer borrow of a nested ?:.
LLVM_ATTRIBUTE_NOINLINE LLVMBackend::TypedValue MainListener::ParseTernaryMoveArm(
        CFlatParser::MoveExpressionContext* moveCtx, antlr4::ParserRuleContext* armCtx) {
        auto named = ParseMoveExpression(moveCtx);
        auto value = TypedValueOfNamedOperand(named, armCtx);
        ProcessPlusPlus();
        CarryNestedTernaryBorrow(Compiler(armCtx), value);
        return value;
}

// A ternary under a compound `op=` (not `=`) with no call argument between: its selected slot is an operand.
static bool UnderCompoundAssignment(antlr4::tree::ParseTree* node)
{
        for (auto* parent = node->parent; parent != nullptr; parent = parent->parent)
        {
            if (RuleAs<CFlatParser::ArgumentNamedExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::ArgumentExpressionListContext>(parent) != nullptr)
                return false;
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(parent);
                HasAssignmentOperator(assignment))
                return assignment->assignmentOperator() != nullptr
                    && assignment->assignmentOperator()->getStart()->getType() != CFlatParser::Assign;
        }
        return false;
}

// A `?:` that is the RIGHT operand of a binary operator, shift, or assignment (`=`, `op=`). Its
// verdict is the C++ operand verdict: a cast arm makes the join a prvalue (clang). Climbs through
// parentheses and expression wrappers; an argument list or any other statement context stops it.
static bool IsOperatorRightOperand(antlr4::tree::ParseTree* node)
{
        antlr4::tree::ParseTree* child = node;
        for (auto* parent = node->parent; parent != nullptr; child = parent, parent = parent->parent)
        {
            if (RuleAs<CFlatParser::ArgumentNamedExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::ArgumentExpressionListContext>(parent) != nullptr)
                return false;
            auto indexOf = [&](antlr4::tree::ParseTree* at) {
                for (size_t i = 0; i < parent->children.size(); ++i)
                    if (parent->children[i] == at) return i;
                return size_t(0);
            };
            if (RuleAs<CFlatParser::MultiplicativeExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::AdditiveExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::ShiftExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::EqualityExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::RelationalExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::AndExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::ExclusiveOrExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::InclusiveOrExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::LogicalAndExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::LogicalOrExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::SpaceshipExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::TypeCheckExpressionContext>(parent) != nullptr)
            {
                if (parent->children.size() > 1) return indexOf(child) > 0;
                continue;   // a pass-through level with no operator
            }
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(parent);
                assignment != nullptr && HasAssignmentOperator(assignment))
                return indexOf(child) > 0;
            if (RuleAs<CFlatParser::ConditionalExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::AssignmentExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::ExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::PrimaryExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::PostfixExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::UnaryExpressionContext>(parent) != nullptr
                || RuleAs<CFlatParser::CastExpressionContext>(parent) != nullptr)
                continue;
            return false;
        }
        return false;
}

// The poison read of an incomplete (unsized) C++ class: its only address is the arm's storage.
static bool IsIncompleteRecordPoison(const llvm::Value* value)
{
        return value != nullptr && llvm::isa<llvm::PoisonValue>(value)
            && value->getType()->isStructTy() && !value->getType()->isSized();
}

// A ternary arm parsed for its VALUE. Same lowering as ParseExpression (which forwards a
// non-assignment expression straight to ParseConditionalExpression), but it keeps the arm's
// signedness so the join can zero-extend an unsigned arm instead of sign-extending it.
// A `?:` arm whose constant condition does not take it: `arm` is the arm, its parent the `?:` owner.
// The `??` form has no constant arm, so it never reports one.
static bool TernaryArmNotTaken(LLVMBackend* compiler, antlr4::ParserRuleContext* arm, bool trueArm)
{
    auto* owner = RuleAs<CFlatParser::ConditionalExpressionContext>(arm->parent);
    if (owner == nullptr || owner->expression() == nullptr || owner->logicalOrExpression() == nullptr) return false;
    const auto folded = FoldGuardCondition(compiler, owner->logicalOrExpression());
    return folded && (trueArm ? *folded == 0 : *folded != 0);
}

// A right operand of `&&` / `||` after an earlier operand that already decides the result never runs.
// `decisive` is the value that short-circuits: 0 for `&&`, nonzero for `||`.
static bool ShortCircuitedOperand(LLVMBackend* compiler, antlr4::ParserRuleContext* operand, bool andOperand)
{
    if (andOperand)
    {
        auto* chain = RuleAs<CFlatParser::LogicalAndExpressionContext>(operand->parent);
        if (chain == nullptr) return false;
        for (auto* earlier : chain->inclusiveOrExpression())
        {
            if (earlier == operand) break;
            const auto folded = FoldGuardCondition(compiler, earlier);
            if (folded && *folded == 0) return true;
        }
        return false;
    }
    auto* chain = RuleAs<CFlatParser::LogicalOrExpressionContext>(operand->parent);
    if (chain == nullptr) return false;
    for (auto* earlier : chain->logicalAndExpression())
    {
        if (earlier == operand) break;
        const auto folded = FoldGuardCondition(compiler, earlier);
        if (folded && *folded != 0) return true;
    }
    return false;
}

LLVM_ATTRIBUTE_NOINLINE LLVMBackend::TypedValue MainListener::ParseTernaryArmExpression(
        CFlatParser::ExpressionContext* ctx) {
        LLVMBackend::ConstantDeadArmScope deadArm(Compiler(ctx), TernaryArmNotTaken(Compiler(ctx), ctx, true));
        auto* assignCtx = ctx->assignmentExpression();
        auto* bareIdentifier = BareIdentifierInExpression(ctx);
        if (assignCtx != nullptr && !HasAssignmentOperator(assignCtx))
            if (auto* move = TopLevelMoveExpression(ctx))
                return ParseTernaryMoveArm(move, ctx);
        if (assignCtx != nullptr && !HasAssignmentOperator(assignCtx)
            && assignCtx->conditionalExpression() != nullptr
            && bareIdentifier == nullptr)
        {
            auto tv = ParseConditionalExpression(assignCtx->conditionalExpression());
            ProcessPlusPlus();
            CarryNestedTernaryBorrow(Compiler(ctx), tv);
            return tv;
        }
        // ALIASFN2: an alias whose Storage is a function's code address joins as a slot holding it,
        // so the storage join never mixes code with pointer slots.
        auto spillFunctionReferenceCode = [&](LLVMBackend::NamedVariable& named) {
            if (!named.CxxFunctionReferenceStorageIsCode || named.Storage == nullptr) return;
            auto* slot = Compiler(ctx)->AllocaAtEntry(named.Storage->getType(), nullptr, "fnref.arm");
            Compiler(ctx)->builder->CreateStore(named.Storage, slot);
            named.Storage = slot;
            named.CxxFunctionReferenceStorageIsCode = false;
        };
        if (assignCtx != nullptr && !HasAssignmentOperator(assignCtx)
            && bareIdentifier != nullptr)
        {
            auto named = ParseAssignmentExpressionNamed(assignCtx);
            spillFunctionReferenceCode(named);
            return TypedValueOfNamedOperand(named, ctx);
        }
        auto named = ParseAssignmentExpressionNamed(assignCtx);
        spillFunctionReferenceCode(named);
        auto tv = TypedValueOfNamedOperand(named, ctx);
        ProcessPlusPlus();
        auto* value = tv.value;
        EnsureOperatorBoolForValue(value);
        tv.value = value;
        tv.isAlias = tv.value != nullptr && Compiler(ctx)->IsAliasValue(tv.value);
        CarryNestedTernaryBorrow(Compiler(ctx), tv);
        return tv;
}

bool MainListener::IsDefaultOnlyExpression(antlr4::ParserRuleContext* ctx,
        bool allowParentheses) const {
        if (ctx == nullptr) return false;
        bool sawDefault = false;
        std::function<bool(antlr4::tree::ParseTree*)> onlyDefault =
            [&](antlr4::tree::ParseTree* node) {
                if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
                {
                    const size_t tokenType = terminal->getSymbol()->getType();
                    if (tokenType == CFlatParser::Default && !sawDefault)
                    {
                        sawDefault = true;
                        return true;
                    }
                    return allowParentheses && (tokenType == CFlatParser::LeftParen
                        || tokenType == CFlatParser::RightParen);
                }
                for (auto* child : node->children)
                    if (!onlyDefault(child)) return false;
                return true;
            };
        return onlyDefault(ctx) && sawDefault;
}

static bool IsParenTerminal(antlr4::tree::ParseTree* node, size_t tokenType)
{
        auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
        return terminal != nullptr && terminal->getSymbol()->getType() == tokenType;
}

/*
 * TERNARY: how a postfix expression roots in a call result: 0 not call-rooted (or reached through
 * an arrow / `?.` after the call, a place), 1 ends in a call, 2 a member / element of a call result.
 * A parenthesized base (`(mk(1)).a`) carries the kind of the expression inside the parentheses.
 */
// TERNARY2: proves a paren `?:` base is a class prvalue from its leaves' evaluated categories.
using PrvalueJoinTest = std::function<bool(CFlatParser::ConditionalExpressionContext*)>;
static int CallRootedPostfixKind(CFlatParser::PostfixExpressionContext* postfix,
                                 const PrvalueJoinTest* prvalueJoin = nullptr);

// TERNARY3: `*` of a postfix expression (`*ptrH()`), through single-child rules.
static bool IsDerefPostfixShape(antlr4::tree::ParseTree* node)
{
        while (node != nullptr)
        {
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
                unary != nullptr && unary->unaryOperator() != nullptr)
                return unary->unaryOperator()->children.size() == 1
                    && IsParenTerminal(unary->unaryOperator()->children[0], CFlatParser::Star)
                    && SolePostfixExpressionShape(unary->castExpression()) != nullptr;
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr || rule->children.size() != 1) return false;
            node = rule->children[0];
        }
        return false;
}

// TERNARY2 / TERNARY3: a `?:` whose leaves (nested too) are calls or places (`x`, `p->f`, `*p()`), at
// least one ending in a call, by spelling; the leaves' evaluated categories decide prvalue-ness.
static bool IsCallLeafTernary(CFlatParser::ConditionalExpressionContext* cond, bool* sawCall = nullptr)
{
        bool localCall = false;
        bool& call = sawCall != nullptr ? *sawCall : localCall;
        for (antlr4::tree::ParseTree* arm : { static_cast<antlr4::tree::ParseTree*>(cond->expression()),
                 static_cast<antlr4::tree::ParseTree*>(cond->conditionalExpression()) })
        {
            if (auto* nested = ArmTernaryThroughParens(arm))
            {
                if (!IsCallLeafTernary(nested, &call)) return false;
                continue;
            }
            if (auto* leaf = SolePostfixExpressionShape(arm))
            {
                const int kind = CallRootedPostfixKind(leaf);
                call = call || kind == 1;
                if (kind == 2) return false;
            }
            else if (!IsDerefPostfixShape(arm))
                return false;
        }
        return sawCall != nullptr || call;
}

static int CallRootedPostfixKind(CFlatParser::PostfixExpressionContext* postfix,
                                 const PrvalueJoinTest* prvalueJoin)
{
        bool sawCall = false, sawAccess = false;
        if (auto* primary = postfix->primaryExpression();
            primary != nullptr && primary->expression() != nullptr)
        {
            if (auto* inner = SolePostfixExpressionShape(primary->expression()))
            {
                const int innerKind = CallRootedPostfixKind(inner, prvalueJoin);
                sawCall = innerKind != 0;
                sawAccess = innerKind == 2;
            }
            // TERNARY2: `((j ? mk(3) : mk(4))).a` roots in the selected call result like `(mk(3)).a`
            // only when every leaf is proven a prvalue (a reference-returning leaf is a place).
            else if (primary->children.size() == 3 && prvalueJoin != nullptr
                && IsParenTerminal(primary->children[0], CFlatParser::LeftParen))
                if (auto* cond = ArmTernaryThroughParens(primary->expression());
                    cond != nullptr && IsCallLeafTernary(cond) && (*prvalueJoin)(cond))
                    sawCall = true;
        }
        for (size_t i = 1; i < postfix->children.size(); ++i)
        {
            auto* terminal = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
            if (terminal == nullptr) continue;
            const auto type = terminal->getSymbol()->getType();
            if (type == CFlatParser::LeftParen) { sawCall = true; sawAccess = false; }
            else if (sawCall && (type == CFlatParser::Arrow || type == CFlatParser::QuestionDot))
                return 0;
            else if (sawCall && (type == CFlatParser::Dot || type == CFlatParser::LeftBracket))
                sawAccess = true;
        }
        return !sawCall ? 0 : sawAccess ? 2 : 1;
}

/*
 * TERNARY: a `?:` arm spelled as an xvalue of class type - `move x`, or a member / element of a
 * call result (`mk(1).d`, `mkHA(1).a[0]`, `(mk(1)).d`) - through single-child rules and whole-arm
 * parentheses. Returns 1 for that shape, -1 for `move` of a call-rooted operand (vetoes the pair),
 * 0 otherwise.
 */
static int ClassXvalueArmShape(antlr4::tree::ParseTree* node, const PrvalueJoinTest* prvalueJoin = nullptr)
{
        while (node != nullptr)
        {
            // `move` of a place; `move mk().a` keeps the join path (the slot claim refuses it).
            if (auto* moved = RuleAs<CFlatParser::MoveExpressionContext>(node))
            {
                auto* operand = SolePostfixExpressionShape(moved->unaryExpression());
                if (operand == nullptr) return 0;
                for (size_t i = 1; i < operand->children.size(); ++i)
                    if (IsParenTerminal(operand->children[i], CFlatParser::LeftParen)) return -1;
                return CallRootedPostfixKind(operand, prvalueJoin) != 0 ? -1 : 1;
            }
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
            {
                if (postfix->primaryExpression() != nullptr
                    && postfix->primaryExpression()->expression() != nullptr
                    && postfix->children.size() == 1)
                {
                    node = postfix->primaryExpression()->expression();
                    continue;
                }
                return CallRootedPostfixKind(postfix, prvalueJoin) == 2 ? 1 : 0;
            }
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr) return 0;
            if (rule->children.size() == 1) { node = rule->children.front(); continue; }
            if (rule->children.size() == 3
                && IsParenTerminal(rule->children[0], CFlatParser::LeftParen)
                && IsParenTerminal(rule->children[2], CFlatParser::RightParen))
            {
                node = rule->children[1];
                continue;
            }
            return 0;
        }
        return 0;
}

// TERNARY: an arm pair with a class xvalue arm and no `move` of a call result on either side.
static bool IsClassXvalueArmPair(antlr4::tree::ParseTree* first, antlr4::tree::ParseTree* second,
                                 const PrvalueJoinTest* prvalueJoin = nullptr)
{
        const int a = ClassXvalueArmShape(first, prvalueJoin), b = ClassXvalueArmShape(second, prvalueJoin);
        return (a > 0 || b > 0) && a >= 0 && b >= 0;
}

static bool IsJoinOperandOfExplicitCast(antlr4::ParserRuleContext* ctx)
{
        antlr4::tree::ParseTree* child = ctx;
        for (auto* up = ctx == nullptr ? nullptr : ctx->parent; up != nullptr;
             child = up, up = up->parent)
        {
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(up);
                cast != nullptr && cast->castTypeName() != nullptr)
                return cast->castExpression() != nullptr
                    && child == static_cast<antlr4::tree::ParseTree*>(cast->castExpression());
            auto* rule = TreeAs<antlr4::ParserRuleContext>(up);
            if (rule == nullptr) return false;
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(rule))
            {
                const bool ternaryArm = conditional->Question() != nullptr
                    && (child == conditional->expression()
                        || child == conditional->conditionalExpression());
                const bool coalesceArm = conditional->QuestionQuestion() != nullptr
                    && (child == conditional->children.front()
                        || child == conditional->conditionalExpression());
                if (ternaryArm || coalesceArm) continue;
            }
            if (rule->children.size() == 1) continue;
            if (rule->children.size() == 3 && rule->children[1] == child
                && IsParenTerminal(rule->children[0], CFlatParser::LeftParen)
                && IsParenTerminal(rule->children[2], CFlatParser::RightParen))
                continue;
            return false;
        }
        return false;
}

bool MainListener::IsSameTypeCastOfDefault(antlr4::ParserRuleContext* ctx,
        const std::string& typeName)
{
        for (antlr4::tree::ParseTree* node = ctx; node != nullptr; )
        {
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
                cast != nullptr && cast->castTypeName() != nullptr
                    && cast->castExpression() != nullptr && !CastIsCallSpelling(cast))
            {
                const auto castType = ParseCastTypeName(cast->castTypeName(), false, cast);
                return !castType.Pointer && !castType.ElemPointer && !castType.IsArrayView
                    && Compiler(cast)->ResolveTypeAlias(castType.TypeName)
                        == Compiler(cast)->ResolveTypeAlias(typeName)
                    && IsDefaultOnlyExpression(cast->castExpression(), true);
            }
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr) return false;
            if (rule->children.size() == 1)
            {
                node = rule->children.front();
                continue;
            }
            if (rule->children.size() == 3
                && IsParenTerminal(rule->children[0], CFlatParser::LeftParen)
                && IsParenTerminal(rule->children[2], CFlatParser::RightParen))
            {
                node = rule->children[1];
                continue;
            }
            return false;
        }
        return false;
}

// True when `ctx` is an operand arm of a '?:' that is the WHOLE of a call argument, possibly through
// parentheses and typeName casts. Type-blind: the destination type is not consulted.
bool MainListener::IsTernaryArmOfCallArgument(antlr4::ParserRuleContext* ctx)
{
        antlr4::tree::ParseTree* node = ctx != nullptr ? ctx->parent : nullptr;
        antlr4::tree::ParseTree* child = ctx;
        for (; node != nullptr; child = node, node = node->parent)
        {
            auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
            if (conditional != nullptr && conditional->Question() != nullptr
                && child != conditional->children.front())
                break;
        }
        if (node == nullptr) return false;
        // Only pass-through rules, parentheses and casts may separate the '?:' from the argument.
        child = node;
        for (auto* up = node->parent; up != nullptr; child = up, up = up->parent)
        {
            if (IsCallArgumentNode(up)) return true;
            // A cast rule without a typeName is a plain pass-through, like any single-child rule.
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(up);
                cast != nullptr && cast->castTypeName() != nullptr)
            {
                if (cast->castExpression() != nullptr
                    && child == static_cast<antlr4::tree::ParseTree*>(cast->castExpression()))
                    continue;
                return false;
            }
            auto* rule = TreeAs<antlr4::ParserRuleContext>(up);
            if (rule == nullptr) return false;
            if (rule->children.size() == 1) continue;
            if (rule->children.size() == 3 && rule->children[1] == child
                && IsParenTerminal(rule->children[0], CFlatParser::LeftParen)
                && IsParenTerminal(rule->children[2], CFlatParser::RightParen))
                continue;
            return false;
        }
        return false;
}

bool MainListener::HasDefaultOnlyTernaryArm(antlr4::ParserRuleContext* ctx) const
{
        auto containsDefaultTernary = [&](auto&& self, antlr4::tree::ParseTree* node) -> bool {
            if (node == nullptr) return false;
            if (auto* ternary = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
                ternary != nullptr && ternary->Question() != nullptr)
                return IsDefaultOnlyExpression(ternary->expression())
                    || IsDefaultOnlyExpression(ternary->conditionalExpression())
                    || self(self, ternary->expression())
                    || self(self, ternary->conditionalExpression());

            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr) return false;
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(rule);
                cast != nullptr && cast->castTypeName() != nullptr && cast->castExpression() != nullptr)
                return self(self, cast->castExpression());
            if (rule->children.size() == 1)
                return self(self, rule->children.front());
            if (rule->children.size() == 3
                && IsParenTerminal(rule->children[0], CFlatParser::LeftParen)
                && IsParenTerminal(rule->children[2], CFlatParser::RightParen))
                return self(self, rule->children[1]);
            return false;
        };
        return containsDefaultTernary(containsDefaultTernary, ctx);
}

bool MainListener::IsCommaListArgument(antlr4::ParserRuleContext* ctx) const
{
        for (antlr4::tree::ParseTree* node = ctx; node != nullptr;)
        {
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
                primary != nullptr && primary->tupleExpression() != nullptr)
                return true;
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr) return false;
            if (rule->children.size() == 1)
                node = rule->children.front();
            else if (rule->children.size() == 3
                && IsParenTerminal(rule->children[0], CFlatParser::LeftParen)
                && IsParenTerminal(rule->children[2], CFlatParser::RightParen))
                node = rule->children[1];
            else
                return false;
        }
        return false;
}

/*
 * T418: the `?:` of a C++ call argument, through parentheses: `c ? default : x`, `(c ? x : default)`.
 * Null for anything else (an assignment, a cast, a comma list).
 */
static CFlatParser::ConditionalExpressionContext* DeferrableTernaryNode(antlr4::tree::ParseTree* node)
{
        while (node != nullptr)
        {
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
                conditional != nullptr && conditional->Question() != nullptr)
                return conditional;
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
                HasAssignmentOperator(assignment))
                return nullptr;
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr) return nullptr;
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(rule);
                primary != nullptr && primary->expression() != nullptr)
            {
                node = primary->expression();
                continue;
            }
            if (rule->children.size() != 1) return nullptr;
            node = rule->children.front();
        }
        return nullptr;
}

static bool CxxInertLocalReadType(LLVMBackend* compiler,
                                  const LLVMBackend::TypeAndValue& type,
                                  bool condition)
{
        if (type.Pointer || type.PointerDepth != 0) return true;
        if (condition) return type.IsPrimitive();
        if (compiler->IsForeignNontrivialCxxClass(type.TypeName)) return true;
        return !compiler->IsDataStructure(compiler->ResolveTypeAlias(type.TypeName));
}

static bool ResolveCxxDeferredLocalField(
        LLVMBackend* compiler,
        antlr4::tree::ParseTree* node,
        LLVMBackend::NamedVariable& container,
        LLVMBackend::DeclTypeAndValue& field,
        CFlatParser::PostfixExpressionContext** outPostfix = nullptr)
{
        container = {};
        field = {};
        if (outPostfix != nullptr) *outPostfix = nullptr;
        auto* postfix = SolePostfixExpressionShape(node);
        if (postfix == nullptr || postfix->children.size() != 3
            || postfix->argumentExpressionList().size() != 0
            || postfix->expression().size() != 0
            || postfix->memberNameToken().size() != 1
            || postfix->genericTypeParameters().size() != 0)
            return false;
        auto* primary = postfix->primaryExpression();
        auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
        auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[2]);
        auto* memberIdentifier = member != nullptr ? member->Identifier() : nullptr;
        auto* memberOperator = TreeAs<antlr4::tree::TerminalNode>(postfix->children[1]);
        if (generic == nullptr || generic->genericTypeParameters() != nullptr
            || memberIdentifier == nullptr || memberOperator == nullptr
            || memberOperator->getSymbol()->getType() != CFlatParser::Dot)
            return false;
        auto* baseIdentifier = generic->Identifier();
        if (baseIdentifier == nullptr) return false;
        auto local = compiler->GetScopedLocalOrArgument(baseIdentifier->getText());
        if (local.Storage == nullptr || local.TypeAndValue.Pointer
            || local.TypeAndValue.PointerDepth != 0 || local.TypeAndValue.IsAlias
            || !CxxInertLocalReadType(compiler, local.TypeAndValue, false))
            return false;
        auto structure = compiler->GetDataStructure(local.TypeAndValue.TypeName);
        if (structure.StructType == nullptr)
            structure = compiler->GetDataStructure(compiler->ResolveTypeAlias(local.TypeAndValue.TypeName));
        if (structure.StructType == nullptr) return false;
        const std::string& memberName = memberIdentifier->getText();
        for (const auto& candidate : structure.StructFields)
        {
            if (candidate.VariableName != memberName) continue;
            if (candidate.Pointer || candidate.PointerDepth != 0 || candidate.ElemPointer
                || candidate.IsAlias || candidate.IsArrayView || candidate.ConstArraySize != 0
                || !compiler->IsForeignNontrivialCxxClass(candidate.TypeName))
                return false;
            container = std::move(local);
            field = candidate;
            if (outPostfix != nullptr) *outPostfix = postfix;
            return true;
        }
        return false;
}

/*
 * T518: a sole zero-argument call of a CFlat function returning a nontrivial C++ class by value.
 * The wrapper calls it through a function pointer only in its selected arm (guaranteed elision).
 */
bool MainListener::ResolveCxxDeferredCallArm(antlr4::tree::ParseTree* node,
        LLVMBackend::NamedVariable& callable, LLVMBackend::TypeAndValue& returnType)
{
        callable = {};
        returnType = {};
        auto* postfix = SolePostfixExpressionShape(node);
        if (postfix == nullptr || postfix->LeftParen().size() != 1
            || postfix->RightParen().empty()
            || postfix->children.back() != postfix->RightParen().back()
            || postfix->argumentExpressionList().size() != 1
            || !postfix->argumentExpressionList().front()->argumentNamedExpression().empty()
            || CountCallParens(postfix) != 1)
            return false;
        auto* primary = postfix->primaryExpression();
        auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
        // A qualified callee (`ns.f()`, `T.make()`) is no CFlat function designator.
        if (generic == nullptr || generic->genericTypeParameters() != nullptr
            || generic->Identifier() == nullptr || !postfix->memberNameToken().empty())
            return false;
        auto resolved = ParseIdentifier(generic->Identifier());
        auto* function = resolved.Primary != nullptr
            ? llvm::dyn_cast<llvm::Function>(resolved.Primary->stripPointerCasts()) : nullptr;
        auto* compiler = Compiler();
        const auto* symbol = compiler->FindSymbolForFunction(function);
        if (symbol == nullptr || symbol->IsCxx || symbol->IsMethod || symbol->Variadic
            || !symbol->Parameters.empty() || symbol->ReturnType.Pointer
            || symbol->ReturnType.PointerDepth != 0 || symbol->ReturnType.IsAlias
            || !compiler->IsForeignNontrivialCxxReturnClass(symbol->ReturnType.TypeName))
            return false;
        callable.Primary = function;
        callable.BaseType = function->getType();
        callable.TypeAndValue = compiler->FuncPtrSigOfSymbol(*symbol);
        callable.CallerName = symbol->SourceName;
        callable.IsRvalue = true;
        returnType = symbol->ReturnType;
        return true;
}

// TERNELIDE: the prefix `*` expression that is the whole arm (single-child layers only), else null.
static CFlatParser::UnaryExpressionContext* SoleCxxBraceArmDeref(antlr4::tree::ParseTree* node)
{
        for (auto* step = node; step != nullptr;)
        {
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(step))
                return unary->children.size() == 2 && unary->unaryOperator() != nullptr
                    && unary->unaryOperator()->Star() != nullptr && unary->castExpression() != nullptr
                    ? unary : nullptr;
            auto* rule = TreeAs<antlr4::ParserRuleContext>(step);
            step = rule != nullptr && rule->children.size() == 1 ? rule->children[0] : nullptr;
        }
        return nullptr;
}

MainListener::CxxBraceTernaryArm MainListener::ClassifyCxxBraceTernaryArm(
        antlr4::tree::ParseTree* node, const std::string& targetType)
{
        auto* compiler = Compiler();
        const std::string target = compiler->ResolveTypeAlias(targetType);
        if (target.empty() || !compiler->IsForeignNontrivialCxxClass(target))
            return CxxBraceTernaryArm::None;
        {
            LLVMBackend::NamedVariable callable;
            LLVMBackend::TypeAndValue result;
            if (ResolveCxxDeferredCallArm(node, callable, result))
                return compiler->ResolveTypeAlias(result.TypeName) == target
                    || (cxxBraceTernaryOwnClassArms_
                        && compiler->IsForeignNontrivialCxxClass(compiler->ResolveTypeAlias(result.TypeName)))
                    ? CxxBraceTernaryArm::Designator : CxxBraceTernaryArm::None;
        }
        auto byValueTarget = [&](const auto& type) {
            return !type.Pointer && type.PointerDepth == 0 && !type.ElemPointer && !type.IsAlias
                && !type.IsRvalueRef && !type.IsArrayView && type.ConstArraySize == 0
                && compiler->ResolveTypeAlias(type.TypeName) == target;
        };
        // `*p` of a live `T*` local: the wrapper copies the pointee.
        if (auto* deref = SoleCxxBraceArmDeref(node))
        {
            auto* identifier = BareIdentifierInExpression(deref->castExpression());
            const auto* local = identifier != nullptr
                ? compiler->FindLiveNamedVariable(identifier->getText()) : nullptr;
            if (local == nullptr || local->Storage == nullptr) return CxxBraceTernaryArm::None;
            const auto& type = local->TypeAndValue;
            return type.Pointer && type.PointerDepth == 1 && !type.ElemPointer && !type.IsAlias
                && !type.IsArrayView && type.ConstArraySize == 0 && !type.IsFunctionPointer
                && compiler->ResolveTypeAlias(type.TypeName) == target
                ? CxxBraceTernaryArm::Place : CxxBraceTernaryArm::None;
        }
        // `o.f` of a by-value local whose field has the target class.
        {
            LLVMBackend::NamedVariable container;
            LLVMBackend::DeclTypeAndValue field;
            if (ResolveCxxDeferredLocalField(compiler, node, container, field))
                return byValueTarget(field) ? CxxBraceTernaryArm::Place : CxxBraceTernaryArm::None;
        }
        // A live local of the target class (not a reference or pointer): the wrapper copies it.
        if (auto* identifier = BareIdentifierInExpression(node))
        {
            const auto* local = compiler->FindLiveNamedVariable(identifier->getText());
            if (local == nullptr)
            {
                // An implicit-`this` field of the target class.
                const LLVMBackend::StructData* owner = nullptr;
                int index = -1;
                const LLVMBackend::BitfieldInfo* bitfield = nullptr;
                if (compiler->FindImplicitThisField(identifier->getText(), &owner, &index, &bitfield)
                    == nullptr || owner == nullptr || bitfield != nullptr || index < 0
                    || static_cast<size_t>(index) >= owner->StructFields.size())
                    return CxxBraceTernaryArm::None;
                return byValueTarget(owner->StructFields[index])
                    ? CxxBraceTernaryArm::Place : CxxBraceTernaryArm::None;
            }
            if (local->Storage == nullptr) return CxxBraceTernaryArm::None;
            const auto& type = local->TypeAndValue;
            return !type.Pointer && type.PointerDepth == 0 && !type.IsAlias && !type.IsRvalueRef
                && !type.IsArrayView && type.ConstArraySize == 0
                && compiler->ResolveTypeAlias(type.TypeName) == target
                ? CxxBraceTernaryArm::Place : CxxBraceTernaryArm::None;
        }
        if (IsCxxBraceDeferrableConstruction(node))
        {
            auto* construction = SolePostfixExpressionShape(node);
            if (construction == nullptr || construction->argumentExpressionList().size() != 1
                || CxxBraceDeferrableConstructionClass(node) != target || HasCxxClassPrvalueArgument(node))
                return CxxBraceTernaryArm::None;
            // Literals, scalar locals and non-class calls only: no class argument to copy or move.
            for (auto* argument : construction->argumentExpressionList().front()->argumentNamedExpression())
            {
                auto* value = argument->assignmentExpression();
                if (argument->Identifier() != nullptr || value == nullptr
                    || TopLevelMoveExpression(value) != nullptr)
                    return CxxBraceTernaryArm::None;
                if (auto* name = BareIdentifierInExpression(value))
                {
                    const auto* local = compiler->FindLiveNamedVariable(name->getText());
                    if (local == nullptr || local->TypeAndValue.IsAlias
                        || (!local->TypeAndValue.Pointer
                            && compiler->IsCxxRecord(compiler->ResolveTypeAlias(local->TypeAndValue.TypeName))))
                        return CxxBraceTernaryArm::None;
                }
            }
            return CxxBraceTernaryArm::Construction;
        }
        auto* postfix = SolePostfixExpressionShape(node);
        if (postfix == nullptr || !PostfixExpressionEndsInCall(postfix)
            || postfix->primaryExpression() == nullptr || postfix->LeftParen().size() != 1
            || postfix->argumentExpressionList().size() != 1 || !postfix->Arrow().empty()
            || !postfix->QuestionDot().empty() || !postfix->LeftBracket().empty()
            || postfix->Dot().size() != postfix->memberNameToken().size())
            return CxxBraceTernaryArm::None;
        auto* generic = postfix->primaryExpression()->genericIdentifier();
        if (generic == nullptr || generic->Identifier() == nullptr
            || generic->genericTypeParameters() != nullptr)
            return CxxBraceTernaryArm::None;
        const auto arguments = postfix->argumentExpressionList().front()->argumentNamedExpression();
        for (auto* argument : arguments)
            if (argument->Identifier() != nullptr || argument->assignmentExpression() == nullptr)
                return CxxBraceTernaryArm::None;
        const std::string rootName = generic->Identifier()->getText();
        std::vector<LLVMBackend::FunctionSymbol> receiverCandidates;
        const std::vector<LLVMBackend::FunctionSymbol>* overloads = nullptr;
        size_t self = 0;
        if (compiler->IsCFlatVariableBinding(rootName))
        {
            // TERNELIDE: `o.m(..)` on a by-value C++ class local: its projected C++ methods.
            const auto* receiver = compiler->FindLiveNamedVariable(rootName);
            if (receiver == nullptr || receiver->Storage == nullptr || postfix->memberNameToken().size() != 1)
                return CxxBraceTernaryArm::None;
            const auto& type = receiver->TypeAndValue;
            const std::string owner = compiler->ResolveTypeAlias(type.TypeName);
            const std::string method = postfix->memberNameToken(0)->getText();
            if (type.Pointer || type.PointerDepth != 0 || type.IsAlias || type.IsRvalueRef
                || type.IsArrayView || type.ConstArraySize != 0 || !compiler->IsCxxRecord(owner)
                || !compiler->EnsureCxxMemberProjected(owner, method))
                return CxxBraceTernaryArm::None;
            auto it = compiler->functionTable.find(method);
            if (it == compiler->functionTable.end()) return CxxBraceTernaryArm::None;
            for (const auto& symbol : it->second)
            {
                if (!symbol.IsMethod || symbol.Parameters.empty()
                    || compiler->ResolveTypeAlias(symbol.Parameters.front().TypeName) != owner)
                    continue;
                // A CFlat extension method on the C++ class: not this shape.
                if (!symbol.IsCxx) return CxxBraceTernaryArm::None;
                receiverCandidates.push_back(symbol);
            }
            overloads = &receiverCandidates;
            self = 1;
        }
        else
        {
            std::string calleeName = rootName;
            for (auto* member : postfix->memberNameToken())
                calleeName += "." + member->getText();
            overloads = compiler->FindCFlatCallCandidates(calleeName);
            if ((overloads == nullptr || overloads->empty()) && !postfix->memberNameToken().empty())
            {
                // TERNELIDE: a C++ static member `T.make(..)`, projected on first use.
                std::string owner = rootName;
                for (size_t m = 0; m + 1 < postfix->memberNameToken().size(); ++m)
                    owner += "." + postfix->memberNameToken(m)->getText();
                owner = compiler->ResolveTypeAlias(compiler->ResolveQualifiedName(owner));
                if (compiler->IsCxxRecord(owner))
                    compiler->EnsureCxxMemberProjected(owner, postfix->memberNameToken().back()->getText());
            }
            if (overloads == nullptr || overloads->empty())
            {
                compiler->TryBindCxxFunction(calleeName);
                overloads = compiler->FindCFlatCallCandidates(calleeName);
            }
        }
        if (overloads == nullptr || overloads->empty()) return CxxBraceTernaryArm::None;
        const std::string ownClass = cxxBraceTernaryOwnClassArms_
            ? CxxSoleCallResultClass(node, std::string()) : std::string();
        // Every candidate captures (scalar, pointer or function-pointer parameters only).
        if (std::all_of(overloads->begin(), overloads->end(), [&](const auto& symbol) {
                LLVMBackend::TypeAndValue signature;
                return compiler->CxxBraceCallCaptureSignature(symbol, arguments.size() + self,
                                                              ownClass.empty() ? target : ownClass,
                                                              signature);
            }))
            return CxxBraceTernaryArm::Call;
        // A C++ call returning an lvalue reference to the target class: the wrapper copies the referent.
        if (std::all_of(overloads->begin(), overloads->end(), [&](const auto& symbol) {
                const auto& result = symbol.ReturnType;
                return symbol.IsCxx && !symbol.Variadic && symbol.Parameters.size() == arguments.size() + self
                    && !result.IsRvalueRef && (result.IsAlias || result.IsCxxRef())
                    && LLVMBackend::CxxBraceReferencePointerType(result).ValuePointerDepth() == 1
                    && compiler->ResolveTypeAlias(result.TypeName) == target;
            }))
            return CxxBraceTernaryArm::Place;
        return CxxBraceTernaryArm::None;
}

LLVMBackend::NamedVariable MainListener::MakeDeferredCxxBraceCall(LLVMBackend::DeferredCxxBraceCall call,
                                                                  const std::string& resultType)
{
        auto* compiler = Compiler();
        LLVMBackend::NamedVariable deferred;
        auto* objectType = compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = resultType });
        deferred.Primary = llvm::UndefValue::get(objectType);
        deferred.BaseType = objectType;
        deferred.TypeAndValue.TypeName = resultType;
        deferred.IsRvalue = true;
        deferred.IsCxxDirectConstruction = true;
        deferred.RareFields.mut().CxxDirectConstructionType = resultType;
        deferred.RareFields.mut().CxxDeferredTernaryShape = "@F1";
        LLVMBackend::NamedVariable selector;
        selector.Primary = compiler->builder->getInt32(0);
        selector.BaseType = selector.Primary->getType();
        selector.TypeAndValue.TypeName = "int";
        selector.IsRvalue = true;
        deferred.RareFields.mut().CxxDirectConstructionArguments.push_back(std::move(selector));
        deferred.RareFields.mut().CxxDirectConstructionArguments.push_back(std::move(call.Callable));
        for (auto& argument : call.Arguments)
            deferred.RareFields.mut().CxxDirectConstructionArguments.push_back(std::move(argument));
        return deferred;
}

std::string MainListener::EmitCxxBraceTernaryArm(antlr4::tree::ParseTree* node,
        const std::string& targetType, std::vector<LLVMBackend::NamedVariable>& children,
        std::vector<std::pair<llvm::Value*, llvm::AllocaInst*>>& spills, llvm::BasicBlock* tempHoist)
{
        auto* compiler = Compiler();
        const std::string target = compiler->ResolveTypeAlias(targetType);
        // The arm's values are read after the join: each crosses through a zeroed entry slot.
        auto spill = [&](auto&& self, LLVMBackend::NamedVariable& value) -> void {
            auto* instruction = llvm::dyn_cast_or_null<llvm::Instruction>(value.Primary);
            if (instruction != nullptr && !llvm::isa<llvm::AllocaInst>(instruction))
            {
                auto* slot = llvm::cast<llvm::AllocaInst>(compiler->AllocaAtEntry(
                    instruction->getType(), nullptr, "cxx.ternary.arm"));
                llvm::IRBuilder<> entry(slot->getNextNode());
                entry.CreateStore(llvm::Constant::getNullValue(instruction->getType()), slot);
                compiler->builder->CreateStore(instruction, slot);
                spills.emplace_back(instruction, slot);
            }
            if (!value.RareFields.get().CxxDirectConstructionArguments.empty())
                for (auto& child : value.RareFields.mut().CxxDirectConstructionArguments) self(self, child);
        };
        const auto arm = ClassifyCxxBraceTernaryArm(node, target);
        if (arm == CxxBraceTernaryArm::Designator)
        {
            LLVMBackend::NamedVariable callable;
            LLVMBackend::TypeAndValue result;
            if (!ResolveCxxDeferredCallArm(node, callable, result)) return {};
            children.push_back(std::move(callable));
            return "@F" + std::to_string(children.size() - 1);
        }
        auto* postfix = SolePostfixExpressionShape(node);
        auto* deref = arm == CxxBraceTernaryArm::Place ? SoleCxxBraceArmDeref(node) : nullptr;
        if (arm == CxxBraceTernaryArm::None || (postfix == nullptr && deref == nullptr)) return {};
        const auto tempMark = compiler->MarkOwnedTemps();
        LLVMBackend::NamedVariable leaf;
        if (deref != nullptr)
        {
            // `*p`: the loaded pointer is the place's address.
            auto pointer = ParseIdentifier(BareIdentifierInExpression(deref->castExpression()));
            llvm::Value* address = pointer.Storage != nullptr ? LoadNamedVariable(pointer) : nullptr;
            if (address == nullptr || !address->getType()->isPointerTy()) return {};
            leaf.TypeAndValue = LLVMBackend::TypeAndValue{ .TypeName = target, .Pointer = true,
                                                           .PointerDepth = 1 };
            if (pointer.TypeAndValue.PointeeConstBit()) leaf.TypeAndValue.SetPointeeConstBit(true);
            leaf.Primary = address;
            leaf.BaseType = address->getType();
            leaf.IsRvalue = true;
        }
        else if (arm == CxxBraceTernaryArm::Call)
        {
            std::string callClass = cxxBraceTernaryOwnClassArms_
                ? CxxSoleCallResultClass(node, std::string()) : std::string();
            if (callClass.empty()) callClass = target;
            const size_t captureMark = compiler->cxxBraceCallCaptures_.size();
            const void* callSite = postfix->LeftParen().back();
            {
                CallArgumentScope callArgumentScope(inCallArgument_, ternaryCallArgumentDepth_,
                    callArgDestinationUnique_, false);
                CxxCallArgumentScope cxxBraceElementScope(inCxxCallArgument_, true);
                CxxCallArgumentParseStateScope argumentState(compiler);
                llvm::SaveAndRestore<const void*> pendingSite(
                    compiler->pendingCxxBraceCallCaptureSite_, callSite);
                llvm::SaveAndRestore<std::string> pendingType(
                    compiler->pendingCxxBraceCallCaptureType_, callClass);
                ParsePostfixExpression(postfix);
            }
            if (compiler->cxxBraceCallCaptures_.size() != captureMark + 1
                || compiler->cxxBraceCallCaptures_.back().CallSite != callSite
                || compiler->ResolveTypeAlias(compiler->cxxBraceCallCaptures_.back().ReturnType.TypeName)
                    != callClass)
                return {};
            auto captured = std::move(compiler->cxxBraceCallCaptures_.back());
            compiler->cxxBraceCallCaptures_.resize(captureMark);
            leaf = MakeDeferredCxxBraceCall(std::move(captured), callClass);
        }
        else if (arm == CxxBraceTernaryArm::Construction)
        {
            auto* objectType = compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = target });
            leaf.Primary = llvm::UndefValue::get(objectType);
            leaf.BaseType = objectType;
            leaf.TypeAndValue.TypeName = target;
            leaf.IsRvalue = true;
            leaf.IsCxxDirectConstruction = true;
            leaf.RareFields.mut().CxxDirectConstructionType = target;
            for (auto* argument : postfix->argumentExpressionList().front()->argumentNamedExpression())
            {
                CallArgumentScope callArgumentScope(inCallArgument_, ternaryCallArgumentDepth_,
                    callArgDestinationUnique_, false);
                CxxCallArgumentScope cxxBraceElementScope(inCxxCallArgument_, true);
                CxxCallArgumentParseStateScope argumentState(compiler);
                auto parsed = ParseAssignmentExpressionNamed(argument->assignmentExpression());
                if (parsed.Primary == nullptr) return {};
                leaf.RareFields.mut().CxxDirectConstructionArguments.push_back(std::move(parsed));
            }
            RefuseDeferredCxxConstructionNarrowing(leaf, TreeAs<antlr4::ParserRuleContext>(node));
        }
        else
        {
            // Place: the wrapper reads the object through its address, only in its selected arm.
            auto place = ParsePostfixExpression(postfix, true);
            if (place.Storage == nullptr || !place.Storage->getType()->isPointerTy()) return {};
            leaf.TypeAndValue = LLVMBackend::TypeAndValue{ .TypeName = target, .Pointer = true,
                                                           .PointerDepth = 1 };
            if (compiler->CxxConstReceiverKind(place) != 0) leaf.TypeAndValue.SetPointeeConstBit(true);
            leaf.Primary = place.Storage;
            leaf.BaseType = place.Storage->getType();
            leaf.IsRvalue = true;
        }
        // The wrapper runs the arm after the join: its temps live to the end of the full expression.
        compiler->FlushOwnedTempsSince(tempMark, nullptr, tempHoist);
        spill(spill, leaf);
        const bool placeLeaf = arm == CxxBraceTernaryArm::Place;
        children.push_back(std::move(leaf));
        return (placeLeaf ? "@P" : "@") + std::to_string(children.size() - 1);
}

bool MainListener::IsCxxDeferrableDefaultTernary(antlr4::ParserRuleContext* ctx, std::string& placeType,
                                                 bool allowCallArm)
{
        placeType.clear();
        auto* root = DeferrableTernaryNode(ctx);
        if (root == nullptr) return false;
        bool sawDefault = false;
        bool sawPlace = false;
        bool mixedPlaces = false;
        auto notePlace = [&](const LLVMBackend::TypeAndValue& type) {
            if (type.Pointer || type.PointerDepth != 0 || type.IsAlias
                || !Compiler()->IsForeignNontrivialCxxClass(type.TypeName))
                return false;
            if (sawPlace && placeType != type.TypeName) mixedPlaces = true;
            placeType = type.TypeName;
            sawPlace = true;
            return true;
        };
        auto visit = [&](auto&& self, antlr4::ParserRuleContext* node) -> bool {
            if (auto* conditional = DeferrableTernaryNode(node))
                return self(self, conditional->expression())
                    && self(self, conditional->conditionalExpression());
            if (IsDefaultOnlyExpression(node))
            {
                sawDefault = true;
                return true;
            }
            if (auto* move = TopLevelMoveExpression(node))
            {
                auto* identifier = BareIdentifierInExpression(move->unaryExpression());
                if (identifier == nullptr) return false;
                const auto* local = Compiler()->FindLiveNamedVariable(identifier->getText());
                return local != nullptr && local->Storage != nullptr
                    && notePlace(local->TypeAndValue);
            }
            auto* identifier = BareIdentifierInExpression(node);
            if (identifier != nullptr)
            {
                const auto* local = Compiler()->FindLiveNamedVariable(identifier->getText());
                return local != nullptr && local->Storage != nullptr && notePlace(local->TypeAndValue);
            }
            LLVMBackend::NamedVariable callable;
            LLVMBackend::TypeAndValue callReturn;
            if (allowCallArm && ResolveCxxDeferredCallArm(node, callable, callReturn))
                return notePlace(callReturn);
            LLVMBackend::NamedVariable container;
            LLVMBackend::DeclTypeAndValue field;
            if (!ResolveCxxDeferredLocalField(Compiler(), node, container, field))
                return false;
            return notePlace(field);
        };
        if (!visit(visit, root->expression()) || !visit(visit, root->conditionalExpression())
            || !sawDefault || !sawPlace || mixedPlaces)
        {
            placeType.clear();
            return false;
        }
        return true;
}

/*
 * T459: the arms build the temporary in place when the join consumes it. An unconsumed join keeps
 * the ordinary parse, which is what every other `?:` argument gets.
 */
LLVMBackend::NamedVariable MainListener::ParseCxxConstRefTernaryTemp(
        CFlatParser::AssignmentExpressionContext* ctx, const LLVMBackend::TypeAndValue& dest)
{
        auto* backend = Compiler();
        auto* objectType = backend->GetType(LLVMBackend::TypeAndValue{ .TypeName = dest.TypeName });
        auto* slot = backend->AllocaAtEntry(objectType, nullptr, "cxx.ctor.arg.default");
        CxxCallArgumentExpectedTypeScope callExpectedType(cxxCallArgumentExpectedType_, dest);
        DeclExpectedTypeScope declExpectedScope(&declExpectedType, dest, true);
        llvm::SaveAndRestore<llvm::Value*> destScope(backend->pendingCxxTernaryDeclDest_, slot);
        llvm::SaveAndRestore<std::string> typeScope(backend->pendingCxxTernaryDeclTypeName_, dest.TypeName);
        backend->pendingCxxTernaryDeclConsumed_ = false;
        backend->pendingCxxTernaryDeclFailed_ = false;
        auto parsed = ParseAssignmentExpressionNamed(ctx);
        const bool consumed = backend->pendingCxxTernaryDeclConsumed_ && !backend->pendingCxxTernaryDeclFailed_;
        backend->pendingCxxTernaryDeclConsumed_ = false;
        backend->pendingCxxTernaryDeclFailed_ = false;
        if (!consumed) return parsed;
        parsed = {};
        parsed.TypeAndValue = LLVMBackend::TypeAndValue{ .TypeName = dest.TypeName };
        parsed.BaseType = objectType;
        parsed.Primary = backend->CreateLoad(objectType, slot);
        parsed.Primary->setName("cxx.ctor.arg.value");
        parsed.Storage = slot;
        parsed.IsRvalue = true;
        parsed.IsCxxPrvalueTemp = true;
        // A call-argument join already owns the slot; a second entry would destroy it twice.
        const bool owned = std::any_of(backend->pendingOwnedStructTemps.begin(),
            backend->pendingOwnedStructTemps.end(), [&](const auto& t) { return t.Alloca == slot; });
        if (!owned) backend->RegisterOwnedStructTemp(slot, dest.TypeName);
        backend->lastCxxRetTemp_ = slot;
        backend->lastCxxRetValue_ = parsed.Primary;
        return parsed;
}

bool MainListener::ArgumentNamesStorageRoot(antlr4::ParserRuleContext* ctx, llvm::Value* storage,
                                             const std::string& thisFieldPath, bool* mayWrite,
                                             antlr4::ParserRuleContext* targetCtx)
{
        if (mayWrite != nullptr) *mayWrite = false;
        if (ctx == nullptr || storage == nullptr) return false;
        llvm::SmallVector<const llvm::Value*, 4> roots;
        llvm::getUnderlyingObjects(storage, roots);
        bool named = false;
        auto fieldPathsOverlap = [](const std::string& a, const std::string& b) {
            auto prefix = [](const std::string& x, const std::string& y) {
                return !x.empty() && x.size() <= y.size() && y.compare(0, x.size(), x) == 0
                    && (x.size() == y.size() || y[x.size()] == '.' || y[x.size()] == '[');
            };
            return prefix(a, b) || prefix(b, a);
        };
        std::string fieldPathForComparison = thisFieldPath;
        struct MemberPathInfo { std::string path; bool mayWrite = false; bool cut = false; };
        auto memberPathBeforeCallOrIndex = [&](CFlatParser::PostfixExpressionContext* postfix) {
            MemberPathInfo result;
            std::string path;
            if (postfix == nullptr) return result;
            bool pastPrimary = false;
            for (size_t i = 0; i < postfix->children.size(); ++i)
            {
                auto* child = postfix->children[i];
                if (!pastPrimary)
                {
                    if (RuleAs<CFlatParser::PrimaryExpressionContext>(child) != nullptr)
                        pastPrimary = true;
                    continue;
                }
                auto* terminal = TreeAs<antlr4::tree::TerminalNode>(child);
                if (terminal != nullptr && terminal->getText() == "[")
                {
                    auto* index = i + 1 < postfix->children.size()
                        ? RuleAs<CFlatParser::ExpressionContext>(postfix->children[i + 1]) : nullptr;
                    bool integerLiteral = false;
                    if (index != nullptr)
                    {
                        size_t terminalCount = 0;
                        auto inspect = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
                            if (auto* token = TreeAs<antlr4::tree::TerminalNode>(node))
                            {
                                ++terminalCount;
                                const std::string literal = token->getText();
                                integerLiteral = token->getSymbol()->getType() == CFlatParser::Constant
                                    && !literal.empty() && literal[0] >= '0' && literal[0] <= '9';
                            }
                            else if (node != nullptr)
                                for (auto* nested : node->children) self(self, nested);
                        };
                        inspect(inspect, index);
                        integerLiteral = integerLiteral && terminalCount == 1;
                    }
                    // Compare the value, not the spelling (`arr[1]` == `arr[0x1]`); a Constant whose
                    // integer value is not proven (float, overflow) cuts the path like any other index.
                    std::optional<unsigned long long> literalValue;
                    if (integerLiteral)
                    {
                        std::string digits = index->getText();
                        while (!digits.empty() && (digits.back() == 'u' || digits.back() == 'U'
                                                   || digits.back() == 'l' || digits.back() == 'L'))
                            digits.pop_back();
                        int base = 10;
                        size_t start = 0;
                        if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X'))
                            base = 16, start = 2;
                        else if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'b' || digits[1] == 'B'))
                            base = 2, start = 2;
                        else if (digits.size() > 1 && digits[0] == '0')
                            base = 8, start = 1;
                        unsigned long long value = 0;
                        const char* first = digits.data() + start;
                        const char* last = digits.data() + digits.size();
                        auto [end, ec] = std::from_chars(first, last, value, base);
                        if (first != last && ec == std::errc() && end == last) literalValue = value;
                    }
                    if (literalValue)
                    {
                        path += "[" + std::to_string(*literalValue) + "]";
                        i += 2;
                        continue;
                    }
                    result.cut = true;
                    result.mayWrite = !path.empty() && fieldPathsOverlap(path, fieldPathForComparison);
                    break;
                }
                if (terminal != nullptr && terminal->getText() == "(")
                {
                    result.cut = true;
                    result.mayWrite = !path.empty() && fieldPathsOverlap(path, fieldPathForComparison);
                    break;
                }
                auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(child);
                if (member == nullptr) continue;
                size_t next = i + 1;
                if (next < postfix->children.size()
                    && RuleAs<CFlatParser::GenericTypeParametersContext>(postfix->children[next]) != nullptr)
                    ++next;
                if (next < postfix->children.size())
                    if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(postfix->children[next]);
                        terminal != nullptr && terminal->getText() == "(")
                    {
                        result.cut = true;
                        result.mayWrite = !path.empty() && fieldPathsOverlap(path, fieldPathForComparison);
                        break;
                    }
                path += (path.empty() ? "" : ".") + member->getText();
            }
            result.path = path;
            return result;
        };
        if (targetCtx != nullptr)
        {
            CFlatParser::PrimaryExpressionContext* targetPrimary = nullptr;
            auto findPrimary = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
                if (targetPrimary != nullptr || node == nullptr) return;
                if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
                    primary != nullptr && primary->genericIdentifier() != nullptr
                    && primary->genericIdentifier()->Identifier() != nullptr)
                {
                    targetPrimary = primary;
                    return;
                }
                for (auto* child : node->children) self(self, child);
            };
            findPrimary(findPrimary, targetCtx);
            if (targetPrimary != nullptr)
            {
                const std::string rootName = targetPrimary->genericIdentifier()->Identifier()->getText();
                auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(targetPrimary->parent);
                const auto targetPath = memberPathBeforeCallOrIndex(postfix);
                if (targetPath.path.find('[') != std::string::npos)
                {
                    if (rootName == "this")
                        fieldPathForComparison = targetPath.path;
                    else if (Compiler()->ScopedLocalOrArgumentStorage(rootName) == nullptr
                        && Compiler()->HasImplicitThisField(rootName))
                        fieldPathForComparison = rootName
                            + (targetPath.path.empty() || targetPath.path[0] == '[' ? "" : ".")
                            + targetPath.path;
                }
            }
        }
        auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (named || node == nullptr) return;
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
                if (auto* generic = primary->genericIdentifier();
                    generic != nullptr && generic->Identifier() != nullptr)
                {
                    // Resolved as codegen resolves a bare name: the innermost local or parameter.
                    const std::string name = generic->Identifier()->getText();
                    auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(primary->parent);
                    const auto memberInfo = memberPathBeforeCallOrIndex(postfix);
                    const std::string& memberPath = memberInfo.path;
                    if (memberInfo.mayWrite && mayWrite != nullptr) *mayWrite = true;
                    if (!memberInfo.mayWrite && !fieldPathForComparison.empty() && name == "this" && !memberPath.empty()
                        && fieldPathsOverlap(memberPath, fieldPathForComparison))
                    {
                        named = true;
                        return;
                    }
                    auto local = Compiler()->GetScopedLocalOrArgument(name);
                    llvm::Value* namedStorage = local.Storage;
                    if (namedStorage == nullptr && Compiler()->HasImplicitThisField(name))
                    {
                        auto member = Compiler()->GetMemberVariable(name);
                        const std::string separator = memberPath.empty() || memberPath[0] == '[' ? "" : ".";
                        const std::string fullMemberPath = member.ThisFieldPath.empty()
                            ? name + separator + memberPath
                            : member.ThisFieldPath + separator + memberPath;
                        // A path cut at a call or a non-literal subscript may reach any sub-object:
                        // an overlap is a may-write, never a named write.
                        if (memberInfo.cut && !fieldPathForComparison.empty())
                        {
                            if (mayWrite != nullptr && fieldPathsOverlap(fullMemberPath, fieldPathForComparison))
                                *mayWrite = true;
                            return;
                        }
                        if (!memberInfo.mayWrite && !fieldPathForComparison.empty()
                            && fieldPathsOverlap(fullMemberPath, fieldPathForComparison))
                        {
                            named = true;
                            return;
                        }
                        namedStorage = member.Storage;
                    }
                    if (namedStorage == nullptr)
                    {
                        auto global = Compiler()->GetGlobalVariableNV(name);
                        namedStorage = global.Storage;
                        if (namedStorage == nullptr && postfix != nullptr)
                        {
                            std::string qualifiedName = name;
                            for (auto* member : postfix->memberNameToken())
                            {
                                qualifiedName += "." + member->getText();
                                global = Compiler()->GetGlobalVariableNV(qualifiedName);
                                if (global.Storage != nullptr)
                                {
                                    namedStorage = global.Storage;
                                    break;
                                }
                            }
                        }
                    }
                    const llvm::Value* root = namedStorage != nullptr
                        ? llvm::getUnderlyingObject(namedStorage) : nullptr;
                    if (root != nullptr && std::find(roots.begin(), roots.end(), root) != roots.end())
                    {
                        named = true;
                        return;
                    }
                }
            for (auto* child : node->children) self(self, child);
        };
        visit(visit, ctx);
        return named;
}

antlr4::ParserRuleContext* MainListener::CxxDefaultOnlyTernary(antlr4::ParserRuleContext* ctx)
{
        auto* root = DeferrableTernaryNode(ctx);
        if (root == nullptr) return nullptr;
        auto onlyDefaults = [&](auto&& self, antlr4::ParserRuleContext* node) -> bool {
            if (auto* nested = DeferrableTernaryNode(node))
                return self(self, nested->expression()) && self(self, nested->conditionalExpression());
            return IsDefaultOnlyExpression(node);
        };
        return onlyDefaults(onlyDefaults, root) ? root : nullptr;
}

bool MainListener::IsCxxTernaryArgument(antlr4::ParserRuleContext* ctx)
{
        return DeferrableTernaryNode(ctx) != nullptr;
}

bool MainListener::CanMaterializeMixedDefault(const std::string& defaultType)
{
    auto* compiler = Compiler();
    std::string ctorError;
    compiler->TryBindCxxImplicitDefaultCtor(defaultType, ctorError);
    return compiler->FindCxxDefaultCtor(defaultType) != nullptr
        || !compiler->CxxElementNeedsDefaultConstruction(defaultType);
}

// CALLPAR: `c ? default : local` (either order) whose other arm is a live nontrivial C++ class local.
bool MainListener::IsCxxDefaultLocalTernary(antlr4::ParserRuleContext* ctx)
{
        auto* conditional = DeferrableTernaryNode(ctx);
        if (conditional == nullptr || conditional->expression() == nullptr
            || conditional->conditionalExpression() == nullptr)
            return false;
        const bool trueDefault = IsDefaultOnlyExpression(conditional->expression());
        if (trueDefault == IsDefaultOnlyExpression(conditional->conditionalExpression())) return false;
        antlr4::tree::ParseTree* other = trueDefault
            ? static_cast<antlr4::tree::ParseTree*>(conditional->conditionalExpression())
            : static_cast<antlr4::tree::ParseTree*>(conditional->expression());
        auto* postfix = SolePostfixExpressionShape(other);
        auto* primary = postfix != nullptr && postfix->children.size() == 1 ? postfix->primaryExpression() : nullptr;
        auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
        if (generic == nullptr || generic->genericTypeParameters() != nullptr || generic->Identifier() == nullptr)
            return false;
        auto* compiler = Compiler(ctx);
        auto local = compiler->GetScopedLocalOrArgument(generic->Identifier()->getText());
        return local.Storage != nullptr && !local.TypeAndValue.Pointer && local.TypeAndValue.PointerDepth == 0
            && !local.TypeAndValue.IsAlias
            && compiler->IsForeignNontrivialCxxClass(compiler->ResolveTypeAlias(local.TypeAndValue.TypeName));
}

/*
 * REFDEF: C++ makes `c ? default : place` a prvalue, so the caller copies the selected place at the
 * argument's position. Only this exact shape is materialized that way; any call or move leaf keeps
 * the deferred path.
 */
bool MainListener::IsCxxMixedDefaultPlaceTernary(antlr4::ParserRuleContext* ctx)
{
        auto* root = DeferrableTernaryNode(ctx);
        if (root == nullptr) return false;
        bool hasDefault = false;
        bool hasPlace = false;
        bool hasOther = false;
        auto walk = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (auto* conditional = DeferrableTernaryNode(node))
            {
                self(self, conditional->expression());
                self(self, conditional->conditionalExpression());
                return;
            }
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule != nullptr && IsDefaultOnlyExpression(rule)) hasDefault = true;
            else if (BareIdentifierInExpression(node) != nullptr) hasPlace = true;
            else hasOther = true;
        };
        walk(walk, root);
        return hasDefault && hasPlace && !hasOther;
}

/*
 * T418: every other argument must be inert because the wrapper reads the selected place after the
 * caller's arguments. A class prvalue beside it also pays the wrapper's extra copy.
 */
bool MainListener::IsCxxInertCallArgument(antlr4::ParserRuleContext* ctx, bool condition)
{
        if (ctx == nullptr) return false;
        if (!condition && IsDefaultOnlyExpression(ctx)) return true;
        if (auto* conditional = DeferrableTernaryNode(ctx); conditional != nullptr && !condition)
        {
            std::string placeType;
            if (!IsCxxDeferrableDefaultTernary(conditional, placeType)) return false;
            auto safeBranch = [&](auto&& self, antlr4::tree::ParseTree* branch) -> bool {
                auto* nested = DeferrableTernaryNode(branch);
                if (nested == nullptr) return true; // its leaf shape was checked above
                return IsCxxInertCallArgument(operatorlevel::FirstOperand(nested), true)
                    && self(self, nested->expression())
                    && self(self, nested->conditionalExpression());
            };
            return IsCxxInertCallArgument(operatorlevel::FirstOperand(conditional), true)
                && safeBranch(safeBranch, conditional->expression())
                && safeBranch(safeBranch, conditional->conditionalExpression());
        }
        if (!condition)
        {
            LLVMBackend::NamedVariable container;
            LLVMBackend::DeclTypeAndValue field;
            if (ResolveCxxDeferredLocalField(Compiler(), ctx, container, field)
                && !field.TypeName.empty()) return true;
        }
        auto* postfix = SolePostfixExpressionShape(ctx);
        if (postfix == nullptr || postfix->children.size() != 1) return false;
        auto* primary = postfix->primaryExpression();
        if (primary == nullptr) return false;
        if (primary->Constant() != nullptr || primary->NullPtrConstant() != nullptr
            || !primary->StringLiteral().empty()) return true;
        auto* identifier = BareIdentifierInExpression(ctx);
        if (identifier == nullptr) return false;
        const auto* local = Compiler()->FindLiveNamedVariable(identifier->getText());
        if (local == nullptr || local->Storage == nullptr) return false;
        // A condition must be a builtin read; overloaded operator bool may mutate an earlier leaf.
        return CxxInertLocalReadType(Compiler(), local->TypeAndValue, condition);
}

bool MainListener::IsCxxSideEffectFreeScalarExpression(antlr4::tree::ParseTree* node)
{
        auto* compiler = Compiler();
        auto resolveNameType = [&](antlr4::tree::TerminalNode* identifier,
                                   LLVMBackend::TypeAndValue& type) {
            if (identifier == nullptr) return false;
            const std::string name = identifier->getText();
            auto local = compiler->GetScopedLocalOrArgument(name);
            if (local.Storage != nullptr || local.Primary != nullptr || local.RarePtrs.get().BitfieldStorage != nullptr)
            {
                type = local.TypeAndValue;
                return true;
            }
            const LLVMBackend::StructData* thisStruct = nullptr;
            const LLVMBackend::BitfieldInfo* bitfield = nullptr;
            int fieldIndex = -1;
            if (compiler->FindImplicitThisField(name, &thisStruct, &fieldIndex, &bitfield))
            {
                if (bitfield != nullptr)
                {
                    type.TypeName = bitfield->TypeName;
                    return true;
                }
                if (thisStruct != nullptr && fieldIndex >= 0
                    && static_cast<size_t>(fieldIndex) < thisStruct->StructFields.size())
                {
                    type = static_cast<const LLVMBackend::TypeAndValue&>(
                        thisStruct->StructFields[static_cast<size_t>(fieldIndex)]);
                    return true;
                }
            }
            if (auto* shared = compiler->FindSharedStatic(
                    compiler->LexicalSharedStaticOwner(SharedStaticOwnerAt(compiler, identifier), name), name))
            {
                type = static_cast<const LLVMBackend::TypeAndValue&>(*shared);
                return true;
            }
            auto globalType = compiler->globalVariableTypes.find(name);
            if (globalType != compiler->globalVariableTypes.end())
            {
                type = globalType->second;
                return true;
            }
            return false;
        };
        auto isScalarType = [](const LLVMBackend::TypeAndValue& type) {
            return type.IsPrimitive() || type.Pointer || type.PointerDepth != 0;
        };
        auto isScalar = [&](auto&& self, antlr4::tree::ParseTree* expression) -> bool {
            if (auto* expr = RuleAs<CFlatParser::ExpressionContext>(expression))
                return expr->assignmentExpression() != nullptr
                    && self(self, expr->assignmentExpression());
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(expression))
            {
                if (assignment->assignmentOperator() != nullptr) return false;
                if (assignment->conditionalExpression() != nullptr)
                    return self(self, assignment->conditionalExpression());
                return assignment->DigitSequence() != nullptr;
            }
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(expression))
            {
                if (conditional->expression() != nullptr || conditional->QuestionQuestion() != nullptr)
                    return false;
                return operatorlevel::FirstOperand(conditional) != nullptr
                    && self(self, operatorlevel::FirstOperand(conditional));
            }
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(expression))
            {
                if (unary->postfixExpression() != nullptr)
                    return self(self, unary->postfixExpression());
                auto* op = unary->unaryOperator();
                return op != nullptr && unary->castExpression() != nullptr
                    && (op->Plus() != nullptr || op->Minus() != nullptr
                        || op->Tilde() != nullptr || op->Not() != nullptr)
                    && self(self, unary->castExpression());
            }
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(expression))
            {
                if (cast->castTypeName() != nullptr) return false;
                return cast->unaryExpression() != nullptr && self(self, cast->unaryExpression());
            }
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(expression))
            {
                if (!postfix->LeftParen().empty() || !postfix->LeftBracket().empty()
                    || !postfix->Arrow().empty() || !postfix->QuestionDot().empty()
                    || !postfix->PlusPlus().empty() || !postfix->MinusMinus().empty())
                    return false;
                auto* primary = postfix->primaryExpression();
                if (primary == nullptr) return false;
                if (primary->expression() != nullptr)
                    return postfix->children.size() == 1 && self(self, primary->expression());
                if (primary->Constant() != nullptr || primary->NullPtrConstant() != nullptr
                    || !primary->StringLiteral().empty())
                    return postfix->Dot().empty();
                auto* generic = primary->genericIdentifier();
                auto* baseIdentifier = generic != nullptr ? generic->Identifier() : nullptr;
                if (baseIdentifier == nullptr || generic->genericTypeParameters() != nullptr
                    || postfix->Dot().size() != postfix->memberNameToken().size())
                    return false;
                LLVMBackend::TypeAndValue valueType;
                if (!resolveNameType(baseIdentifier, valueType)) return false;
                for (auto* member : postfix->memberNameToken())
                {
                    auto* memberIdentifier = member->Identifier();
                    if (memberIdentifier == nullptr) return false;
                    auto structure = compiler->GetDataStructure(valueType.TypeName);
                    if (structure.StructType == nullptr)
                        structure = compiler->GetDataStructure(compiler->ResolveTypeAlias(valueType.TypeName));
                    auto field = std::find_if(structure.StructFields.begin(), structure.StructFields.end(),
                        [&](const auto& candidate) {
                            return candidate.VariableName == memberIdentifier->getText();
                        });
                    if (field == structure.StructFields.end()) return false;
                    valueType = static_cast<const LLVMBackend::TypeAndValue&>(*field);
                }
                return isScalarType(valueType);
            }
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(expression))
            {
                if (primary->Constant() != nullptr || primary->NullPtrConstant() != nullptr
                    || !primary->StringLiteral().empty()) return true;
                if (primary->expression() != nullptr) return self(self, primary->expression());
                return false;
            }
            auto* rule = TreeAs<antlr4::ParserRuleContext>(expression);
            if (rule == nullptr) return false;
            const bool builtinBinary =
                RuleAs<CFlatParser::LogicalOrExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::LogicalAndExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::InclusiveOrExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::ExclusiveOrExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::AndExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::EqualityExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::RelationalExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::ShiftExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::AdditiveExpressionContext>(rule) != nullptr
                || RuleAs<CFlatParser::MultiplicativeExpressionContext>(rule) != nullptr;
            if (builtinBinary)
            {
                bool hasOperand = false;
                for (auto* child : rule->children)
                {
                    auto* childRule = TreeAs<antlr4::ParserRuleContext>(child);
                    if (childRule == nullptr) continue;
                    hasOperand = true;
                    if (!self(self, childRule)) return false;
                }
                return hasOperand;
            }
            return rule->children.size() == 1 && self(self, rule->children.front());
        };
        return isScalar(isScalar, node);
}

bool MainListener::BuildCxxDeferredDefaultTernary(antlr4::ParserRuleContext* ctx,
        const std::string& defaultType, LLVMBackend::NamedVariable& out, bool guardPlace,
        bool callOnly, bool materializeMixed)
{
        auto* compiler = Compiler();
        auto* root = DeferrableTernaryNode(ctx);
        auto* objectType = compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = defaultType });
        if (root == nullptr || objectType == nullptr) return false;
        auto* int32 = compiler->builder->getInt32Ty();
        auto* selector = compiler->AllocaAtEntry(int32, nullptr, "cxx.ternary.sel");
        std::vector<LLVMBackend::NamedVariable> children(1);
        int leafCount = 0;
        bool ok = true;
        bool sawCall = false;
        bool onlyCalls = true;
        std::unordered_map<antlr4::tree::ParseTree*, LLVMBackend::NamedVariable> deferredFieldPlaces;
        std::vector<std::pair<llvm::Value*, llvm::AllocaInst*>> armSpills;
        bool hasDefaultLeaf = false;
        bool hasPlaceLeaf = false;
        bool hasCallLeaf = false;
        bool hasMoveLeaf = false;
        auto prepareFieldPlaces = [&](auto&& self, antlr4::tree::ParseTree* node) -> bool {
            if (auto* conditional = DeferrableTernaryNode(node))
                return self(self, conditional->expression())
                    && self(self, conditional->conditionalExpression());
            // TERNELIDE: a brace element's arms (callOnly) are classified as a whole.
            if (callOnly)
            {
                const auto arm = ClassifyCxxBraceTernaryArm(node, defaultType);
                if (arm == CxxBraceTernaryArm::None) return false;
                sawCall = sawCall || arm != CxxBraceTernaryArm::Place;
                return true;
            }
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule != nullptr && IsDefaultOnlyExpression(rule))
            {
                hasDefaultLeaf = true;
                onlyCalls = false;
                return !callOnly;
            }
            if (TopLevelMoveExpression(node) != nullptr)
            {
                hasMoveLeaf = true;
                onlyCalls = false;
                return !callOnly;
            }
            if (BareIdentifierInExpression(node) != nullptr)
            {
                hasPlaceLeaf = true;
                onlyCalls = false;
                return !callOnly;
            }
            LLVMBackend::NamedVariable callable;
            LLVMBackend::TypeAndValue callReturn;
            if (ResolveCxxDeferredCallArm(node, callable, callReturn))
            {
                if (compiler->ResolveTypeAlias(callReturn.TypeName)
                    != compiler->ResolveTypeAlias(defaultType))
                    return false;
                hasCallLeaf = true;
                sawCall = true;
                return true;
            }
            LLVMBackend::NamedVariable container;
            LLVMBackend::DeclTypeAndValue field;
            CFlatParser::PostfixExpressionContext* fieldPostfix = nullptr;
            if (!ResolveCxxDeferredLocalField(compiler, node, container, field, &fieldPostfix))
            {
                onlyCalls = false;
                return !callOnly;
            }
            onlyCalls = false;
            hasPlaceLeaf = true;
            if (callOnly) return false;
            if (field.TypeName.empty()) return false;
            auto place = ParsePostfixExpression(fieldPostfix, true);
            if (place.Storage == nullptr) return false;
            place.Primary = nullptr; // keep the lvalue address; the wrapper reads it only in its selected arm
            deferredFieldPlaces.emplace(node, std::move(place));
            return true;
        };
        if (!prepareFieldPlaces(prepareFieldPlaces, root)
            || (callOnly && (!sawCall || !onlyCalls))) return false;
        const bool materializeMixedPlace = guardPlace && materializeMixed && hasDefaultLeaf && hasPlaceLeaf
            && !hasCallLeaf && !hasMoveLeaf && CanMaterializeMixedDefault(defaultType);
        llvm::AllocaInst* earlyValueSlot = nullptr;
        llvm::AllocaInst* earlyValueLive = nullptr;
        if (materializeMixedPlace)
        {
            earlyValueSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                compiler->AllocaAtEntry(objectType, nullptr, "cxx.ternary.prvalue"));
            earlyValueLive = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                compiler->AllocaAtEntry(compiler->builder->getInt1Ty(), nullptr,
                                        "cxx.ternary.prvalue.live"));
            if (earlyValueSlot == nullptr || earlyValueLive == nullptr) return false;
            compiler->builder->CreateStore(compiler->builder->getInt1(false), earlyValueLive);
        }
        auto constructDefaultValue = [&]() {
            std::string ctorError;
            compiler->TryBindCxxImplicitDefaultCtor(defaultType, ctorError);
            const LLVMBackend::CxxClassInfo::Structor* ctor =
                compiler->FindCxxDefaultCtor(defaultType);
            if (ctor != nullptr)
            {
                if (!compiler->EmitCxxStructorCall(defaultType, *ctor, earlyValueSlot, {}))
                    return false;
            }
            else if (compiler->CxxElementNeedsDefaultConstruction(defaultType))
                return false;
            else
                compiler->builder->CreateStore(llvm::Constant::getNullValue(objectType),
                                                earlyValueSlot);
            compiler->builder->CreateStore(compiler->builder->getInt1(true), earlyValueLive);
            return true;
        };
        // Leaves are numbered left to right; a subtree covers a contiguous range, so `sel < m` picks its true side.
        llvm::BasicBlock* armTempHoist = nullptr;
        auto emit = [&](auto&& self, antlr4::ParserRuleContext* node) -> std::string {
            if (!ok) return {};
            if (auto* conditional = DeferrableTernaryNode(node))
            {
                std::optional<BranchPostfixScope> condPostfix;
                condPostfix.emplace(this);
                const auto mark = compiler->MarkOwnedTemps();
                auto condTv = ParseConditionOperand(conditional, ResultUse::Value);
                condPostfix->Flush();
                condPostfix.reset();
                if (condTv.value == nullptr) { ok = false; return {}; }
                auto* condition = compiler->CoerceToBoolCondition(ConvertConditionToBool(condTv));
                compiler->FlushOwnedTempsSince(mark, nullptr, nullptr);
                auto* trueBlock = compiler->CreateBasicBlock("cxx_ternary_sel_true");
                auto* falseBlock = compiler->CreateBasicBlock("cxx_ternary_sel_false");
                auto* resumeBlock = compiler->CreateBasicBlock("cxx_ternary_sel_resume");
                // The outermost branch block dominates every arm and the join.
                if (armTempHoist == nullptr) armTempHoist = compiler->builder->GetInsertBlock();
                compiler->CreateConditionJump(condition, trueBlock, falseBlock);
                std::string trueShape = self(self, conditional->expression());
                const int split = leafCount;
                compiler->CreateJump(resumeBlock);
                compiler->SwitchToBlock(falseBlock);
                std::string falseShape = self(self, conditional->conditionalExpression());
                compiler->CreateJump(resumeBlock);
                compiler->SwitchToBlock(resumeBlock);
                return std::format("(@S < {} ? {} : {})", split, trueShape, falseShape);
            }
            compiler->builder->CreateStore(compiler->builder->getInt32(leafCount++), selector);
            if (callOnly)
            {
                std::string leaf = EmitCxxBraceTernaryArm(node, defaultType, children, armSpills,
                                                          armTempHoist);
                if (leaf.empty()) ok = false;
                return leaf;
            }
            if (IsDefaultOnlyExpression(node))
            {
                if (materializeMixedPlace && !constructDefaultValue())
                { ok = false; return {}; }
                return "@D";
            }
            LLVMBackend::NamedVariable place;
            LLVMBackend::TypeAndValue callReturn;
            if (ResolveCxxDeferredCallArm(node, place, callReturn))
            {
                if (callReturn.TypeName != defaultType) { ok = false; return {}; }
                const size_t childIndex = children.size();
                children.push_back(std::move(place));
                return "@F" + std::to_string(childIndex);
            }
            if (auto* move = TopLevelMoveExpression(node))
                place = ParseMoveExpression(move);
            else if (auto field = deferredFieldPlaces.find(node); field != deferredFieldPlaces.end())
                place = field->second;
            else
                place = ParseIdentifier(BareIdentifierInExpression(node));
            llvm::Value* loaded = place.Primary != nullptr ? place.Primary : LoadNamedVariable(place);
            if (loaded == nullptr || place.Storage == nullptr) { ok = false; return {}; }
            place.Primary = loaded;
            place.BaseType = loaded->getType();
            if (materializeMixedPlace)
            {
                if (!compiler->EmitCxxCopyOrMoveConstruct(defaultType, earlyValueSlot,
                        place.Storage, false, "argument"))
                { ok = false; return {}; }
                compiler->builder->CreateStore(compiler->builder->getInt1(true), earlyValueLive);
                return "@0";
            }
            const bool movedLeaf = place.IsExplicitMove;
            place.IsExplicitMove = false; // the wrapper parameter receives the caller's lvalue
            place.IsRvalue = false;
            place.TypeAndValue.VariableName.clear();  // a positional child, not a named argument
            const size_t childIndex = children.size();
            children.push_back(std::move(place));
            return movedLeaf ? "@M" + std::to_string(childIndex)
                             : "@" + std::to_string(childIndex);
        };
        const std::string shape = emit(emit, root);
        if (!ok || shape.empty()) return false;
        // A leaf was read inside its arm block; the call after the join reads the slot again.
        if (!callOnly)
            for (size_t i = 1; i < children.size(); ++i)
                if (!compiler->IsCxxFunctionDesignatorArgument(children[i]))
                    children[i].Primary = compiler->CreateLoad(children[i].BaseType, children[i].Storage);
        auto reload = [&](auto&& self, LLVMBackend::NamedVariable& value) -> void {
            for (const auto& [armValue, slot] : armSpills)
                if (value.Primary == armValue)
                {
                    value.Primary = compiler->CreateLoad(slot->getAllocatedType(), slot);
                    break;
                }
            if (!value.RareFields.get().CxxDirectConstructionArguments.empty())
                for (auto& child : value.RareFields.mut().CxxDirectConstructionArguments) self(self, child);
        };
        for (size_t i = 1; i < children.size(); ++i) reload(reload, children[i]);
        LLVMBackend::NamedVariable& sel = children.front();
        sel.Primary = compiler->CreateLoad(int32, selector);
        sel.BaseType = int32;
        sel.TypeAndValue.TypeName = "int";
        sel.IsRvalue = true;
        if (materializeMixedPlace)
        {
            // REFDEF: the caller's copy is an ordinary class prvalue temporary, as `T(args)` is.
            out = {};
            out.Primary = compiler->builder->CreateLoad(objectType, earlyValueSlot,
                                                         "cxx.ternary.prvalue.value");
            out.BaseType = objectType;
            out.Storage = earlyValueSlot;
            out.TypeAndValue.TypeName = defaultType;
            out.IsRvalue = true;
            out.IsCxxPrvalueTemp = true;
            out.RareFields.mut().CxxPlaceGuardType = defaultType;
            compiler->RegisterOwnedStructTemp(earlyValueSlot, defaultType, earlyValueLive);
            return true;
        }
        out = {};
        out.Primary = llvm::UndefValue::get(objectType);
        out.BaseType = objectType;
        out.TypeAndValue.TypeName = defaultType;
        out.IsRvalue = true;
        out.IsCxxDirectConstruction = true;
        out.RareFields.mut().CxxDirectConstructionType = defaultType;
        if (!children.empty()) out.RareFields.mut().CxxDirectConstructionArguments = std::move(children);
        out.RareFields.mut().CxxDeferredTernaryShape = (guardPlace ? "@G" : "") + shape;
        return true;
}

/*
 * A view read out of a struct FIELD names no declared slot, so recover the element from the
 * field's own declaration. Three addressings, one question: the field GEP handed in as storage,
 * a load off that GEP, or an `extractvalue` out of a by-value struct that never reached memory
 * (a call result). Anything unresolvable stays unnamed - the caller then leaves the join alone.
 */
bool MainListener::ViewFieldElementForRead(llvm::Value* value, llvm::Value* storage,
                                           LLVMBackend::TypeAndValue& out) const {
        auto* compiler = compilerLLVM;
        if (storage == nullptr)
            if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value))
                storage = load->getPointerOperand();
        if (const auto* field = compiler->FindDeclaredFieldTypeAndValueForStorage(storage);
            field != nullptr && field->IsArrayView)
        {
            out = *field;
            return true;
        }
        if (const auto* field = compiler->FindDeclaredFieldTypeAndValueForValue(value);
            field != nullptr && field->IsArrayView)
        {
            out = *field;
            return true;
        }
        return false;
    }

/*
 * A `T[]` view is a thin pointer, so a '?:' arm names its element only where the front end knew
 * it: the declared slot the arm was loaded from, the struct field it was read out of, the callee's
 * declared return type, or an inner join already stamped in the ledger. An arm that resolves to
 * none of those stays unnamed and the join is left alone (status quo: the element gate then takes
 * its unnamed escape).
 */
bool MainListener::TernaryArmViewType(llvm::Value* value, llvm::Value* storage,
                                      LLVMBackend::TypeAndValue& out) const {
        if (value == nullptr || !value->getType()->isPointerTy()) return false;
        auto* compiler = compilerLLVM;
        if (const auto* join = compiler->FindViewJoinType(value)) { out = *join; return true; }
        if (storage == nullptr)
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                storage = load->getPointerOperand();
        if (storage != nullptr)
        {
            if (const auto* declared = compiler->FindDeclaredTypeAndValueForStorage(storage);
                declared != nullptr && declared->IsArrayView)
            {
                out = *declared;
                return true;
            }
        }
        // A FIXED array arm never loads: it decays to an all-zero GEP off its own storage, so
        // recover that storage. It indexes by its OWN element, so name it and reshape it into
        // the view it decays to.
        const llvm::Value* arrayStorage = storage;
        if (arrayStorage == nullptr)
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value);
                gep != nullptr && gep->getSourceElementType()->isArrayTy()
                && gep->hasAllZeroIndices())
                arrayStorage = gep->getPointerOperand();
        const llvm::Value* fixedSlot = arrayStorage != nullptr ? arrayStorage : value;
        const auto* fixed = compiler->FindDeclaredTypeAndValueForStorage(fixedSlot);
        // A fixed-array FIELD names no local slot; its element lives on the field's declaration.
        if (fixed == nullptr && arrayStorage != nullptr)
            fixed = compiler->FindDeclaredFieldTypeAndValueForStorage(arrayStorage);
        if (fixed != nullptr && !fixed->IsArrayView && fixed->ConstArraySize != 0)
        {
            LLVMBackend::TypeAndValue shaped = *fixed;
            if (compiler->ReshapeFixedArrayAsView(shaped)) { out = shaped; return true; }
        }
        // A FIELD read names no local slot; its element lives on the field's declaration.
        if (ViewFieldElementForRead(value, storage, out)) return true;
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(value))
            if (const auto* symbol = compiler->FindSymbolForFunction(call->getCalledFunction());
                symbol != nullptr && symbol->ReturnType.IsArrayView)
            {
                out = symbol->ReturnType;
                return true;
            }
        return false;
    }

// A `nullptr` / `default` arm carries no element of its own, so it is a NULL VIEW of whatever the
// other arm indexes - it never makes the join unnameable.
static bool TernaryArmIsNullView(llvm::Value* value) {
        auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
        return constant != nullptr && constant->getType()->isPointerTy() && constant->isNullValue();
    }

/*
 * Agreeing arms hand their element to the join so every binding door judges it; disagreeing arms
 * are rejected here, where the two elements are still both in view. One named arm plus a null
 * constant is still named: the null arm inherits the named element. Only a join where NEITHER arm
 * names an element stays unnamed (status quo: the element gate takes its unnamed escape).
 */
void MainListener::PropagateTernaryViewElement(antlr4::ParserRuleContext* ctx,
                                               llvm::Value* trueValue, llvm::Value* trueStorage,
                                               llvm::Value* falseValue, llvm::Value* falseStorage,
                                               llvm::Value* join, bool nullCoalesce,
                                               const LLVMBackend::TypedValue* trueShape,
                                               const LLVMBackend::TypedValue* falseShape) {
        LLVMBackend::TypeAndValue trueType;
        LLVMBackend::TypeAndValue falseType;
        bool trueNamed = TernaryArmViewType(trueValue, trueStorage, trueType);
        bool falseNamed = TernaryArmViewType(falseValue, falseStorage, falseType);
        auto recoverShape = [&](const LLVMBackend::TypedValue* shape,
                                LLVMBackend::TypeAndValue& type) {
            if (shape == nullptr || !shape->hasSourceType) return false;
            type = shape->sourceType;
            if (type.IsArrayView) return true;
            return type.ConstArraySize != 0 && compilerLLVM->ReshapeFixedArrayAsView(type);
        };
        if (!trueNamed) trueNamed = recoverShape(trueShape, trueType);
        if (!falseNamed) falseNamed = recoverShape(falseShape, falseType);
        if (!trueNamed && !falseNamed) return;
        if (!trueNamed)
        {
            if (!TernaryArmIsNullView(trueValue)) return;
            trueType = falseType;
        }
        else if (!falseNamed)
        {
            if (!TernaryArmIsNullView(falseValue)) return;
            falseType = trueType;
        }
        std::string trueElement;
        std::string falseElement;
        if (compilerLLVM->ArrayViewElementMismatch(trueType, falseType, trueElement, falseElement))
        {
            if (nullCoalesce)
                LogErrorContext(ctx, compilerLLVM->LocalizeMessage(
                    "cannot join an array view of '{}' with an array view of '{}' in a '??' - a "
                    "view indexes by its own element, so both arms must share it",
                    { trueElement, falseElement }));
            else
                LogErrorContext(ctx, compilerLLVM->LocalizeMessage(
                    "cannot join an array view of '{}' with an array view of '{}' in a '?:' - a "
                    "view indexes by its own element, so both arms must share it",
                    { trueElement, falseElement }));
            return;
        }
        LLVMBackend::TypeAndValue joinType;
        joinType.TypeName = trueType.TypeName;
        joinType.Pointer = true;
        joinType.ElemPointer = trueType.ElemPointer;
        joinType.IsArrayView = true;
        joinType.IsInterface = trueType.IsInterface;
        if (join != nullptr) compilerLLVM->RegisterViewJoinType(join, joinType);
    }

LLVMBackend::TypeAndValue MainListener::InferTernaryArmType(llvm::Value* value) {
        LLVMBackend::TypeAndValue result;
        if (value == nullptr) return result;
        auto* compiler = compilerLLVM;
        auto* type = value->getType();
        if (type->isPointerTy())
        {
            result.TypeName = compiler->ResolvePointerElementTypeName(value);
            if (!result.TypeName.empty()) result.Pointer = true;
            return result;
        }
        if (type == compiler->GetFatPtrType())
        {
            result.TypeName = compiler->FindFatInterfaceValueTypeName(value);
            result.IsInterface = !result.TypeName.empty()
                && result.TypeName != LLVMBackend::kAmbiguousFatInterface;
            return result;
        }
        result.TypeName = LLVMTypeToTypeName(type);
        return result;
    }

LLVMBackend::TypeAndValue MainListener::InferTernaryArmType(
        const LLVMBackend::TypedValue& value) {
        if (value.hasSourceType) return value.sourceType.get();
        auto result = InferTernaryArmType(value.value);
        if (result.Pointer && !value.sourceTypeName.empty())
        {
            result.TypeName = value.sourceTypeName;
            result.ElemPointer = value.elemPointer;
            result.PointerDepth = value.pointerDepth;
        }
        return result;
    }

void MainListener::RejectPointeeCompare(const LLVMBackend::TypedValue& lhs,
                                        const LLVMBackend::TypedValue& rhs) {
        const LLVMBackend::TypeAndValue left = InferTernaryArmType(lhs);
        const LLVMBackend::TypeAndValue right = InferTernaryArmType(rhs);
        // The predicate decays only its source: put a lone fixed-array operand there.
        auto fixedArray = [](const LLVMBackend::TypeAndValue& t) {
            return !t.IsArrayView && LLVMBackend::RowAsFixedArray(t).ConstArraySize > 0;
        };
        if (fixedArray(right) && !fixedArray(left))
            compilerLLVM->RejectImplicitPointeePointerStore(right, left);
        else
            compilerLLVM->RejectImplicitPointeePointerStore(left, right);
    }

/*
 * The pointee of a pointer join whose element ledger is empty. A `??` names it from the arms that
 * have a pointee (a null arm is skipped). A `?:` (phi / select) needs every non-null arm to name
 * the same pointee, else nothing is proven. Reads the joined value's arms only, never its text.
 */
LLVMBackend::TypeAndValue MainListener::JoinedPointerArmType(llvm::Value* joined) {
        LLVMBackend::TypeAndValue result;
        if (joined == nullptr || !joined->getType()->isPointerTy()) return result;
        std::string name;
        bool hasVoidPointer = false;
        bool incompatiblePointees = false;
        auto notePointee = [&](const LLVMBackend::TypeAndValue& armType) {
            if (armType.TypeName == "void" && armType.Pointer && !armType.ElemPointer
                && armType.PointerDepth < 2 && !armType.IsInterface
                && !armType.IsInterfacePointer && !armType.IsFunctionPointer)
            {
                hasVoidPointer = true;
                return;
            }
            if (name.empty()) name = armType.TypeName;
            else if (name != armType.TypeName) incompatiblePointees = true;
        };
        // One arm's pointee: owned-new ledger first (a `new` call returns void*), then the arm's
        // spelling, then the DECLARED type of a loaded slot (nullptr-initialized local/global/field).
        auto armPointee = [&](llvm::Value* arm) {
            if (const auto* owned = compilerLLVM->FindOwnedNewTemp(arm);
                owned != nullptr && !owned->TypeName.empty())
            {
                LLVMBackend::TypeAndValue named;
                named.TypeName = owned->TypeName;
                named.Pointer = true;
                return named;
            }
            auto armType = InferTernaryArmType(arm);
            if (armType.TypeName.empty())
            {
                if (const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arm);
                    load != nullptr)
                {
                    const auto* slot = load->getPointerOperand();
                    const auto* declared = compilerLLVM->FindDeclaredTypeAndValueForStorage(slot);
                    if (declared == nullptr)
                        declared = compilerLLVM->FindDeclaredFieldTypeAndValueForStorage(slot);
                    if (declared != nullptr && declared->Pointer && !declared->ElemPointer
                        && !declared->IsArrayView && !declared->IsSimd && !declared->IsInterface
                        && !declared->IsInterfacePointer && declared->ConstArraySize == 0)
                    {
                        armType.TypeName = declared->TypeName;
                        armType.Pointer = true;
                    }
                }
            }
            return armType;
        };
        if (const auto* join = compilerLLVM->FindNullCoalesceJoin(joined))
        {
            for (const auto& arm : join->Arms)
            {
                const auto armType = armPointee(arm.Value);
                if (!armType.Pointer || armType.TypeName.empty()) continue;
                notePointee(armType);
            }
        }
        else
        {
            llvm::SmallVector<llvm::Value*, 2> arms;
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(joined))
                arms.append(phi->incoming_values().begin(), phi->incoming_values().end());
            else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(joined))
            {
                arms.push_back(select->getTrueValue());
                arms.push_back(select->getFalseValue());
            }
            for (llvm::Value* arm : arms)
            {
                if (llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arm)) continue;
                const auto armType = armPointee(arm);
                if (!armType.Pointer || armType.TypeName.empty() || armType.IsInterface)
                    return result;
                notePointee(armType);
            }
        }
        if (hasVoidPointer) name = "void";
        else if (incompatiblePointees) return result;
        if (name.empty()) return result;
        result.TypeName = name;
        result.Pointer = true;
        return result;
    }

// C usual arithmetic conversions for a '?:' join: the unsigned arm wins only when its width
// covers the other's, so `cond ? (i64)-1 : 1u` stays signed.
static bool TernaryJoinIsUnsigned(bool trueUnsigned, unsigned trueBits,
                                  bool falseUnsigned, unsigned falseBits)
{
    // C promotes every integer narrower than int to signed int before this rank check, so a
    // mixed-sign narrow join (`cond ? (u8)255 : (i8)-1`) is a SIGNED int join.
    if (trueBits != 0 && trueBits < 32 && falseBits != 0 && falseBits < 32
        && trueUnsigned != falseUnsigned)
    {
        trueBits = falseBits = 32;
        trueUnsigned = falseUnsigned = false;
    }
    if (trueUnsigned == falseUnsigned) return trueUnsigned;
    return trueUnsigned ? trueBits >= falseBits : falseBits >= trueBits;
}

// An unscoped C++ enum arm reads unsigned through its backing, but clang promotes it first
// ([conv.prom]: int when the values fit), so the join takes the promoted type's signedness.
static std::string UnscopedEnumArmPromotedType(LLVMBackend* compiler, const LLVMBackend::TypedValue& shape)
{
    if (!shape.hasSourceType || shape.sourceType.get().IsScopedEnum) return {};
    const std::string identity = !shape.cxxArithIdentity.empty()
        ? shape.cxxArithIdentity.get() : shape.sourceType.get().TypeName;
    return compiler->CxxEnumPromotedTypeName(identity);
}

static bool TernaryArmIsUnsigned(LLVMBackend* compiler, const LLVMBackend::TypedValue& shape)
{
    const std::string promoted = UnscopedEnumArmPromotedType(compiler, shape);
    if (!promoted.empty())
        return LLVMBackend::TypeAndValue{ .TypeName = promoted }.IsUnsignedInteger() != -1;
    return shape.isUnsigned;
}

// The common type of two `?:` arms, shared with `??`: a same-type pair keeps its type, otherwise
// C promotion and the usual conversions. An enum arm is replaced by its promoted type.
LLVMBackend::TypeAndValue MainListener::ConditionalArmCommonType(
    LLVMBackend::TypeAndValue& left, LLVMBackend::TypeAndValue& right)
{
    auto* compiler = compilerLLVM;
    LLVMBackend::TypeAndValue common;
    auto isEnum = [&](const LLVMBackend::TypeAndValue& type) {
        return !compiler->ResolveEnumTypeName(type.TypeName).empty();
    };
    // Same-type arms keep their type with no promotion ([expr.cond]/7), lvalues included. A C
    // enumerator (EnumBacking "int", RegisterCEnums) and its enum's u32 value differ in type.
    if (!left.TypeName.empty() && left.TypeName == right.TypeName
        && left.IntegralSpelling() == right.IntegralSpelling())
    {
        common = left;
        // A const lvalue in EITHER arm makes the joined lvalue const ([expr.cond]/4).
        if (!common.Pointer && !right.Pointer && right.IsConstObject()) common.ConstMask |= right.ConstMask;
    }
    else
    {
        if (isEnum(left))
        {
            const std::string enumKey = compiler->ResolveEnumTypeName(left.TypeName);
            if (compiler->IsScopedEnumTypeName(enumKey)) left.TypeName.clear();
            else if (auto promoted = compiler->enumPromotedTypes_.find(enumKey);
                     promoted != compiler->enumPromotedTypes_.end())
                left.TypeName = promoted->second;
            else left.TypeName = !left.Rare.get().EnumBacking.empty() ? left.Rare.get().EnumBacking
                : compiler->GetEnumBackingType(enumKey);
        }
        if (isEnum(right))
        {
            const std::string enumKey = compiler->ResolveEnumTypeName(right.TypeName);
            if (compiler->IsScopedEnumTypeName(enumKey)) right.TypeName.clear();
            else if (auto promoted = compiler->enumPromotedTypes_.find(enumKey);
                     promoted != compiler->enumPromotedTypes_.end())
                right.TypeName = promoted->second;
            else right.TypeName = !right.Rare.get().EnumBacking.empty() ? right.Rare.get().EnumBacking
                : compiler->GetEnumBackingType(enumKey);
        }
        auto promoted = [](std::string type) {
            if (type == "bool" || type == "char" || type == "i8" || type == "u8"
                || type == "short" || type == "i16" || type == "u16"
                || type == "c8" || type == "c16" || type == "c32" || type == "wchar")
                return std::string("int");
            if (type == "i32") return std::string("int");
            return type;
        };
        std::string a = promoted(left.TypeName), b = promoted(right.TypeName);
        auto floatRank = [](const std::string& type) {
            return type == "longdouble" ? 3 : type == "double" ? 2 : type == "float" ? 1 : 0;
        };
        auto integer = [](const std::string& type) {
            if (type == "int") return std::pair(3, false);
            if (type == "u32" || type == "uint") return std::pair(3, true);
            if (type == "long") return std::pair(4, false);
            if (type == "ulong") return std::pair(4, true);
            if (type == "i64") return std::pair(5, false);
            if (type == "u64") return std::pair(5, true);
            return std::pair(0, false);
        };
        if (!a.empty() && !b.empty() && (floatRank(a) || floatRank(b)))
            common.TypeName = floatRank(a) >= floatRank(b) ? a : b;
        else
        {
            auto [arank, aunsigned] = integer(a);
            auto [brank, bunsigned] = integer(b);
            if (arank != 0 && brank != 0)
            {
                if (a == b) common.TypeName = a;
                else if (aunsigned == bunsigned)
                    common.TypeName = arank >= brank ? a : b;
                else
                {
                    const std::string& unsignedType = aunsigned ? a : b;
                    const std::string& signedType = aunsigned ? b : a;
                    const int urank = integer(unsignedType).first;
                    const int srank = integer(signedType).first;
                    LLVMBackend::TypeAndValue signedTv;
                    signedTv.TypeName = signedType;
                    LLVMBackend::TypeAndValue unsignedTv;
                    unsignedTv.TypeName = unsignedType;
                    llvm::Type* signedLlvm = compiler->GetType(signedTv);
                    llvm::Type* unsignedLlvm = compiler->GetType(unsignedTv);
                    if (urank >= srank) common.TypeName = unsignedType;
                    else if (signedLlvm != nullptr && unsignedLlvm != nullptr
                             && signedLlvm->getIntegerBitWidth()
                                 > unsignedLlvm->getIntegerBitWidth())
                        common.TypeName = signedType;
                    else
                        common.TypeName = signedType == "int" ? "u32"
                            : signedType == "long" ? "ulong" : "u64";
                }
            }
        }
    }
    return common;
}

// The one implicit scalar conversion a class offers (its own result name), or empty when none or several.
std::string ClassSoleScalarConversionResult(LLVMBackend* compiler, const std::string& className)
{
    compiler->EnsureCxxConversionOperatorsProjected(className);
    const auto* info = compiler->GetCxxClassInfo(className);
    if (info == nullptr) return {};
    std::string sole;
    for (const auto& method : info->directMethods)
    {
        // directMethods map a `T&` return as a bare pointer; the clang spelling says it is a reference.
        CxxReferenceKind returnRef = CxxReferenceKind::None;
        CxxSpellingWithoutRef(method.raw.retType, &returnRef);
        const auto& result = method.ret;
        const bool scalarResult = !result.Pointer || result.IsCxxRef()
            || result.IsAlias || result.IsRvalueRef || returnRef == CxxReferenceKind::Lvalue;
        if (!method.spellable || !method.raw.isConversion || method.raw.isExplicit
            || method.raw.isDeleted || !method.raw.bindRefusal.empty() || !scalarResult
            || !LLVMBackend::IsPrimitiveTypeName(compiler->ResolveTypeAlias(method.ret.TypeName)))
            continue;
        if (!sole.empty() && sole != method.ret.TypeName) return {};
        sole = method.ret.TypeName;
    }
    return sole;
}

// clang joins an unscoped enum arm with a class arm by the usual arithmetic conversions of the
// promoted enum and the class's conversion result ([expr.cond]); other joins keep scalarType.
static LLVMBackend::TypeAndValue ClassArmJoinTarget(LLVMBackend* compiler,
    const LLVMBackend::TypeAndValue& classType, const LLVMBackend::TypedValue& scalarShape,
    const LLVMBackend::TypeAndValue& scalarType)
{
    const std::string promoted = UnscopedEnumArmPromotedType(compiler, scalarShape);
    const std::string result = promoted.empty() ? std::string()
        : ClassSoleScalarConversionResult(compiler, classType.TypeName);
    if (result.empty()) return scalarType;
    LLVMBackend::TypeAndValue p{ .TypeName = promoted }, r{ .TypeName = result };
    if (r.IsFloatingPoint() != -1) return r;
    const int widthP = p.IsInteger(), widthR = r.IsInteger();
    if (widthP == -1 || widthR == -1) return scalarType;
    // LLP64: `long` outranks a same-width `int`; a signed long beside an unsigned int joins as `ulong`.
    const std::string resultName = CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(result));
    if (widthR == widthP && (resultName == "long" || resultName == "ulong")
        && CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(promoted)) != resultName)
        return p.IsUnsignedInteger() != -1 ? LLVMBackend::TypeAndValue{ .TypeName = "ulong" } : r;
    if (widthR > widthP || (widthR == widthP && r.IsUnsignedInteger() != -1)) return r;
    return p;
}



// Distinct pointer pointees need an explicit cast, except for a direct C++ derived-to-base join.
static bool UnrelatedPointerJoinTypes(LLVMBackend* compiler,
                                      const LLVMBackend::TypeAndValue& a,
                                      const LLVMBackend::TypeAndValue& b)
{
    auto depth = [](const LLVMBackend::TypeAndValue& t) {
        return t.ValuePointerDepth();
    };
    if (!a.Pointer || !b.Pointer || a.IsFunctionPointer || b.IsFunctionPointer
        || a.IsInterface || b.IsInterface || a.IsInterfacePointer || b.IsInterfacePointer
        || a.IsArrayView || b.IsArrayView || a.ElemPointer != b.ElemPointer
        || depth(a) != depth(b))
        return false;
    const std::string an = compiler->ResolveTypeAlias(a.TypeName);
    const std::string bn = compiler->ResolveTypeAlias(b.TypeName);
    if (an.empty() || bn.empty() || an == bn) return false;
    // Builtin synonyms (i32/int, i16/short, long/iN) are one type, as in assignment.
    if (LLVMBackend::CanonicalPointeeTypeName(an) == LLVMBackend::CanonicalPointeeTypeName(bn)) return false;
    if (depth(a) == 1 && !a.ElemPointer)
    {
        auto from = a;
        auto to = b;
        from.TypeName = an;
        to.TypeName = bn;
        if (compiler->IsCxxDerivedToBasePointer(from, to)) return false;
        std::swap(from, to);
        if (compiler->IsCxxDerivedToBasePointer(from, to)) return false;
    }
    return true;
}


// `c ? d : vp` into a `void*` destination: the composite pointer type is `void*` (clang). A call
// argument's destination counts only when it is the sole candidate's parameter, never a provisional one.
static bool VoidPointerJoinIntoVoidDestination(LLVMBackend* compiler,
                                               const LLVMBackend::TypeAndValue& a,
                                               const LLVMBackend::TypeAndValue& b,
                                               const LLVMBackend::TypeAndValue* dest,
                                               bool provisionalDestination)
{
    if (provisionalDestination) return false;
    auto objectPointer = [](const LLVMBackend::TypeAndValue& t) {
        return t.Pointer && !t.IsFunctionPointer && !t.IsArrayView && !t.IsInterface
            && !t.IsInterfacePointer && !t.IsSimd;
    };
    auto voidPointer = [&](const LLVMBackend::TypeAndValue& t) {
        return objectPointer(t) && t.ValuePointerDepth() == 1 && !t.ElemPointer
            && compiler->ResolveTypeAlias(t.TypeName) == "void";
    };
    return dest != nullptr && voidPointer(*dest) && objectPointer(a) && objectPointer(b)
        && (voidPointer(a) || voidPointer(b));
}

static bool IsVoidDataPointerJoinDestination(LLVMBackend* compiler,
                                            const LLVMBackend::TypeAndValue* dest)
{
    return dest != nullptr && dest->Pointer && dest->ValuePointerDepth() == 1 && !dest->ElemPointer
        && !dest->IsArrayView
        && !dest->IsInterface && !dest->IsInterfacePointer && !dest->IsSimd
        && compiler->ResolveTypeAlias(dest->TypeName) == "void"
        && compiler->ParameterStoresData(*dest);
}

static bool ConditionalArmCarriesCodeValue(LLVMBackend* compiler,
        const LLVMBackend::TypeAndValue& type, llvm::Value* value, size_t occurrence)
{
    return compiler->ConditionalArmIsCodeValue(type, value, occurrence);
}

static bool IsFunctionPointerJoinArm(const LLVMBackend::TypeAndValue& type, llvm::Value* value)
{
    return type.IsFunctionPointer || llvm::isa_and_nonnull<llvm::Function>(value);
}

static bool IsFunctionPointerOrNullJoin(const LLVMBackend::TypeAndValue& a, llvm::Value* aValue,
        const LLVMBackend::TypeAndValue& b, llvm::Value* bValue, bool aNull, bool bNull)
{
    const bool aFunction = IsFunctionPointerJoinArm(a, aValue);
    const bool bFunction = IsFunctionPointerJoinArm(b, bValue);
    return (aFunction || aNull) && (bFunction || bNull) && (aFunction || bFunction);
}

static bool IsDataPointerJoinArm(const LLVMBackend::TypeAndValue& type)
{
    return type.Pointer && !type.IsFunctionPointer && !type.IsArrayView && !type.IsInterface
        && !type.IsInterfacePointer && !type.IsSimd;
}

static bool IsFunctionAndDataPointerJoin(const LLVMBackend::TypeAndValue& a,
        llvm::Value* aValue, size_t aOccurrence, const LLVMBackend::TypeAndValue& b,
        llvm::Value* bValue, size_t bOccurrence, LLVMBackend* compiler)
{
    const bool aCode = ConditionalArmCarriesCodeValue(compiler, a, aValue, aOccurrence);
    const bool bCode = ConditionalArmCarriesCodeValue(compiler, b, bValue, bOccurrence);
    if (aCode == bCode) return false;
    const auto& codeType = aCode ? a : b;
    const auto& dataType = aCode ? b : a;
    return IsFunctionPointerJoinArm(codeType, aCode ? aValue : bValue)
        && IsDataPointerJoinArm(dataType);
}

static bool IsThinFunctionAndDataPointerJoin(const LLVMBackend::TypeAndValue& a,
        llvm::Value* aValue, size_t aOccurrence, const LLVMBackend::TypeAndValue& b,
        llvm::Value* bValue, size_t bOccurrence, LLVMBackend* compiler)
{
    const bool aCode = ConditionalArmCarriesCodeValue(compiler, a, aValue, aOccurrence);
    const bool bCode = ConditionalArmCarriesCodeValue(compiler, b, bValue, bOccurrence);
    if (aCode == bCode) return false;
    const auto& codeType = aCode ? a : b;
    const auto& dataType = aCode ? b : a;
    const auto* codeValue = aCode ? aValue : bValue;
    return (codeType.IsThinFnPtr() || llvm::isa_and_nonnull<llvm::Function>(codeValue))
        && IsDataPointerJoinArm(dataType);
}

static std::string FunctionAndDataPointerJoinDiagnostic(const char* op,
        const LLVMBackend::TypeAndValue& a, llvm::Value* aValue, size_t aOccurrence,
        const LLVMBackend::TypeAndValue& b, llvm::Value* bValue, size_t bOccurrence,
        LLVMBackend* compiler)
{
    const bool aCode = ConditionalArmCarriesCodeValue(compiler, a, aValue, aOccurrence);
    const auto& dataType = aCode ? b : a;
    return std::format("the '{}' arms join a data pointer and a function pointer; cast the "
        "function-pointer arm to '{}'", op, SpellType(*compiler, dataType));
}

static bool ConstVoidPointerJoinNeedsContext(LLVMBackend* compiler,
        const LLVMBackend::TypeAndValue& a, const LLVMBackend::TypeAndValue& b,
        const LLVMBackend::TypedValue& aShape, const LLVMBackend::TypedValue& bShape)
{
        auto objectPointer = [](const LLVMBackend::TypeAndValue& type) {
            return type.Pointer && !type.IsFunctionPointer && !type.IsArrayView
                && !type.IsInterface && !type.IsInterfacePointer && !type.IsSimd
                && !type.ElemPointer && type.ValuePointerDepth() == 1;
        };
        auto isVoidPointer = [&](const LLVMBackend::TypeAndValue& type) {
            return objectPointer(type) && compiler->ResolveTypeAlias(type.TypeName) == "void";
        };
        if (!objectPointer(a) || !objectPointer(b) || (!isVoidPointer(a) && !isVoidPointer(b)))
            return false;
        auto hasPointeeConst = [](const LLVMBackend::TypedValue& shape) {
            uint32_t mask = shape.cxxPointeeConstMask;
            if (shape.hasSourceType) mask |= shape.sourceType.get().PointeeConstMask();
            if (shape.cxxPointeeConst) mask |= 1u;
            return mask != 0;
        };
        return hasPointeeConst(aShape) || hasPointeeConst(bShape);
}

// The interface a `?:` result is boxed into (`IS s = ...`, `unique<IS>`), else empty.
static std::string TernaryInterfaceDestination(LLVMBackend& compiler,
                                               const LLVMBackend::TypeAndValue& expected) {
        if (expected.TypeName.empty()) return {};
        if (compiler.IsCoreUniqueType(expected.TypeName))
        {
            std::string inner = MangledGenericArgument(compiler, expected.TypeName);
            return compiler.IsInterfaceType(inner) ? inner : std::string{};
        }
        std::string name = compiler.ResolveTypeAlias(expected.TypeName);
        return (expected.IsInterface || compiler.IsInterfaceType(name))
            && expected.PointerDepth <= 1 && !expected.ElemPointer ? name : std::string{};
}

bool MainListener::TernaryPointerJoinIsRejected(LLVMBackend* compiler,
        const LLVMBackend::TypeAndValue& trueType, const LLVMBackend::TypeAndValue& falseType,
        bool trueSimd, bool falseSimd, bool trueArrayView, bool falseArrayView,
        bool trueNullArm, bool falseNullArm, const std::string& interfaceDestination,
        bool destinationPointer)
{
        if (trueSimd || falseSimd || trueArrayView || falseArrayView
            || trueNullArm || falseNullArm
            || !UnrelatedPointerJoinTypes(compiler, trueType, falseType))
            return false;
        if (trueType.PointerDepth > 1 || trueType.ElemPointer
            || falseType.PointerDepth > 1 || falseType.ElemPointer)
            return true;
        const std::string trueClass = compiler->ResolveTypeAlias(trueType.TypeName);
        const std::string falseClass = compiler->ResolveTypeAlias(falseType.TypeName);
        if (!interfaceDestination.empty())
            return !compiler->StructImplementsInterface(trueClass, interfaceDestination)
                || !compiler->StructImplementsInterface(falseClass, interfaceDestination);
        if (destinationPointer) return true;
        return !ClassesShareInterface(trueClass, falseClass);
}

static bool IsNestedConditionalJoinArm(antlr4::ParserRuleContext* ctx)
{
        for (auto* node = ctx == nullptr ? nullptr : ctx->parent; node != nullptr; )
        {
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr) return false;
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(rule);
                conditional != nullptr
                && (conditional->Question() != nullptr
                    || conditional->QuestionQuestion() != nullptr))
                return true;
            if (rule->children.size() == 1)
            {
                node = rule->parent;
                continue;
            }
            if (rule->children.size() == 3)
            {
                auto* left = TreeAs<antlr4::tree::TerminalNode>(rule->children[0]);
                auto* right = TreeAs<antlr4::tree::TerminalNode>(rule->children[2]);
                if (left != nullptr && right != nullptr
                    && left->getSymbol()->getType() == CFlatParser::LeftParen
                    && right->getSymbol()->getType() == CFlatParser::RightParen)
                {
                    node = rule->parent;
                    continue;
                }
            }
            return false;
        }
        return false;
}

// The suffix token after `(a ? b : c)` when the join is the receiver of a postfix chain, else empty.
static std::string ParenReceiverSuffix(antlr4::tree::ParseTree* node)
{
        bool parens = false;
        for (; node != nullptr; node = node->parent)
        {
            auto* parent = TreeAs<antlr4::ParserRuleContext>(node->parent);
            if (parent == nullptr) return {};
            if (RuleAs<CFlatParser::PostfixExpressionContext>(parent) != nullptr
                && parent->children.size() > 1)
                return parens && parent->children[0] == node ? parent->children[1]->getText() : std::string();
            const bool paren = parent->children.size() == 3
                && parent->children[0]->getText() == "(" && parent->children[2]->getText() == ")";
            if (!paren && parent->children.size() != 1) return {};
            parens = parens || paren;
        }
        return {};
}

// `(a ? b : c).m`: the join is the receiver of a member access.
static bool IsParenMemberReceiver(antlr4::tree::ParseTree* node)
{
        return ParenReceiverSuffix(node) == ".";
}

// `(a ?? b)?.m`: the guard branches before the member runs, so the receiver needs its home first.
static bool IsParenGuardedReceiver(antlr4::tree::ParseTree* node)
{
        return ParenReceiverSuffix(node) == "?.";
}

// The operator rule `node` is a whole operand of, through parentheses, else null.
static antlr4::ParserRuleContext* OperandOfRule(antlr4::tree::ParseTree* node)
{
        for (; node != nullptr; node = node->parent)
        {
            auto* parent = TreeAs<antlr4::ParserRuleContext>(node->parent);
            if (parent == nullptr) return nullptr;
            auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(parent);
            const bool paren = primary != nullptr && primary->expression() != nullptr
                && primary->children.size() == 3;
            if (!paren && parent->children.size() != 1) return parent;
        }
        return nullptr;
}

static bool IsEqualityOperand(antlr4::tree::ParseTree* node)
{
        return RuleAs<CFlatParser::EqualityExpressionContext>(OperandOfRule(node)) != nullptr;
}

// The join is only tested: a condition of `if`, a loop, `?:`, or an operand of `!`, `&&`, `||`.
static bool IsConditionOperand(antlr4::tree::ParseTree* node)
{
        auto* rule = OperandOfRule(node);
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(rule))
            return unary->unaryOperator() != nullptr && unary->unaryOperator()->getText() == "!";
        if (auto* join = RuleAs<CFlatParser::ConditionalExpressionContext>(rule))
            return join->Question() != nullptr && join->logicalOrExpression()->getSourceInterval()
                .properlyContains(node->getSourceInterval());
        return RuleAs<CFlatParser::SelectionStatementContext>(rule) != nullptr
            || RuleAs<CFlatParser::IterationStatementContext>(rule) != nullptr
            || RuleAs<CFlatParser::ForConditionContext>(rule) != nullptr
            || RuleAs<CFlatParser::LogicalAndExpressionContext>(rule) != nullptr
            || RuleAs<CFlatParser::LogicalOrExpressionContext>(rule) != nullptr;
}

// The outermost `?:` / `??` whose value the join `ctx` becomes when `ctx` is an operand of a `??`.
static CFlatParser::ConditionalExpressionContext* EnclosingCoalesce(CFlatParser::ConditionalExpressionContext* ctx)
{
        auto* root = RuleAs<CFlatParser::ConditionalExpressionContext>(OperandOfRule(ctx));
        if (root == nullptr || root->QuestionQuestion() == nullptr) return nullptr;
        for (auto* next = root; next != nullptr;
             next = RuleAs<CFlatParser::ConditionalExpressionContext>(OperandOfRule(next)))
        {
            // The condition of a `?:` ends the value's path.
            if (next->Question() != nullptr && next->logicalOrExpression()->getSourceInterval()
                    .properlyContains(root->getSourceInterval()))
                break;
            root = next;
        }
        return root;
}

// The joined owner sits in one temporary, released after the full expression.
void MainListener::HoldJoinedOwner(llvm::Value* joined)
{
        auto* compiler = compilerLLVM;
        auto* slot = compiler->AllocaAtEntry(joined->getType(), nullptr, "argtemp");
        compiler->builder->CreateStore(joined, slot);
        compiler->RegisterOwnedStructTemp(slot, llvm::cast<llvm::StructType>(joined->getType())->getName().str());
        compiler->NoteArmOwnedSlot(joined, slot);
}

// `move (c ? a : b)` already emptied the slot the join read: a later read takes the value it moved out.
void MainListener::SpillMovedJoin(LLVMBackend::NamedVariable& value)
{
        auto* compiler = compilerLLVM;
        if (!llvm::isa_and_nonnull<llvm::PHINode>(value.Primary)) return;
        value.Storage = compiler->AllocaAtEntry(value.Primary->getType(), nullptr, "moved.join");
        compiler->builder->CreateStore(value.Primary, value.Storage);
}

// Why a unique left operand of '??' does not join with this raw right operand, naming the arm at fault.
std::string MainListener::OwnedCoalesceArmDiagnostic(CFlatParser::ConditionalExpressionContext* ctx,
        bool leftHandedOver, const std::string& uniqueType, llvm::Value* right)
{
        auto* compiler = compilerLLVM;
        const std::string left = CollapsedSourceText(ctx->logicalOrExpression());
        const std::string rightText = CollapsedSourceText(ctx->conditionalExpression());
        if (!compiler->IsCoreUniqueType(uniqueType))
            return std::format("cannot join '{0}' and '{1}' in a '\?\?': '{0}' is a '{2}' and '{1}' is a separate "
                "pointer; use each one in its own branch",
                left, rightText, compiler->DisplayCxxClassName(uniqueType));
        if (!leftHandedOver)
            return std::format("cannot join '{0}' and '{1}' in a '\?\?': '{0}' keeps its object, and '{1}' is a "
                "separate pointer; write 'move {0}' to hand the object over, or use each one in its own branch",
                left, rightText);
        const auto* fresh = compiler->FindOwnedNewTemp(right);
        if (fresh != nullptr && !compiler->IsRawArrayResult(right))
        {
            // Of a join of several classes, name one that does not fit.
            std::string made = fresh->TypeName;
            std::set<std::string> classes;
            CollectMadeClasses(right, classes);
            for (const auto& name : classes)
                if (!name.empty() && !NewFitsUniquePointee(name, MangledGenericArgument(*compiler, uniqueType)))
                    made = name;
            return std::format("cannot join '{}' and '{}*' in a '\?\?': the pointee types differ",
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = uniqueType }),
                compiler->DisplayCxxClassName(made));
        }
        return std::format("cannot join '{0}' and '{1}' in a '\?\?': '{0}' hands its object over, but '{1}' only "
            "uses an existing object and does not free it; make both arms hand an object over", left, rightText);
}

// The arm hands a core unique<T> value over: `move x`, a move-returning call, or a join of them.
bool MainListener::ArmHandsUniqueOver(llvm::Value* value, bool explicitMove)
{
        auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(value == nullptr ? nullptr : value->getType());
        return structTy != nullptr && structTy->hasName()
            && compilerLLVM->IsCoreUniqueType(structTy->getName().str())
            // `move mk().p` as an arm leaves the temporary its owner: nothing clears that slot here.
            && ((explicitMove && !compilerLLVM->JoinCarriesOwningTempUniqueField(value))
                || compilerLLVM->IsMovedOutPtrValue(value)
                || compilerLLVM->FindOwnedReturnEntry(value) != nullptr);
}

// An owner of `pointee` can hold a `new` object of class `made`: the class itself or one it derives from.
bool MainListener::NewFitsUniquePointee(const std::string& made, const std::string& pointee)
{
        auto* compiler = compilerLLVM;
        if (compiler->IsInterfaceType(pointee)) return compiler->StructImplementsInterface(made, pointee);
        const LLVMBackend::TypeAndValue from{ .TypeName = made, .Pointer = true, .PointerDepth = 1 };
        const LLVMBackend::TypeAndValue to{ .TypeName = pointee, .Pointer = true, .PointerDepth = 1 };
        return compiler->ResolveTypeAlias(made) == compiler->ResolveTypeAlias(pointee)
            || compiler->IsCxxDerivedToBasePointer(from, to);
}

// The classes of the objects a raw pointer holds: one, or one per arm of a (nested) join. "" is unknown.
void MainListener::CollectMadeClasses(llvm::Value* value, std::set<std::string>& classes, int depth)
{
        if (value == nullptr || llvm::isa<llvm::ConstantPointerNull>(value)) return;
        const auto arms = CollectPointerJoinArms(value);
        for (const auto& arm : arms)
            if (depth < kMaxNestedJoinDepth) CollectMadeClasses(arm.Value, classes, depth + 1);
            else classes.insert(std::string());
        if (!arms.empty()) return;
        const auto* fresh = compilerLLVM->FindOwnedNewTemp(value);
        classes.insert(compilerLLVM->ResolveTypeAlias(fresh != nullptr && !fresh->TypeName.empty()
            ? fresh->TypeName : compilerLLVM->ResolvePointerElementTypeName(value)));
}

// The arm can become `uniqueType` in its own block: null, a fresh `new`, or a handed-over owner.
bool MainListener::ArmConvertsToUnique(llvm::Value* value, bool explicitMove, const std::string& uniqueType)
{
        auto* compiler = compilerLLVM;
        if (value == nullptr) return false;
        const std::string pointee = MangledGenericArgument(*compiler, uniqueType);
        const bool interfacePointee = compiler->IsInterfaceType(pointee);
        if (ArmHandsUniqueOver(value, explicitMove))
        {
            const std::string type = llvm::cast<llvm::StructType>(value->getType())->getName().str();
            return type == uniqueType || (interfacePointee && compiler->StructImplementsInterface(
                MangledGenericArgument(*compiler, type), pointee));
        }
        if (!value->getType()->isPointerTy()) return false;
        if (llvm::isa<llvm::ConstantPointerNull>(value)) return true;
        const auto* fresh = compiler->FindOwnedNewTemp(value);
        if (fresh == nullptr || compiler->IsRawArrayResult(value)) return false;
        if (CollectPointerJoinArms(value).empty()) return NewFitsUniquePointee(fresh->TypeName, pointee);
        // A raw join is recorded under one arm's class: each arm must fit, and only an interface takes several.
        if (interfacePointee) return NestedJoinArmsBoxable(value, pointee, nullptr);
        std::set<std::string> classes;
        CollectMadeClasses(value, classes);
        return classes.size() == 1 && NewFitsUniquePointee(*classes.begin(), pointee);
}

// The arms of a joined owner sit in temporaries until a sink is known; the outer join takes them over.
void MainListener::AdoptHeldJoinArms(llvm::Value* join)
{
        auto* phi = llvm::dyn_cast_or_null<llvm::PHINode>(join);
        if (phi == nullptr) return;
        for (llvm::Value* arm : phi->incoming_values())
        {
            compilerLLVM->UnregisterOwnedStructTemp(compilerLLVM->FindArmOwnedSlot(arm));
            AdoptHeldJoinArms(arm);
        }
}

// `move a ?? new T(..)` is one owner: the arm is built as the unique value its partner hands over.
llvm::Value* MainListener::ConvertArmToUnique(llvm::Value* value, const std::string& uniqueType)
{
        auto* compiler = compilerLLVM;
        LLVMBackend::TypeAndValue type;
        type.TypeName = uniqueType;
        if (llvm::isa<llvm::ConstantPointerNull>(value))
            return llvm::Constant::getNullValue(compiler->GetType(type));
        LLVMBackend::NamedVariable source;
        source.Primary = value;
        source.BaseType = value->getType();
        source.IsOwning = true;
        llvm::Value* owner = nullptr;
        if (auto* structTy = llvm::dyn_cast<llvm::StructType>(value->getType()))
        {
            if (structTy->getName() == uniqueType) return value;
            source.TypeAndValue.TypeName = structTy->getName().str();
            compiler->SuppressCallerRelease(value);
            owner = compiler->BoxCoreUniqueImplementor(source, type);
            compiler->UnregisterOwnedStructTempsHolding(value);
        }
        else
        {
            const std::string pointee = MangledGenericArgument(*compiler, uniqueType);
            source.TypeAndValue.TypeName = compiler->FindOwnedNewTemp(value)->TypeName;
            source.TypeAndValue.Pointer = true;
            if (compiler->IsInterfaceType(pointee) && !CollectPointerJoinArms(value).empty())
            {
                // The arms of a raw join may differ in class: each is boxed with its own vtable.
                std::string failure;
                source.Primary = UpcastPointerJoinToInterface(value, pointee, &failure);
                if (source.Primary == nullptr)
                    compiler->LogErrorMessage("cannot convert '?:' arm to interface '{}': {}", { pointee, failure });
                source.BaseType = source.Primary->getType();
                source.TypeAndValue.TypeName = pointee;
                source.TypeAndValue.Pointer = false;
                source.TypeAndValue.IsInterface = true;
            }
            owner = compiler->CreateCoreUniqueFromRawPointerCall(source, type);
            compiler->SuppressCallerRelease(source.Primary);
            compiler->ConsumeOwnedNewTemp(value);
        }
        compiler->RegisterOwnedReturnTemp(owner, "new", type);
        return owner;
}

// The parameters a call's argument can go to: one entry per overload, by name or by position.
static std::vector<const LLVMBackend::TypeAndValue*> OwnerJoinParameters(
        const LLVMBackend::FunctionSymbol& callee, const std::vector<LLVMBackend::FunctionSymbol>& family,
        const std::string& name, size_t slot, size_t arity)
{
        std::vector<const LLVMBackend::TypeAndValue*> parameters;
        for (const auto& candidate : family)
        {
            if (candidate.IsCxx || candidate.IsMethod != callee.IsMethod || candidate.Parameters.size() < arity
                || (candidate.Parameters.size() > arity && candidate.DefaultArguments.empty())
                || (candidate.IsMethod && !callee.Parameters.empty()
                    && candidate.Parameters.front().TypeName != callee.Parameters.front().TypeName))
                continue;
            if (name.empty()) parameters.push_back(&candidate.Parameters[slot]);
            else
                for (const auto& parameter : candidate.Parameters)
                    if (parameter.VariableName == name) parameters.push_back(&parameter);
        }
        return parameters;
}

/*
 * True when an argument of an overloaded call joins owners. The overload is not known before every argument
 * is, so the join is parsed with no destination: its arms sit in temporaries, which an owning parameter takes
 * over and any other parameter leaves to be freed after the call (ResolveOwnerJoinArguments picks).
 * `ownedInterface`: the unique<I> that arms of different classes join as, when the overloads offer one.
 */
bool MainListener::IsOverloadedOwnerJoin(CFlatParser::AssignmentExpressionContext* argument,
        const LLVMBackend::FunctionSymbol& callee, const std::vector<LLVMBackend::FunctionSymbol>& family,
        const std::string& name, size_t slot, size_t arity, std::string& ownedInterface)
{
        auto* compiler = compilerLLVM;
        if (callee.IsCxx || slot >= arity || SoleJoinExpression(argument) == nullptr) return false;
        const auto parameters = OwnerJoinParameters(callee, family, name, slot, arity);
        if (parameters.size() < 2) return false;
        bool ownerMatters = false, otherTaker = false, twoInterfaces = false;
        for (const auto* parameter : parameters)
        {
            const bool owner = IsUniqueOwnerType(compiler, *parameter);
            const std::string interfaceName = parameter->IsInterface ? parameter->TypeName
                : owner ? MangledGenericArgument(*compiler, parameter->TypeName) : std::string();
            const bool ofInterface = !interfaceName.empty() && compiler->IsInterfaceType(interfaceName);
            const std::string unique = owner ? compiler->ResolveTypeAlias(parameter->TypeName)
                : MangleGenericInstance(*compiler, "unique", { interfaceName });
            ownerMatters = ownerMatters || owner || parameter->IsInterface || (parameter->Pointer && parameter->IsMove);
            otherTaker = otherTaker || parameter->Pointer || (owner && !ofInterface) || parameter->IsInterface;
            if (!ofInterface || !compiler->IsDataStructure(unique)) continue;
            twoInterfaces = twoInterfaces || (!ownedInterface.empty() && ownedInterface != unique);
            ownedInterface = unique;
        }
        if (twoInterfaces) ownedInterface.clear();
        if (!ownerMatters) return false;
        std::vector<CFlatParser::AssignmentExpressionContext*> arms;
        CollectJoinOperands(argument, arms);
        bool owner = false;
        std::set<std::string> made;
        for (auto* arm : arms)
            if (auto* fresh = AsDirectNew(arm)) made.insert(NewExpressionElementTypeName(fresh));
            else owner = owner || !IsNullptrLiteralExpressionTree(arm);
        // `new` arms alone join as their pointer, unless two classes have only an owned interface to go to.
        if (!owner && (made.size() < 2 || otherTaker || ownedInterface.empty())) return false;
        return ArmGivesOwnerUp(argument, false, compiler);
}

/*
 * Picks the overload once every argument is known. Each kind of arm (new, null, owner) is resolved alone, in
 * the place of the join: arms that agree decide, whatever the declaration order. Where they disagree a `new`
 * decides, then a null: it is the raw pointer a joined argument was always resolved as.
 */
void MainListener::ResolveOwnerJoinArguments(std::vector<LLVMBackend::NamedVariable>& arguments,
        const std::vector<OwnerJoinArgument>& joins, const LLVMBackend::FunctionSymbol& callee,
        const std::vector<LLVMBackend::FunctionSymbol>& family, size_t arity)
{
        auto* compiler = compilerLLVM;
        if (joins.empty() || arguments.size() > arity) return;
        const size_t missing = arity - arguments.size();   // an implicit receiver is not in `arguments`
        std::vector<LLVMBackend::FunctionSymbol> candidates;
        for (const auto& candidate : family)
        {
            if (candidate.IsCxx || candidate.IsMethod != callee.IsMethod || candidate.Parameters.size() < arity
                || (candidate.IsMethod && !callee.Parameters.empty()
                    && candidate.Parameters.front().TypeName != callee.Parameters.front().TypeName))
                continue;
            candidates.push_back(candidate);
            auto& last = candidates.back();
            last.Parameters.erase(last.Parameters.begin(), last.Parameters.begin() + missing);
            if (last.DefaultArguments.size() >= missing)
                last.DefaultArguments.erase(last.DefaultArguments.begin(), last.DefaultArguments.begin() + missing);
        }
        // The facts each kind of arm would hand to the overload scorer.
        struct Join { size_t index; std::vector<LLVMBackend::NamedVariable> kinds; bool null = false; };
        std::vector<Join> resolved;
        std::vector<llvm::Value*> placeholders;
        const auto dropPlaceholders = llvm::make_scope_exit([&]() {
            for (auto* value : placeholders) compiler->ConsumeOwnedNewTemp(value);
        });
        for (const auto& join : joins)
        {
            if (join.index >= arguments.size()) return;
            const auto& joined = arguments[join.index];
            auto* type = joined.Primary == nullptr ? nullptr
                : llvm::dyn_cast<llvm::StructType>(joined.Primary->getType());
            if (type == nullptr || !type->hasName() || !compiler->IsCoreUniqueType(type->getName().str())) continue;
            std::vector<CFlatParser::AssignmentExpressionContext*> arms;
            CollectJoinOperands(join.expression, arms);
            Join entry{ join.index };
            CFlatParser::NewExpressionContext* fresh = nullptr;
            bool owner = false, null = false;
            for (auto* arm : arms)
                if (auto* made = AsDirectNew(arm)) fresh = made;
                else (IsNullptrLiteralExpressionTree(arm) ? null : owner) = true;
            auto pointer = [&](const std::string& pointee) {
                LLVMBackend::NamedVariable facts;
                facts.BaseType = compiler->builder->getPtrTy();
                facts.TypeAndValue.VariableName = joined.TypeAndValue.VariableName;
                facts.TypeAndValue.TypeName = pointee;
                facts.TypeAndValue.Pointer = true;
                return facts;
            };
            if (fresh != nullptr)
            {
                // What the argument `new T()` is: an owned object of class T. The value only names it.
                auto facts = pointer(NewExpressionElementTypeName(fresh));
                facts.TypeAndValue.PointerDepth = 1;
                facts.InferSourceTypeName = facts.TypeAndValue.TypeName;
                facts.Primary = llvm::ConstantExpr::getIntToPtr(
                    compiler->builder->getInt64(join.index + 1), facts.BaseType);
                facts.IsRvalue = true;
                compiler->RegisterOwnedNewTemp(facts.Primary, facts.TypeAndValue.TypeName);
                placeholders.push_back(facts.Primary);
                entry.kinds.push_back(std::move(facts));
            }
            if (null)
            {
                auto facts = pointer(std::string());
                facts.TypeAndValue.Pointer = false;
                facts.TypeAndValue.IsCxxNullptrT = true;
                facts.Primary = llvm::ConstantPointerNull::get(compiler->builder->getPtrTy());
                facts.IsRvalue = true;
                entry.kinds.push_back(std::move(facts));
            }
            if (owner)
            {
                auto facts = joined;
                facts.IsRvalue = true;
                entry.kinds.push_back(std::move(facts));
                // Last, the owner lent as a plain pointer: an interface parameter takes that.
                const std::string pointee = MangledGenericArgument(*compiler, type->getName().str());
                if (!compiler->IsInterfaceType(pointee))
                {
                    auto lent = pointer(pointee);
                    lent.TypeAndValue.PointerDepth = 1;
                    lent.Primary = llvm::UndefValue::get(lent.BaseType);
                    entry.kinds.push_back(std::move(lent));
                }
            }
            resolved.push_back(std::move(entry));
        }
        if (resolved.empty()) return;
        // Every join at its first kind, then the later joins at their next kinds; the first pick decides.
        size_t combinations = 1;
        for (const auto& join : resolved) combinations = std::min<size_t>(256, combinations * join.kinds.size());
        std::optional<LLVMBackend::FunctionSymbol> picked;
        for (size_t n = 0; n < combinations && !picked; ++n)
        {
            auto values = arguments;
            size_t rest = n;
            for (auto join = resolved.rbegin(); join != resolved.rend(); ++join)
            {
                values[join->index] = join->kinds[rest % join->kinds.size()];
                rest /= join->kinds.size();
            }
            std::vector<std::pair<std::vector<LLVMBackend::NamedVariable>, LLVMBackend::FunctionSymbol>> viable;
            for (const auto& candidate : candidates)
            {
                // A lone null is no owner of an interface: `unique<I>(nullptr)` is refused.
                bool nullInterface = false;
                for (const auto& join : resolved)
                {
                    const auto* parameter = OwnerJoinTarget(candidate, values[join.index], join.index);
                    nullInterface = nullInterface || (parameter != nullptr
                        && llvm::isa<llvm::ConstantPointerNull>(values[join.index].Primary)
                        && IsUniqueOwnerType(compiler, *parameter)
                        && compiler->IsInterfaceType(MangledGenericArgument(*compiler, parameter->TypeName)));
                }
                if (nullInterface) continue;
                if (auto matched = compiler->MatchFunction(values, candidate.Parameters, candidate.Variadic, true,
                        &candidate.DefaultArguments); !matched.empty())
                    viable.emplace_back(std::move(matched), candidate);
            }
            if (viable.empty()) continue;
            std::vector<LLVMBackend::FunctionSymbol> tied;
            auto best = compiler->ComputeOverloadFunction(viable, &tied).second;
            if (tied.empty() && !best.Parameters.empty()) picked = std::move(best);
        }
        if (!picked) return;
        for (const auto& join : resolved)
        {
            auto& joined = arguments[join.index];
            const auto* parameter = OwnerJoinTarget(*picked, joined, join.index);
            if (parameter == nullptr) continue;
            const std::string pointee = MangledGenericArgument(*compiler, joined.TypeAndValue.TypeName);
            if (parameter->IsMove || IsUniqueOwnerType(compiler, *parameter))
            {
                joined.IsRvalue = true;   // the join gives its owner up, as a call result does
                if (!IsUniqueOwnerType(compiler, *parameter)
                    || !compiler->IsCoreUniqueToImplementor(joined, *parameter))
                    continue;
                // An owned interface was picked: hand it that type, so the call resolves to the same overload.
                auto* boxed = compiler->BoxCoreUniqueImplementor(joined, *parameter);
                if (boxed == nullptr) return;
                joined.Primary = boxed;
                joined.BaseType = boxed->getType();
                joined.TypeAndValue.TypeName = compiler->ResolveTypeAlias(parameter->TypeName);
                joined.InferSourceTypeName = joined.TypeAndValue.TypeName;
            }
            else if (parameter->IsInterface && !parameter->IsInterfacePointer && !parameter->Pointer
                && !compiler->IsInterfaceType(pointee))
            {
                // The parameter borrows: it takes the interface value of the owner the temporaries hold.
                auto* phi = llvm::dyn_cast<llvm::PHINode>(joined.Primary);
                if (phi == nullptr || !std::ranges::any_of(phi->incoming_values(), [&](const auto& arm) {
                        return compiler->FindArmOwnedSlot(arm) != nullptr; }))
                    HoldJoinedOwner(joined.Primary);
                LLVMBackend::NamedVariable borrowed;
                borrowed.Primary = BorrowOwnerAsInterface(joins.front().expression, joined.Primary, parameter->TypeName);
                if (borrowed.Primary == nullptr) return;
                borrowed.BaseType = borrowed.Primary->getType();
                borrowed.TypeAndValue.VariableName = joined.TypeAndValue.VariableName;
                borrowed.TypeAndValue.TypeName = parameter->TypeName;
                borrowed.TypeAndValue.IsInterface = true;
                borrowed.TernaryTempAlreadyRegistered = joined.TernaryTempAlreadyRegistered;
                borrowed.ConditionalMoveSources = joined.ConditionalMoveSources;
                joined = std::move(borrowed);
            }
        }
}

// The arms of an overloaded call's argument hold objects of two classes, and one owned interface fits both.
bool MainListener::ArmsShareOwnedInterface(CFlatParser::ConditionalExpressionContext* join,
                                           llvm::Value* trueValue, llvm::Value* falseValue)
{
        if (ownerJoinInterface_.empty() || trueValue == nullptr || falseValue == nullptr) return false;
        for (antlr4::tree::ParseTree* node = join; node != ownerJoinArgument_; node = node->parent)
            if (node == nullptr || RuleAs<CFlatParser::ArgumentExpressionListContext>(node) != nullptr) return false;
        const auto classOf = [&](llvm::Value* value) -> std::string {
            if (const auto* fresh = compilerLLVM->FindOwnedNewTemp(value)) return fresh->TypeName;
            auto* type = llvm::dyn_cast<llvm::StructType>(value->getType());
            return type != nullptr && type->hasName() && compilerLLVM->IsCoreUniqueType(type->getName().str())
                ? MangledGenericArgument(*compilerLLVM, type->getName().str()) : std::string();
        };
        const std::string left = classOf(trueValue), right = classOf(falseValue);
        const std::string target = MangledGenericArgument(*compilerLLVM, ownerJoinInterface_);
        const auto fits = [&](const std::string& name) {
            return name == target || (!compilerLLVM->IsInterfaceType(name) && NewFitsUniquePointee(name, target));
        };
        return !left.empty() && !right.empty() && left != right && fits(left) && fits(right);
}

// The parameter of `candidate` that the argument at `index` goes to: by its spelled name, else by position.
const LLVMBackend::TypeAndValue* MainListener::OwnerJoinTarget(const LLVMBackend::FunctionSymbol& candidate,
        const LLVMBackend::NamedVariable& argument, size_t index)
{
        const std::string& name = argument.TypeAndValue.VariableName;
        for (const auto& parameter : candidate.Parameters)
            if (!name.empty() && parameter.VariableName == name) return &parameter;
        return name.empty() && index < candidate.Parameters.size() ? &candidate.Parameters[index] : nullptr;
}

// The interface value an owner's object has; the owner keeps the object.
llvm::Value* MainListener::BorrowOwnerAsInterface(antlr4::ParserRuleContext* ctx, llvm::Value* owner,
                                                  const std::string& target)
{
        auto* compiler = compilerLLVM;
        const std::string pointee = MangledGenericArgument(*compiler,
            llvm::cast<llvm::StructType>(owner->getType())->getName().str());
        llvm::Value* object = compiler->CreateExtractValue(owner, 0);
        if (llvm::isa<llvm::Constant>(owner)) return llvm::Constant::getNullValue(compiler->GetFatPtrType());
        if (compiler->IsInterfaceType(pointee))
            object = compiler->ReboxInterfaceIfNeeded(object, pointee, target);
        else
        {
            compiler->RegisterValueElementTypeName(object, pointee);
            std::string failure;
            object = BoxTernaryThinArmToInterface(object, target, failure);
            if (object == nullptr)
                LogErrorContext(ctx, std::format("cannot convert '?:' arm to interface '{}': {}", target, failure));
        }
        compiler->RegisterFatInterfaceValueTypeName(object, target);
        return object;
}

bool MainListener::UnifyTernaryArmTypes(CFlatParser::ConditionalExpressionContext* ctx,
                              llvm::Value*& trueValue, llvm::Value*& falseValue,
                              LLVMBackend::TypedValue& trueShape,
                              LLVMBackend::TypedValue& falseShape,
                              llvm::Value*& trueStorage, llvm::Value*& falseStorage,
                              const std::function<void()>& atTrue,
                              const std::function<void()>& atFalse,
                              size_t trueOccurrence, size_t falseOccurrence,
                              bool trueIsUnsigned, bool falseIsUnsigned,
                              const std::string& interfaceDestination, bool destinationPointer,
                              const LLVMBackend::TypeAndValue* storeDestination,
                              llvm::BasicBlock* armTempHoist) {
        auto* compiler = Compiler(ctx);
        if (!trueValue || !falseValue) return true;

        // No implicit non-char pointer -> string: coercing such an arm through operator string(char*)
        // reads the object as characters. Refused beside a string value, and for a string store.
        {
            const auto trueArmType = InferTernaryArmType(trueShape);
            const auto falseArmType = InferTernaryArmType(falseShape);
            const auto isString = [&](const LLVMBackend::TypeAndValue& t, bool pointer) {
                return t.Pointer == pointer && compiler->ResolveTypeAlias(t.TypeName) == "string";
            };
            // A `string[N]` arm carries its element type too, but its value is an address: it decays.
            const auto isStringValue = [&](const LLVMBackend::TypeAndValue& t, const llvm::Value* value) {
                return isString(t, false) && !value->getType()->isPointerTy();
            };
            LLVMBackend::TypeAndValue stringType;
            stringType.TypeName = "string";
            // `string*` as before, or any other pointee that is not text.
            const auto isNonText = [&](const LLVMBackend::TypeAndValue& t) {
                return isString(t, true) || (compiler->IsNonCharPointerIntoString(t, stringType)
                    && !(t.ValuePointerDepth() == 1 && compiler->IsTextElementName(t.TypeName)));
            };
            const bool truePointer = isNonText(trueArmType);
            const bool falsePointer = isNonText(falseArmType);
            if ((truePointer && isStringValue(falseArmType, falseValue))
                || (isStringValue(trueArmType, trueValue) && falsePointer))
            {
                LogErrorContext(ctx, std::format(
                    "ternary branches have incompatible types '{}' and '{}'",
                    truePointer ? "pointer" : "string", falsePointer ? "pointer" : "string"));
                return false;
            }
            // Among overloads the destination is only the first candidate: resolution decides there.
            const bool trueNull = llvm::isa<llvm::ConstantPointerNull>(trueValue);
            const bool falseNull = llvm::isa<llvm::ConstantPointerNull>(falseValue);
            if ((truePointer || falsePointer) && (truePointer || trueNull) && (falsePointer || falseNull)
                && storeDestination != nullptr && isString(*storeDestination, false)
                && !(inCallArgument_ && !callArgDestinationUnique_))
            {
                LogErrorContext(ctx, compiler->NonCharPointerIntoStringText(truePointer ? trueArmType : falseArmType));
                return false;
            }
        }

        // Two views have their own element-join rule; a single view arm decays like a pointer.
        if (!(trueShape.isArrayView && falseShape.isArrayView))
        {
            auto trueType = InferTernaryArmType(trueShape);
            auto falseType = InferTernaryArmType(falseShape);
            if (falseShape.isArrayView && !trueShape.isArrayView)
                std::swap(trueType, falseType);
            if (!UnrelatedPointerJoinTypes(compiler, trueType, falseType))
                compiler->RejectImplicitIntegerPointeePointerConversion(
                    trueType, falseType);
            // A pointer arm the ledger cannot type (a field address) keeps the pointee its shape names.
            auto shapePointee = [](const LLVMBackend::TypedValue& shape, llvm::Value* value,
                                   LLVMBackend::TypeAndValue inferred) {
                if (inferred.Pointer || value == nullptr
                    || !value->getType()->isPointerTy()
                    || shape.pointerDepth < 1 || shape.sourceTypeName.empty())
                    return inferred;
                inferred.Pointer = true;
                inferred.TypeName = shape.sourceTypeName;
                inferred.PointerDepth = shape.pointerDepth;
                inferred.ElemPointer = shape.elemPointer;
                return inferred;
            };
            // A string literal arm is a `char*` (clang's const char*) for the pointee check, so
            // `P* ?: "abc"` is refused like `P* ?: char*`; a literal into char* still joins.
            // A null/default other arm carries no pointee: the literal-store gate names that case.
            auto literalAsChar = [&](llvm::Value* value, LLVMBackend::TypeAndValue named,
                                     llvm::Value* other) {
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
                if (named.Pointer || constant == nullptr || !compiler->IsStringLiteralConstant(constant)
                    || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(other))
                    return named;
                named.Pointer = true;
                named.TypeName = "char";
                named.PointerDepth = 1;
                return named;
            };
            const auto trueNamed = literalAsChar(trueValue,
                shapePointee(trueShape, trueValue, InferTernaryArmType(trueShape)), falseValue);
            const auto falseNamed = literalAsChar(falseValue,
                shapePointee(falseShape, falseValue, InferTernaryArmType(falseShape)), trueValue);
            const bool trueNullArm = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(trueValue)
                || (trueShape.hasSourceType && trueShape.sourceType.get().IsCxxNullptrT);
            const bool falseNullArm = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(falseValue)
                || (falseShape.hasSourceType && falseShape.sourceType.get().IsCxxNullptrT);
            const bool voidDataDestination = IsVoidDataPointerJoinDestination(compiler, storeDestination);
            const bool carriesCode = ConditionalArmCarriesCodeValue(compiler, trueNamed,
                    trueValue, trueOccurrence)
                || ConditionalArmCarriesCodeValue(compiler, falseNamed, falseValue, falseOccurrence);
            const bool explicitCast = carriesCode && IsJoinOperandOfExplicitCast(ctx);
            const bool functionAndDataJoin = explicitCast && IsFunctionAndDataPointerJoin(
                trueNamed, trueValue, trueOccurrence, falseNamed, falseValue, falseOccurrence, compiler);
            const bool thinFunctionAndDataJoin = explicitCast && IsThinFunctionAndDataPointerJoin(
                trueNamed, trueValue, trueOccurrence, falseNamed, falseValue, falseOccurrence, compiler);
            if ((voidDataDestination && carriesCode) || thinFunctionAndDataJoin)
            {
                if (functionAndDataJoin && voidDataDestination)
                {
                    LogErrorContext(ctx, std::format(
                        "the '{}' arms join a data pointer and a function pointer; cast the function-pointer arm to 'void*'",
                        "?:"));
                }
                if (thinFunctionAndDataJoin)
                {
                    LogErrorContext(ctx, FunctionAndDataPointerJoinDiagnostic("?:",
                        trueNamed, trueValue, trueOccurrence, falseNamed, falseValue,
                        falseOccurrence, compiler));
                }
                if (!explicitCast || !IsFunctionPointerOrNullJoin(
                        trueNamed, trueValue, falseNamed, falseValue, trueNullArm, falseNullArm))
                    LogErrorContext(ctx, compiler->DescribeCodeValueIntoData(
                        CodeValueDestSpelling(*storeDestination), "initialize",
                        CodeValueCastAdvice(*storeDestination)));
            }
            const bool constVoidContextJoin = ConstVoidPointerJoinNeedsContext(
                    compiler, trueNamed, falseNamed, trueShape, falseShape)
                && (inCallArgument_ || IsNestedConditionalJoinArm(ctx));
            const bool joinRejected = !VoidPointerJoinIntoVoidDestination(compiler, trueNamed,
                    falseNamed, storeDestination, inCallArgument_ && !callArgDestinationUnique_)
                && !constVoidContextJoin
                && TernaryPointerJoinIsRejected(compiler, trueNamed, falseNamed,
                    trueNamed.IsSimd, falseNamed.IsSimd,
                    trueShape.isArrayView, falseShape.isArrayView,
                    trueNullArm, falseNullArm, interfaceDestination, destinationPointer);
            // Agreeing arms still have to fit a pointer destination: the joined value carries no
            // struct pointee, so the store check after the join cannot see `NY*` arms into `NS*`.
            if (!joinRejected && destinationPointer && storeDestination != nullptr
                && !DeclExpectedTypeScope::explicitCast)
            {
                // A string literal arm is left to the literal-store gate, which names that case.
                auto isLiteral = [&](llvm::Value* value) {
                    auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
                    return constant != nullptr && compiler->IsStringLiteralConstant(constant);
                };
                const std::pair<const LLVMBackend::TypeAndValue*, llvm::Value*> arms[] = {
                    { &trueNamed, trueValue }, { &falseNamed, falseValue } };
                for (const auto& [named, value] : arms)
                {
                    if (!isLiteral(value)
                        && compiler->IsImplicitUnrelatedStructPointeeConversion(
                            *named, *storeDestination, false, /*ownerTypes*/ true))
                    {
                        LogErrorContext(ctx, compiler->ImplicitIntegerPointeeConversionText(
                            *named, *storeDestination));
                        break;
                    }
                    // PTRSTORE: a 2-D array arm decays to a row pointer, never to an element pointer.
                    if (!isLiteral(value)
                        && RejectMultiDimArrayElementPointer(ctx, *named, *storeDestination,
                            named->VariableName))
                        break;
                    // A `T**` join reaches the store as a bare pointer, so a cross-class C++ arm
                    // (`B** = c ? d1 : d2`) is refused per arm; depth 1 converts per arm below.
                    if (LLVMBackend::ArrayDecayedPointer(*named).ValuePointerDepth() >= 2
                        && compiler->RejectCxxClassPointerStore(
                            *storeDestination, *named, "conditional expression"))
                        break;
                }
            }
            if (joinRejected)
            {
                LogErrorContext(ctx, UnrelatedPointerJoinDiagnostic(
                    compiler, trueNamed, falseNamed, "?:"));
            }
            // A nested join arm deferred its shared-interface classes (it had no destination); a
            // concrete pointer destination here takes it as a raw pointer, so refuse it now.
            else if (destinationPointer && interfaceDestination.empty()
                     && (llvm::isa_and_nonnull<llvm::PHINode>(trueValue)
                         || llvm::isa_and_nonnull<llvm::PHINode>(falseValue)
                         || llvm::isa_and_nonnull<llvm::SelectInst>(trueValue)
                         || llvm::isa_and_nonnull<llvm::SelectInst>(falseValue)
                         || compiler->FindNullCoalesceJoin(trueValue) != nullptr
                         || compiler->FindNullCoalesceJoin(falseValue) != nullptr))
            {
                std::vector<std::string> leafClasses;
                auto collect = [&](llvm::Value* value, const LLVMBackend::TypeAndValue& named) {
                    if (llvm::isa<llvm::PHINode>(value)
                        || llvm::isa<llvm::SelectInst>(value)
                        || compiler->FindNullCoalesceJoin(value) != nullptr)
                        return CollectJoinArmClasses(value, leafClasses);
                    if (llvm::isa<llvm::ConstantPointerNull>(value)) return true;
                    std::string name = compiler->ResolveTypeAlias(named.TypeName);
                    if (!named.Pointer || named.PointerDepth > 1 || named.ElemPointer
                        || !compiler->IsDataStructure(name))
                        return false;
                    leafClasses.push_back(name);
                    return true;
                };
                if (collect(trueValue, trueNamed) && collect(falseValue, falseNamed))
                {
                    std::vector<std::string> distinct;
                    for (const auto& cls : leafClasses)
                        if (std::find(distinct.begin(), distinct.end(), cls) == distinct.end())
                            distinct.push_back(cls);
                    if (distinct.size() >= 2 && ClassesShareInterface(distinct[0], distinct[1]))
                    {
                        auto spell = [&](const std::string& cls) {
                            return SpellDiagnosticType(*compiler, LLVMBackend::TypeAndValue{
                                .TypeName = cls, .Pointer = true, .PointerDepth = 1 });
                        };
                        LogErrorContext(ctx, std::format("cannot join '{}' and '{}' in a '?:': the "
                            "pointee types differ; use an explicit cast on one arm",
                            spell(distinct[0]), spell(distinct[1])));
                    }
                }
            }
        }

        // C integer promotion: mixed-sign sub-int arms both become a signed i32 before the join,
        // so `cond ? (u8)255 : (i8)-1` joins as -1, not 255. Runs before the same-type early-out
        // because u8 and i8 arms share one LLVM i8 type.
        if (trueValue->getType()->isIntegerTy() && falseValue->getType()->isIntegerTy()
            && trueIsUnsigned != falseIsUnsigned)
        {
            unsigned tb = trueValue->getType()->getIntegerBitWidth();
            unsigned fb = falseValue->getType()->getIntegerBitWidth();
            if ((tb == 8 || tb == 16) && (fb == 8 || fb == 16))
            {
                atTrue();  trueValue  = compiler->PromoteToInt(trueValue,  trueIsUnsigned);
                atFalse(); falseValue = compiler->PromoteToInt(falseValue, falseIsUnsigned);
                trueIsUnsigned = falseIsUnsigned = false;
            }
        }
        const bool trueNullptr = (trueShape.hasSourceType
                && trueShape.sourceType.get().IsCxxNullptrT)
            || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(trueValue);
        const bool falseNullptr = (falseShape.hasSourceType
                && falseShape.sourceType.get().IsCxxNullptrT)
            || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(falseValue);
        if (inCxxCallArgument_ && trueNullptr && falseValue->getType()->isPointerTy())
            trueValue = llvm::ConstantPointerNull::get(
                llvm::cast<llvm::PointerType>(falseValue->getType()));
        else if (inCxxCallArgument_ && falseNullptr && trueValue->getType()->isPointerTy())
            falseValue = llvm::ConstantPointerNull::get(
                llvm::cast<llvm::PointerType>(trueValue->getType()));

        // C++ lvalue conditionals between a derived object and its base stay aliases. Validate the
        // unique base conversion with clang, then join the values and addresses as the base type.
        if (ctx->Question() != nullptr && trueValue->getType()->isStructTy()
            && falseValue->getType()->isStructTy() && trueStorage != nullptr
            && falseStorage != nullptr && !trueShape.isRvalue && !falseShape.isRvalue
            && !trueShape.isExplicitMove && !falseShape.isExplicitMove)
        {
            auto objectType = [&](const LLVMBackend::TypedValue& shape, llvm::Value* value) {
                LLVMBackend::TypeAndValue type = shape.hasSourceType
                    ? shape.sourceType.get() : InferTernaryArmType(shape);
                if (type.TypeName.empty()) type.TypeName = shape.sourceTypeName;
                auto* record = llvm::dyn_cast<llvm::StructType>(value->getType());
                if (type.TypeName.empty() && record != nullptr && record->hasName())
                    type.TypeName = record->getName().str();
                const bool cxxReference = type.IsCxxRef()
                    || (type.Pointer && (type.IsAlias || type.IsRvalueRef)
                        && !type.IsCxxRefToPointer);
                if (type.Pointer && !cxxReference) return LLVMBackend::TypeAndValue{};
                const bool isConst = CxxTernaryArmConst(type);
                type.Pointer = false;
                type.PointerDepth = 0;
                type.ElemPointer = false;
                type.IsAlias = false;
                type.IsRvalueRef = false;
                type.IsCxxRefToPointer = false;
                type.CxxRefLevel = -1;
                type.IsCxxConstValueReturn = false;
                type.ConstMask = isConst ? 1u : 0u;
                return type;
            };
            auto trueClassType = objectType(trueShape, trueValue);
            auto falseClassType = objectType(falseShape, falseValue);
            const std::string trueClass = compiler->ResolveTypeAlias(trueClassType.TypeName);
            const std::string falseClass = compiler->ResolveTypeAlias(falseClassType.TypeName);
            if (!trueClass.empty() && !falseClass.empty() && trueClass != falseClass
                && compiler->IsCxxRecord(trueClass) && compiler->IsCxxRecord(falseClass))
            {
                const size_t trueToFalse = compiler->CxxBaseSubobjectCount(trueClass, falseClass);
                const size_t falseToTrue = compiler->CxxBaseSubobjectCount(falseClass, trueClass);
                const bool trueIsDerived = trueToFalse == 1 && falseToTrue == 0;
                const bool falseIsDerived = falseToTrue == 1 && trueToFalse == 0;
                if (trueIsDerived || falseIsDerived)
                {
                    trueClassType.TypeName = trueClass;
                    falseClassType.TypeName = falseClass;
                    const auto verdict = compiler->ClassifyCxxTernary(trueClassType,
                        LLVMBackend::CxxArmCategory::Lvalue, falseClassType,
                        LLVMBackend::CxxArmCategory::Lvalue);
                    using CxxKind = LLVMBackend::CxxTernaryVerdict::Kind;
                    const std::string& baseClass = trueIsDerived ? falseClass : trueClass;
                    if (verdict.kind == CxxKind::LvalueRef
                        && (verdict.resultIsTrue ? trueClass : falseClass) == baseClass)
                    {
                        auto lowerDerivedArm = [&](bool isTrue) {
                            auto& shape = isTrue ? trueShape : falseShape;
                            llvm::Value*& value = isTrue ? trueValue : falseValue;
                            llvm::Value*& storage = isTrue ? trueStorage : falseStorage;
                            const auto& sourceType = isTrue ? trueClassType : falseClassType;
                            const std::string& derivedClass = isTrue ? trueClass : falseClass;
                            (isTrue ? atTrue : atFalse)();
                            LLVMBackend::NamedVariable source;
                            if (const auto* named = compiler->FindVariableByStorage(storage))
                                source = *named;
                            source.Primary = value;
                            source.Storage = storage;
                            source.BaseType = value->getType();
                            source.TypeAndValue = sourceType;
                            source.TypeAndValue.TypeName = derivedClass;
                            source.TypeAndValue.IsAlias = source.TypeAndValue.IsAlias || shape.isAlias;
                            source.IsAliasBorrow = shape.isAlias;
                            source.IsRvalue = false;
                            llvm::Value* adjusted = storage;
                            if (!compiler->LowerCxxReferenceToBase(
                                    derivedClass, baseClass, source, adjusted))
                                return false;
                            storage = adjusted;
                            shape.storage = adjusted;
                            shape.receiverStorage = adjusted;
                            value = compiler->CreateLoad(compiler->GetType(
                                LLVMBackend::TypeAndValue{ .TypeName = baseClass }), adjusted);
                            shape.value = value;
                            return true;
                        };
                        if (!(trueIsDerived ? lowerDerivedArm(true) : lowerDerivedArm(false)))
                            return false;

                        LLVMBackend::TypeAndValue resultType = trueIsDerived
                            ? falseClassType : trueClassType;
                        resultType.TypeName = baseClass;
                        resultType.ConstMask = (CxxTernaryArmConst(trueClassType)
                            || CxxTernaryArmConst(falseClassType)) ? 1u : 0u;
                        auto adoptBaseType = [&](LLVMBackend::TypedValue& shape,
                                                 llvm::Value* value, llvm::Value* storage) {
                            shape.value = value;
                            shape.storage = storage;
                            shape.receiverStorage = storage;
                            shape.sourceType = resultType;
                            shape.sourceTypeName = baseClass;
                            shape.hasSourceType = true;
                            shape.isRvalue = false;
                            shape.cxxObjectCv |= CxxTernaryArmConst(resultType) ? 1 : 0;
                        };
                        adoptBaseType(trueShape, trueValue, trueStorage);
                        adoptBaseType(falseShape, falseValue, falseStorage);
                    }
                }
            }
        }

        // A C++ scoped enum converts to no other type, so it joins only with the same enum ([expr.cond]).
        {
            const bool trueScopedArm = trueShape.hasSourceType && trueShape.sourceType.get().IsScopedEnum;
            const bool falseScopedArm = falseShape.hasSourceType && falseShape.sourceType.get().IsScopedEnum;
            const bool sameScopedEnum = trueScopedArm && falseScopedArm
                && trueShape.sourceType.get().TypeName == falseShape.sourceType.get().TypeName;
            if ((trueScopedArm || falseScopedArm) && !sameScopedEnum
                && (trueValue->getType()->isIntegerTy() || trueValue->getType()->isFloatingPointTy())
                && (falseValue->getType()->isIntegerTy() || falseValue->getType()->isFloatingPointTy()))
            {
                auto armSpelling = [&](const LLVMBackend::TypedValue& shape) {
                    const bool named = shape.hasSourceType && !shape.sourceType.get().TypeName.empty();
                    return SpellType(*compiler, named ? shape.sourceType.get()
                        : LLVMBackend::TypeAndValue{ .TypeName = "int" });
                };
                LogErrorContext(ctx, std::format(
                    "conditional expression has no common type for '{}' and '{}': a scoped enum converts to no other type",
                    armSpelling(trueShape), armSpelling(falseShape)));
            }
        }

        if (trueValue->getType() == falseValue->getType())
            return true;

        auto* ft = falseValue->getType();
        auto* tt = trueValue->getType();
        if (ctx->Question() != nullptr)
        {
            auto isCxxClassValue = [&](const LLVMBackend::TypedValue& shape, llvm::Value* value,
                                       LLVMBackend::TypeAndValue& type) {
                if (value == nullptr || !value->getType()->isStructTy()) return false;
                type = shape.hasSourceType ? shape.sourceType.get() : InferTernaryArmType(shape);
                auto* record = llvm::cast<llvm::StructType>(value->getType());
                if (type.TypeName.empty() && record->hasName()) type.TypeName = record->getName().str();
                return compiler->IsCxxRecord(type.TypeName);
            };
            auto scalarJoinType = [&](const LLVMBackend::TypedValue& shape, llvm::Value* value,
                                      antlr4::tree::ParseTree* arm,
                                      LLVMBackend::TypeAndValue& type) {
                if (value == nullptr) return false;
                const std::string identity = !shape.cxxArithIdentity.empty()
                    ? shape.cxxArithIdentity.get()
                    : shape.hasSourceType ? shape.sourceType.get().TypeName : std::string();
                if (value->getType()->isFloatingPointTy())
                {
                    const bool single = value->getType()->isFloatTy();
                    const std::string expected = single ? "float" : "double";
                    if (!identity.empty() && identity != expected) return false;
                    type.TypeName = expected;
                    return true;
                }
                if (!value->getType()->isIntegerTy()) return false;
                if (shape.hasSourceType && shape.sourceType.get().IsScopedEnum)
                {
                    LLVMBackend::TypeAndValue scopedEnum = shape.sourceType;
                    if (compiler->GetType(scopedEnum) != value->getType()) return false;
                    type = std::move(scopedEnum);
                    return true;
                }
                // C integer promotion: an untyped integer narrower than int joins as int.
                // The LLVM width alone never names an i8, i16 or i32 (untyped literals reach here narrowed).
                const unsigned width = value->getType()->getIntegerBitWidth();
                const bool untyped = identity.empty();
                if (width == 32 && (untyped || identity == "int" || identity == "i32"))
                {
                    type.TypeName = "int";
                    return true;
                }
                auto isIntegerLiteralArm = [](antlr4::tree::ParseTree* node) {
                    auto* postfix = SolePostfixExpressionShape(node);
                    if (postfix == nullptr || postfix->children.size() != 1) return false;
                    auto* primary = postfix->primaryExpression();
                    return primary != nullptr && primary->Constant() != nullptr;
                };
                if (width >= 8 && width < 32
                    && (untyped || (width == 8 && identity == "i8" && isIntegerLiteralArm(arm))))
                {
                    type.TypeName = "int";
                    return true;
                }
                // An unscoped enum arm joins as its backing integer (clang promotes the enumerator).
                const std::string enumName = identity.empty() ? std::string() : compiler->ResolveEnumTypeName(identity);
                if (!enumName.empty() && !(shape.hasSourceType && shape.sourceType.get().IsScopedEnum))
                {
                    LLVMBackend::TypeAndValue backing{ .TypeName = compiler->GetEnumBackingType(enumName) };
                    // The promoted type (clang's [conv.prom] target) wins when the arm already has its width.
                    const std::string promoted = compiler->CxxEnumPromotedTypeName(enumName);
                    if (!promoted.empty() && compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = promoted })
                            == value->getType())
                        backing.TypeName = promoted;
                    if (backing.TypeName.empty() || compiler->GetType(backing) != value->getType()) return false;
                    type = std::move(backing);
                    return true;
                }
                // Other integral arms: the identity must name exactly the generated type.
                const std::string name = identity.empty()
                    ? InferTernaryArmType(value).TypeName : identity;
                if (name.empty()
                    || !LLVMBackend::IsPrimitiveTypeName(compiler->ResolveTypeAlias(name)))
                    return false;
                LLVMBackend::TypeAndValue candidate{ .TypeName = name };
                if (compiler->GetType(candidate) != value->getType()) return false;
                type = std::move(candidate);
                return true;
            };
            LLVMBackend::TypeAndValue trueClassType, falseClassType, trueScalarType, falseScalarType;
            const bool trueClassArm = isCxxClassValue(trueShape, trueValue, trueClassType);
            const bool falseClassArm = isCxxClassValue(falseShape, falseValue, falseClassType);
            const bool trueScalarArm = scalarJoinType(trueShape, trueValue, ctx->expression(), trueScalarType);
            const bool falseScalarArm = scalarJoinType(falseShape, falseValue, ctx->conditionalExpression(), falseScalarType);
            auto hasImplicitScalarConversion = [&](const LLVMBackend::TypeAndValue& sourceType) {
                compiler->EnsureCxxConversionOperatorsProjected(sourceType.TypeName);
                const auto* info = compiler->GetCxxClassInfo(sourceType.TypeName);
                if (info == nullptr) return false;
                return std::any_of(info->directMethods.begin(), info->directMethods.end(),
                    [&](const auto& method) {
                        const auto& result = method.ret;
                        // directMethods map a `T&` return as a bare pointer (no reference marks);
                        // the clang spelling is the only place that says it is a reference.
                        CxxReferenceKind returnRef = CxxReferenceKind::None;
                        CxxSpellingWithoutRef(method.raw.retType, &returnRef);
                        const bool scalarResult = !result.Pointer || result.IsCxxRef()
                            || result.IsAlias || result.IsRvalueRef
                            || returnRef == CxxReferenceKind::Lvalue;
                        return method.spellable && method.raw.isConversion
                            && !method.raw.isExplicit && !method.raw.isDeleted
                            && method.raw.bindRefusal.empty() && scalarResult
                            && LLVMBackend::IsPrimitiveTypeName(
                                compiler->ResolveTypeAlias(result.TypeName));
                    });
            };
            // [expr.cond]/4: a scalar arm that converts to the class through a non-explicit
            // one-argument constructor makes the class/scalar pair ambiguous in both directions.
            auto convertsFromScalar = [&](const LLVMBackend::TypeAndValue& classType) {
                const auto* info = compiler->GetCxxClassInfoWithConstructors(classType.TypeName);
                if (info == nullptr) return false;
                return std::any_of(info->constructors.begin(), info->constructors.end(),
                    [&](const auto& ctor) {
                        if (ctor.isExplicit || ctor.isDeleted || ctor.isCopyCtor || ctor.isMoveCtor
                            || ctor.params.size() < 2)
                            return false;
                        for (size_t n = 2; n < ctor.params.size(); ++n)
                            if (n >= ctor.defaultArgs.size() || ctor.defaultArgs[n].kind.empty())
                                return false;
                        const auto& param = ctor.params[1];
                        return (!param.Pointer
                                || (param.IsCxxRef() && (param.CxxConstRef() || param.IsRvalueRef)))
                            && !param.IsCxxRefToPointer
                            && LLVMBackend::IsPrimitiveTypeName(compiler->ResolveTypeAlias(param.TypeName));
                    });
            };
            auto applyScalarConversion = [&](LLVMBackend::NamedVariable& source,
                                             const LLVMBackend::TypeAndValue& dest) {
                auto converted = source;
                if (compiler->ApplyCxxConversionOperator(converted, dest,
                        /*allowExplicit*/ false))
                {
                    source = std::move(converted);
                    return true;
                }
                const auto* info = compiler->GetCxxClassInfo(source.TypeAndValue.TypeName);
                if (info == nullptr) return false;
                for (const auto& method : info->directMethods)
                {
                    if (!method.spellable || !method.raw.isConversion || method.raw.isExplicit
                        || method.raw.isDeleted || !method.raw.bindRefusal.empty()
                        || !LLVMBackend::IsPrimitiveTypeName(
                            compiler->ResolveTypeAlias(method.ret.TypeName)))
                        continue;
                    LLVMBackend::TypeAndValue intermediate;
                    intermediate.TypeName = method.ret.TypeName;
                    if (compiler->ResolveTypeAlias(intermediate.TypeName)
                        == compiler->ResolveTypeAlias(dest.TypeName))
                        continue;
                    converted = source;
                    if (!compiler->ApplyCxxConversionOperator(converted, intermediate,
                            /*allowExplicit*/ false))
                        continue;
                    llvm::Type* targetType = compiler->GetType(
                        const_cast<LLVMBackend::TypeAndValue&>(dest));
                    if (targetType == nullptr) return false;
                    // The intermediate's own signedness decides the extension (unsigned zero-extends).
                    if (converted.Primary->getType() != targetType)
                        converted.Primary = compiler->CreateCast(converted.Primary, targetType,
                            intermediate.IsUnsignedInteger() == -1, dest.IsUnsignedInteger() != -1);
                    converted.Storage = nullptr;
                    converted.TypeAndValue = dest;
                    converted.TypeAndValue.VariableName.clear();
                    converted.IsRvalue = true;
                    converted.IsExplicitMove = false;
                    converted.IsCxxPrvalueTemp = false;
                    source = std::move(converted);
                    return true;
                }
                return false;
            };
            auto coerceScalarArm = [&](llvm::Value*& value, LLVMBackend::TypedValue& shape,
                                       bool isUnsigned, llvm::Type* targetType,
                                       const std::function<void()>& selectArm) {
                if (value == nullptr || targetType == nullptr || value->getType() == targetType)
                    return;
                selectArm();
                if (value->getType()->isIntegerTy() && targetType->isIntegerTy())
                    value = compiler->Upconvert(value, targetType, isUnsigned);
                else
                    value = compiler->CreateCast(value, targetType, true, isUnsigned);
                shape.value = value;
            };
            auto joinClassWithScopedEnum = [&](bool classIsTrue) {
                auto& classShape = classIsTrue ? trueShape : falseShape;
                auto& enumShape = classIsTrue ? falseShape : trueShape;
                llvm::Value*& classValue = classIsTrue ? trueValue : falseValue;
                llvm::Value*& enumValue = classIsTrue ? falseValue : trueValue;
                llvm::Value*& classStorage = classIsTrue ? trueStorage : falseStorage;
                llvm::Value*& enumStorage = classIsTrue ? falseStorage : trueStorage;
                const auto& classType = classIsTrue ? trueClassType : falseClassType;
                const auto& enumType = classIsTrue ? falseScalarType : trueScalarType;

                LLVMBackend::NamedVariable enumSource;
                enumSource.Primary = enumValue;
                enumSource.BaseType = enumValue->getType();
                enumSource.TypeAndValue = enumShape.hasSourceType ? enumShape.sourceType.get() : enumType;
                enumSource.Storage = enumShape.storage != nullptr ? enumShape.storage : enumStorage;
                enumSource.IsRvalue = enumShape.isRvalue;
                enumSource.IsExplicitMove = enumShape.isExplicitMove;
                enumSource.IsCxxPrvalueConditional = enumShape.isCxxPrvalueConditional;

                LLVMBackend::NamedVariable classSource;
                classSource.Primary = classValue;
                classSource.BaseType = classValue->getType();
                classSource.TypeAndValue = classType;
                classSource.Storage = classShape.storage != nullptr
                    ? classShape.storage : classStorage;
                classSource.IsRvalue = classShape.isRvalue;
                classSource.IsExplicitMove = classShape.isExplicitMove;
                if (classSource.Storage == nullptr && !classSource.IsRvalue
                    && !classSource.IsExplicitMove)
                    classSource.Storage = compiler->StorageOfLoadedCxxObject(classSource.Primary);
                classSource.IsCxxPrvalueTemp = classShape.isRvalue
                    && !classShape.isExplicitMove && classSource.Storage == nullptr;
                classSource.IsCxxPrvalueConditional = classShape.isCxxPrvalueConditional;

                const std::string conversion = compiler->CxxConversionOperatorTo(
                    classType.TypeName, enumType, /*allowExplicit*/ false, nullptr,
                    nullptr, nullptr, &classSource);
                const bool classToEnum = !conversion.empty();
                const bool enumToClass = compiler->CanImplicitlyConstructCxxClass(
                    enumSource, classType, /*cxxByValueParam*/ true);
                if (classToEnum && enumToClass)
                    LogErrorContext(ctx, std::format(
                        "conditional expression is ambiguous; '{}' can be converted to '{}' and vice versa",
                        compiler->DisplayCxxClassName(classType.TypeName),
                        SpellType(*compiler, enumType)));

                if (classToEnum)
                {
                    (classIsTrue ? atTrue : atFalse)();
                    auto& classValueShape = classShape;
                    if (!applyScalarConversion(classSource, enumType)) return false;

                    classValue = classSource.Primary;
                    classValueShape.value = classValue;
                    classValueShape.sourceType = enumType;
                    classValueShape.sourceTypeName = enumType.TypeName;
                    classValueShape.hasSourceType = true;
                    classValueShape.storage = nullptr;
                    classValueShape.receiverStorage = nullptr;
                    classValueShape.isAlias = false;
                    classValueShape.isRvalue = true;
                    classValueShape.isExplicitMove = false;
                    classValueShape.isCxxPrvalueConditional = false;
                    if (classIsTrue)
                        coerceScalarArm(enumValue, enumShape, falseIsUnsigned,
                                        classValue->getType(), atFalse);
                    else
                        coerceScalarArm(enumValue, enumShape, trueIsUnsigned,
                                        classValue->getType(), atTrue);
                    return true;
                }
                if (enumToClass)
                {
                    (classIsTrue ? atFalse : atTrue)();
                    std::string refusal;
                    // The converted temp outlives this arm only when the result is used: hoist it
                    // to the branch block (zeroed there), as a class arm's temps are.
                    const auto convertMark = compiler->MarkOwnedTemps();
                    if (compiler->ConvertThroughCxxConvertingCtor(
                            enumSource, classType.TypeName, nullptr, refusal)
                        != LLVMBackend::CxxConvertingCtorResult::Converted)
                        return false;
                    if (armTempHoist != nullptr)
                        compiler->FlushOwnedTempsSince(convertMark, nullptr, armTempHoist);

                    enumValue = enumSource.Primary;
                    enumStorage = enumSource.Storage;
                    enumShape.value = enumValue;
                    enumShape.storage = enumSource.Storage;
                    enumShape.receiverStorage = enumSource.Storage;
                    enumShape.sourceType = classType;
                    enumShape.sourceTypeName = classType.TypeName;
                    enumShape.hasSourceType = true;
                    enumShape.isAlias = false;
                    enumShape.isRvalue = true;
                    enumShape.isExplicitMove = false;
                    enumShape.isCxxPrvalueConditional = false;
                    enumShape.cxxObjectCv = CxxTernaryArmConst(classType) ? 1 : 0;
                    return true;
                }
                return false;
            };
            if (trueClassArm && falseScalarArm && !falseClassArm
                && falseScalarType.IsScopedEnum)
            {
                if (joinClassWithScopedEnum(true)) return true;
            }
            else if (falseClassArm && trueScalarArm && !trueClassArm
                && trueScalarType.IsScopedEnum)
            {
                if (joinClassWithScopedEnum(false)) return true;
            }
            else if (trueClassArm && falseScalarArm && !falseClassArm)
            {
                atTrue();
                LLVMBackend::NamedVariable source;
                source.Primary = trueValue;
                source.BaseType = trueValue->getType();
                source.TypeAndValue = trueClassType;
                source.Storage = trueShape.storage != nullptr ? trueShape.storage : trueStorage;
                source.IsRvalue = trueShape.isRvalue;
                source.IsExplicitMove = trueShape.isExplicitMove;
                if (source.Storage == nullptr && !source.IsRvalue && !source.IsExplicitMove)
                    source.Storage = compiler->StorageOfLoadedCxxObject(source.Primary);
                source.IsCxxPrvalueTemp = trueShape.isRvalue && !trueShape.isExplicitMove
                    && source.Storage == nullptr;
                source.IsCxxPrvalueConditional = trueShape.isCxxPrvalueConditional;
                if (hasImplicitScalarConversion(trueClassType) && convertsFromScalar(trueClassType))
                    LogErrorContext(ctx, std::format(
                        "conditional expression is ambiguous; '{}' can be converted to '{}' and vice versa",
                        compiler->DisplayCxxClassName(trueClassType.TypeName),
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = falseScalarType.TypeName })));
                const LLVMBackend::TypeAndValue trueClassTarget = ClassArmJoinTarget(
                    compiler, trueClassType, falseShape, falseScalarType);
                if (hasImplicitScalarConversion(trueClassType)
                    && applyScalarConversion(source, trueClassTarget))
                {
                    trueValue = source.Primary;
                    trueShape.value = trueValue;
                    trueShape.sourceType = trueClassTarget;
                    trueShape.sourceTypeName = trueClassTarget.TypeName;
                    trueShape.hasSourceType = true;
                    trueShape.storage = nullptr;
                    trueShape.receiverStorage = nullptr;
                    trueShape.isAlias = false;
                    trueShape.isRvalue = true;
                    trueShape.isExplicitMove = false;
                    trueShape.isCxxPrvalueConditional = false;
                    coerceScalarArm(falseValue, falseShape, falseIsUnsigned,
                        trueValue->getType(), atFalse);
                }
            }
            else if (falseClassArm && trueScalarArm && !trueClassArm)
            {
                atFalse();
                LLVMBackend::NamedVariable source;
                source.Primary = falseValue;
                source.BaseType = falseValue->getType();
                source.TypeAndValue = falseClassType;
                source.Storage = falseShape.storage != nullptr ? falseShape.storage : falseStorage;
                source.IsRvalue = falseShape.isRvalue;
                source.IsExplicitMove = falseShape.isExplicitMove;
                if (source.Storage == nullptr && !source.IsRvalue && !source.IsExplicitMove)
                    source.Storage = compiler->StorageOfLoadedCxxObject(source.Primary);
                source.IsCxxPrvalueTemp = falseShape.isRvalue && !falseShape.isExplicitMove
                    && source.Storage == nullptr;
                source.IsCxxPrvalueConditional = falseShape.isCxxPrvalueConditional;
                if (hasImplicitScalarConversion(falseClassType) && convertsFromScalar(falseClassType))
                    LogErrorContext(ctx, std::format(
                        "conditional expression is ambiguous; '{}' can be converted to '{}' and vice versa",
                        compiler->DisplayCxxClassName(falseClassType.TypeName),
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = trueScalarType.TypeName })));
                const LLVMBackend::TypeAndValue falseClassTarget = ClassArmJoinTarget(
                    compiler, falseClassType, trueShape, trueScalarType);
                if (hasImplicitScalarConversion(falseClassType)
                    && applyScalarConversion(source, falseClassTarget))
                {
                    falseValue = source.Primary;
                    falseShape.value = falseValue;
                    falseShape.sourceType = falseClassTarget;
                    falseShape.sourceTypeName = falseClassTarget.TypeName;
                    falseShape.hasSourceType = true;
                    falseShape.storage = nullptr;
                    falseShape.receiverStorage = nullptr;
                    falseShape.isAlias = false;
                    falseShape.isRvalue = true;
                    falseShape.isExplicitMove = false;
                    falseShape.isCxxPrvalueConditional = false;
                    coerceScalarArm(trueValue, trueShape, trueIsUnsigned,
                        falseValue->getType(), atTrue);
                }
            }
        }

        ft = falseValue->getType();
        tt = trueValue->getType();
        auto* strTy = llvm::StructType::getTypeByName(*compiler->context, "string");
        auto isCoreUniqueStruct = [&](llvm::Type* type) -> bool {
            auto* structTy = llvm::dyn_cast<llvm::StructType>(type);
            return structTy != nullptr && structTy->hasName()
                && compiler->IsCoreUniqueType(structTy->getName().str());
        };
        if (ft->isIntegerTy() && tt->isIntegerTy())
        {
            unsigned fb = ft->getIntegerBitWidth();
            unsigned tb = tt->getIntegerBitWidth();
            // The widened arm's OWN signedness picks zext vs sext, so a u-suffixed literal
            // arm does not sign-extend into the wider arm's type.
            if (fb < tb) { atFalse(); falseValue = compiler->Upconvert(falseValue, tt, falseIsUnsigned); }
            else         { atTrue();  trueValue  = compiler->Upconvert(trueValue,  ft, trueIsUnsigned); }
        }
        else if (ft->isFloatingPointTy() && tt->isFloatingPointTy())
        {
            // Widen the narrower branch (e.g. float literal 1.0 -> double).
            unsigned fb = ft->getScalarSizeInBits();
            unsigned tb = tt->getScalarSizeInBits();
            if (fb < tb) { atFalse(); falseValue = compiler->Upconvert(falseValue, tt); }
            else         { atTrue();  trueValue  = compiler->Upconvert(trueValue,  ft); }
        }
        else if (ft->isFloatingPointTy() && tt->isIntegerTy())
        {
            // Mixed int/float (e.g. cond ? 1 : 2.5): promote the integer side.
            atTrue();
            trueValue = compiler->Upconvert(trueValue, ft, trueIsUnsigned);
        }
        else if (ft->isIntegerTy() && tt->isFloatingPointTy())
        {
            atFalse();
            falseValue = compiler->Upconvert(falseValue, tt, falseIsUnsigned);
        }
        else if (strTy && tt == strTy && ft->isPointerTy())
        {
            // string vs char* literal (e.g. cond ? prefix : "0"): wrap the raw
            // pointer into a non-owning string so both branches are `string`.
            if (RejectCodeValueTernaryStringArm(ctx, falseValue, falseOccurrence)) return false;
            atFalse();
            falseValue = compiler->WrapStringLiteralAsString(falseValue);
        }
        else if (strTy && ft == strTy && tt->isPointerTy())
        {
            if (RejectCodeValueTernaryStringArm(ctx, trueValue, trueOccurrence)) return false;
            atTrue();
            trueValue = compiler->WrapStringLiteralAsString(trueValue);
        }
        else if (auto* fatTy = compiler->GetFatPtrType();
                 (tt == fatTy && isCoreUniqueStruct(ft)) || (ft == fatTy && isCoreUniqueStruct(tt)))
        {
            // A core unique interface wrapper joins with a plain interface value by borrowing
            // its `_p` field. Keep the wrapper arm non-owning so the mixed-join receiver check runs.
            bool trueIsWrapper = isCoreUniqueStruct(tt);
            llvm::Value*& wrapperValue = trueIsWrapper ? trueValue : falseValue;
            llvm::Value*& fatValue = trueIsWrapper ? falseValue : trueValue;
            auto* wrapperTy = llvm::cast<llvm::StructType>(wrapperValue->getType());
            const auto& data = compiler->GetDataStructure(wrapperTy->getName().str());
            size_t valueIndex = data.StructFields.size();
            for (size_t i = 0; i < data.StructFields.size(); ++i)
            {
                if (data.StructFields[i].VariableName == "_p")
                {
                    valueIndex = i;
                    break;
                }
            }
            if (valueIndex == data.StructFields.size())
            {
                LogErrorContext(ctx,
                    "internal compiler error: conditional interface value is missing its stored interface field");
                return false;
            }
            (trueIsWrapper ? atTrue : atFalse)();
            wrapperValue = compiler->builder->CreateExtractValue(
                wrapperValue, {(unsigned)valueIndex}, "unique_interface_value");
            std::string interfaceName = MangledGenericArgument(
                *compiler, wrapperTy->getName().str());
            compiler->RegisterFatInterfaceValueTypeName(wrapperValue, interfaceName);
            (trueIsWrapper ? atFalse : atTrue)();
            fatValue = compiler->ReboxInterfaceIfNeeded(
                fatValue, compiler->FindFatInterfaceValueTypeName(fatValue), interfaceName);
            if (fatValue == nullptr) return false;
        }
        else if (((tt->isStructTy() && ft->isPointerTy())
                  || (ft->isStructTy() && tt->isPointerTy()))
                 && ((trueValue->getType() == tt && isCoreUniqueStruct(tt))
                     || (falseValue->getType() == ft && isCoreUniqueStruct(ft))))
        {
            // A desugared `unique T*` local is a core unique<T> value. A ternary that mixes
            // its borrow (`uniqueValue`) with a raw T* must join as T*, so lower the unique arm
            // through its library observer before the ordinary pointer join diagnostics run.
            bool trueIsUnique = trueValue->getType() == tt && isCoreUniqueStruct(tt);
            bool falseIsUnique = falseValue->getType() == ft && isCoreUniqueStruct(ft);
            if (trueIsUnique == falseIsUnique) return true;
            // `c ? uniqueCall() : moveCall()`: the join owns both results, so neither arm's temporary may.
            const bool joinOwnsBothCalls = trueValue != nullptr && falseValue != nullptr
                && compiler->FindOwnedReturnEntry(trueValue) != nullptr
                && compiler->FindOwnedReturnEntry(falseValue) != nullptr;
            auto lowerUnique = [&](llvm::Value*& value, llvm::Type* type) {
                LLVMBackend::NamedVariable receiver;
                receiver.Primary = value;
                receiver.BaseType = type;
                receiver.TypeAndValue.TypeName = llvm::cast<llvm::StructType>(type)->getName().str();
                receiver.TypeAndValue.VariableName.clear();
                receiver.Storage = compiler->CreateAlloca(type);
                compiler->builder->CreateStore(value, receiver.Storage);
                const auto& data = compiler->GetDataStructure(receiver.TypeAndValue.TypeName);
                llvm::Value* wrapper = value;
                for (size_t i = 0; i < data.StructFields.size(); i++)
                {
                    if (data.StructFields[i].VariableName == "_p")
                    {
                        auto* field = compiler->CreateStructGEP(type, receiver.Storage, (uint32_t)i);
                        value = compiler->CreateLoad(field);
                        compiler->RegisterValueElementTypeName(value,
                            MangledGenericArgument(
                                *compiler, llvm::cast<llvm::StructType>(type)->getName().str()));
                        // The wrapper carried the owning-temp-field provenance; the raw pointer
                        // this join actually stores has to carry it on.
                        if (compiler->IsLedgeredOwningTempUniqueField(wrapper))
                            compiler->RegisterOwningTempUniqueField(value);
                        if (compiler->IsMovedOutPtrValue(wrapper))
                            compiler->RegisterMovedOutPtrValue(value);
                        // An owned call result hands its pointer to this arm: null the wrapper and
                        // move its release onto the loaded pointer, so the arm owns per value.
                        if (compiler->FindOwnedReturnEntry(wrapper) != nullptr)
                        {
                            const bool borrowedPointerArgument = inCallArgument_
                                && declExpectedType.Pointer && !declExpectedType.IsMove
                                && !(declExpectedType.IsOwningSink
                                    && compiler->OwningSinkConsumesConcrete(declExpectedType));
                            if (!borrowedPointerArgument)
                            {
                                const std::string* ownerFn = compiler->FindOwnedReturnTemp(wrapper);
                                const std::string fnName = ownerFn != nullptr ? *ownerFn : std::string();
                                compiler->builder->CreateStore(
                                    llvm::ConstantPointerNull::get(compiler->builder->getPtrTy()), field);
                                LLVMBackend::TypeAndValue ptrType;
                                ptrType.TypeName = MangledGenericArgument(
                                    *compiler, llvm::cast<llvm::StructType>(type)->getName().str());
                                ptrType.Pointer = true;
                                compiler->PropagateOwnedReturnTemp(wrapper, value);
                                compiler->SuppressCallerRelease(wrapper);
                                compiler->RegisterOwnedReturnTemp(value, fnName, ptrType, false);
                                if (joinOwnsBothCalls) compiler->UnregisterOwnedStructTempsHolding(wrapper);
                            }
                        }
                        return;
                    }
                    if (data.StructFields[i].VariableName == "_p")
                    {
                        value = compiler->builder->CreateExtractValue(
                            value, {(unsigned)i}, "unique_interface_value");
                        compiler->RegisterFatInterfaceValueTypeName(
                            value, MangledGenericArgument(
                                *compiler, llvm::cast<llvm::StructType>(type)->getName().str()));
                        if (compiler->IsMovedOutPtrValue(wrapper))
                            compiler->RegisterMovedOutPtrValue(value);
                        return;
                    }
                }
                value = nullptr;
            };
            if (trueIsUnique) { atTrue(); lowerUnique(trueValue, tt); }
            else             { atFalse(); lowerUnique(falseValue, ft); }
            if (auto* fatTy = compiler->GetFatPtrType(); fatTy != nullptr
                && trueValue != nullptr && falseValue != nullptr)
            {
                bool trueIsFat = trueValue->getType() == fatTy;
                bool falseIsFat = falseValue->getType() == fatTy;
                if (trueIsFat != falseIsFat)
                {
                    llvm::Value*& thinValue = trueIsFat ? falseValue : trueValue;
                    (trueIsFat ? atFalse : atTrue)();
                    std::string armFailure;
                    thinValue = BoxTernaryThinArmToInterface(
                        thinValue, MangledGenericArgument(
                            *compiler, llvm::cast<llvm::StructType>(trueIsFat ? tt : ft)
                                ->getName().str()), armFailure);
                    if (thinValue == nullptr)
                        LogErrorContext(ctx, std::format(
                            "cannot convert '?:' arm to interface: {}", armFailure));
                }
            }
        }
        else if (auto* fatTy = compiler->GetFatPtrType();
                 (ft == fatTy && tt->isPointerTy()) || (tt == fatTy && ft->isPointerTy()))
        {
            // One arm already carries the interface fat struct (e.g. `move` of an
            // interface-TYPED local, which evaluates directly to {vtable,data} since the local
            // itself is already fat-typed); the other is still a thin pointer (`new T()` /
            // `nullptr`). Learn which interface from the fat arm's ledgered TypeName - the fat
            // struct itself does not say which interface it is, since every interface shares
            // this one LLVM type - then box the thin arm into the SAME interface, in its own
            // arm block, mirroring UpcastTernaryPhiToInterface's per-arm boxing.
            bool trueIsFat = (tt == fatTy);
            llvm::Value*& fatValue  = trueIsFat ? trueValue : falseValue;
            llvm::Value*& thinValue = trueIsFat ? falseValue : trueValue;
            std::string interfaceName = compiler->FindFatInterfaceValueTypeName(fatValue);
            if (interfaceName.empty())
            {
                LogErrorContext(ctx, "cannot convert '?:' arms to a common interface type: the "
                    "fat arm's interface could not be determined");
                return false;
            }
            std::string armFailure;
            (trueIsFat ? atFalse : atTrue)();
            llvm::Value* boxed = BoxTernaryThinArmToInterface(thinValue, interfaceName, armFailure);
            if (boxed == nullptr)
            {
                LogErrorContext(ctx, std::format(
                    "cannot convert '?:' arm to interface '{}': {}",
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = interfaceName }), armFailure));
                return false;
            }
            thinValue = boxed;
        }
        else if (tt->isStructTy() && ft->isStructTy())
        {
            auto* trueStruct = llvm::cast<llvm::StructType>(tt);
            auto* falseStruct = llvm::cast<llvm::StructType>(ft);
            if (trueStruct->hasName() && falseStruct->hasName())
            {
                const std::string trueName = compiler->ResolveTypeAlias(trueStruct->getName().str());
                const std::string falseName = compiler->ResolveTypeAlias(falseStruct->getName().str());
                if (trueName != falseName && compiler->IsCxxRecord(trueName)
                    && compiler->IsCxxRecord(falseName))
                {
                    auto trueType = trueShape.hasSourceType
                        ? trueShape.sourceType.get() : InferTernaryArmType(trueShape);
                    auto falseType = falseShape.hasSourceType
                        ? falseShape.sourceType.get() : InferTernaryArmType(falseShape);
                    trueType.TypeName = trueName;
                    falseType.TypeName = falseName;
                    auto category = [](const LLVMBackend::TypedValue& shape) {
                        using CxxArmCategory = LLVMBackend::CxxArmCategory;
                        if (shape.isExplicitMove) return CxxArmCategory::Xvalue;
                        if (!shape.isRvalue) return CxxArmCategory::Lvalue;
                        if (shape.hasSourceType && shape.sourceType.get().IsRvalueRef)
                            return CxxArmCategory::Xvalue;
                        if (shape.hasSourceType && shape.sourceType.get().IsCxxRef())
                            return CxxArmCategory::Lvalue;
                        return CxxArmCategory::Prvalue;
                    };
                    const auto trueCategory = category(trueShape);
                    const auto falseCategory = category(falseShape);
                    const auto verdict = compiler->ClassifyCxxTernary(trueType,
                        trueCategory, falseType, falseCategory);
                    using CxxKind = LLVMBackend::CxxTernaryVerdict::Kind;
                    // A prefix-incompatible call refuses the join as master did (no xvalue lowering).
                    const bool prefixRefused = inCallArgument_ && cxxTernaryCallPrefixIncompatible_;
                    const bool xvalueJoin = trueCategory == LLVMBackend::CxxArmCategory::Xvalue
                        && falseCategory == LLVMBackend::CxxArmCategory::Xvalue;
                    // Only a derived-to-base join is lowered: the losing arm's class must be a
                    // base-class source of the result (D/C). A user conversion (X/C) stays refused.
                    const bool baseJoin = verdict.kind == CxxKind::XvalueRef
                        && compiler->IsCxxDerivedToBaseValue(verdict.resultIsTrue ? falseType : trueType,
                            verdict.resultIsTrue ? trueType : falseType, nullptr);
                    if (xvalueJoin && !prefixRefused && baseJoin)
                    {
                        const std::string resultName = compiler->ResolveTypeAlias(
                            verdict.resultIsTrue ? trueName : falseName);
                        auto resultType = verdict.resultIsTrue ? trueType : falseType;
                        resultType.TypeName = resultName;
                        resultType.Pointer = false;
                        resultType.PointerDepth = 0;
                        resultType.IsRvalueRef = false;
                        if (CxxTernaryArmConst(trueType) || CxxTernaryArmConst(falseType))
                            resultType.ConstMask = 1u;
                        auto lowerArm = [&](bool isTrue) {
                            LLVMBackend::TypedValue& shape = isTrue ? trueShape : falseShape;
                            llvm::Value*& value = isTrue ? trueValue : falseValue;
                            llvm::Value*& storage = isTrue ? trueStorage : falseStorage;
                            const auto& armType = isTrue ? trueType : falseType;
                            const auto armCategory = category(shape);
                            LLVMBackend::NamedVariable arm;
                            arm.Primary = value;
                            arm.Storage = storage;
                            arm.BaseType = value->getType();
                            arm.TypeAndValue = armType;
                            arm.IsRvalue = armCategory != LLVMBackend::CxxArmCategory::Lvalue;
                            (isTrue ? atTrue : atFalse)();
                            if (!compiler->LowerCxxTernaryArm(arm, trueType,
                                    trueCategory, falseType, falseCategory, isTrue,
                                    verdict, false))
                                return false;
                            value = arm.Primary;
                            storage = arm.Storage;
                            if (value == nullptr || value->getType()->isVoidTy())
                            {
                                auto* objectType = compiler->GetType(resultType);
                                if (objectType == nullptr || storage == nullptr) return false;
                                value = compiler->CreateLoad(objectType, storage);
                            }
                            shape.value = value;
                            shape.storage = storage;
                            shape.receiverStorage = storage;
                            shape.sourceType = resultType;
                            shape.sourceTypeName = resultName;
                            shape.hasSourceType = true;
                            shape.isRvalue = verdict.kind != CxxKind::LvalueRef;
                            shape.isExplicitMove = verdict.kind == CxxKind::XvalueRef;
                            shape.isAlias = false;
                            return true;
                        };
                        if (!lowerArm(true) || !lowerArm(false)) return false;
                        return true;
                    }
                    if (verdict.kind == LLVMBackend::CxxTernaryVerdict::Kind::Ambiguous)
                        LogErrorContext(ctx, std::format(
                            "ternary branches have ambiguous C++ conversions between '{}' and '{}'",
                            compiler->DisplayCxxClassName(trueName),
                            compiler->DisplayCxxClassName(falseName)));
                }
            }
            LogErrorContext(ctx, std::format(
                "ternary branches have incompatible types '{}' and '{}'",
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = trueStruct->hasName() ? trueStruct->getName().str() : std::string("struct") }),
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = falseStruct->hasName() ? falseStruct->getName().str() : std::string("struct") })));
            return false;
        }
        else
        {
            auto describe = [](llvm::Type* t) -> std::string {
                if (auto* st = llvm::dyn_cast<llvm::StructType>(t))
                    return (st->hasName() ? st->getName().str() : std::string("struct"));
                if (t->isPointerTy()) return "pointer";
                if (t->isIntegerTy()) return "i" + std::to_string(t->getIntegerBitWidth());
                if (t->isFloatTy())   return "float";
                if (t->isDoubleTy())  return "double";
                if (t->isVoidTy()) return "void";
                return "unknown";
            };
            // A literal zero or a closure beside a function-slot arm is the slot rule, not a type
            // clash (rulings 2026-10-20, 2026-10-31). Decided from the arm values, not their text.
            auto armType = [&](const LLVMBackend::TypedValue& shape) {
                return shape.hasSourceType ? shape.sourceType.get() : InferTernaryArmType(shape);
            };
            const auto trueArm = armType(trueShape);
            const auto falseArm = armType(falseShape);
            const auto isFnSlotArm = [](const LLVMBackend::TypeAndValue& t, llvm::Value* v) {
                return t.IsFunctionPointer || llvm::isa<llvm::Function>(v);
            };
            const auto isLiteralZero = [](llvm::Value* v) {
                auto* c = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
                return c != nullptr && c->isZero();
            };
            const auto isClosureArm = [](const LLVMBackend::TypeAndValue& t) {
                return t.TypeName == "__closure_fat_ptr";
            };
            if ((isLiteralZero(falseValue) && (isFnSlotArm(trueArm, trueValue) || isClosureArm(trueArm)))
                || (isLiteralZero(trueValue) && (isFnSlotArm(falseArm, falseValue) || isClosureArm(falseArm))))
            {
                LogErrorContext(ctx,
                    "integer constant zero is not a null spelling for a function slot; use 'nullptr'");
                return false;
            }
            const auto isThinFnArm = [&](const LLVMBackend::TypeAndValue& t, llvm::Value* v) {
                return isFnSlotArm(t, v) || llvm::isa<llvm::ConstantPointerNull>(v);
            };
            if ((isClosureArm(trueArm) && isThinFnArm(falseArm, falseValue))
                || (isClosureArm(falseArm) && isThinFnArm(trueArm, trueValue)))
            {
                LogErrorContext(ctx, compiler->DescribeCapturingClosureToThin({}));
                return false;
            }
            // ctx->expression() is the true branch; ctx->conditionalExpression() the false.
            LogErrorContext(ctx, std::format(
                "ternary branches have incompatible types '{}' and '{}'",
                describe(tt), describe(ft)));
            return false;
        }
        return true;
    }

llvm::Value* MainListener::AdoptTernaryStringArm(LLVMBackend* compiler, llvm::Value* value, bool& deepCopied) {
        auto* strTy = llvm::StructType::getTypeByName(*compiler->context, "string");
        if (strTy == nullptr || value == nullptr || value->getType() != strTy) return value;

        auto* owned = compiler->EmitOwnedStringDeepCopy(value);
        if (owned == value) return value;
        deepCopied = true;
        // A temp nothing else owns: already registered, or a plain (non-`move`) string-returning
        // CALL, which the call path does not register. A local/field read is neither - its owner frees it.
        if (compiler->IsPendingOwnedStringTemp(value) || compiler->IsProducedTempValue(value))
        {
            compiler->UnregisterOwnedStringTemp(value);
            compiler->EmitOwnedStringTempFree(value);
        }
        return owned;
    }

void MainListener::FinishTernaryArm(LLVMBackend* compiler, llvm::Value*& value,
                          const LLVMBackend::OwnedTempMark& mark, bool& deepCopied,
                          llvm::BasicBlock* hoistTo, bool movedString) {
        // A moved arm: the moved-out buffer has no other owner, so the join takes it as is.
        // A copy here orphaned the source buffer (HeapAudit leak); the join registers the phi.
        auto* stringTy = llvm::StructType::getTypeByName(*compiler->context, "string");
        const bool stringArm = stringTy != nullptr && value != nullptr && value->getType() == stringTy;
        if (braceCharPtrJoin_ && stringArm && inCallArgument_)
        {
            // The callee reads the text before the full expression ends, so the join is queued: a
            // temp or moved arm keeps its owned bit, borrowed text clears it and is not copied.
            if (movedString || compiler->IsPendingOwnedStringTemp(value)
                || compiler->IsProducedTempValue(value))
                compiler->UnregisterOwnedStringTemp(value);
            else
                value = compiler->ClearStringOwnedBit(value);
            deepCopied = true;
        }
        else if (movedString && stringArm)
            deepCopied = true;
        else if (braceCharPtrJoin_ && stringArm)
            // STRARM: the field reads this arm's data pointer; borrowed text is not copied. A temp
            // arm leaves the flush list unfreed, as `{ .s = ms() }` leaves its buffer.
            compiler->UnregisterOwnedStringTemp(value);
        else
            value = AdoptTernaryStringArm(compiler, value, deepCopied);
        // A bare `new` arm in a call argument is ledgered too, so the join's conditional slot
        // frees it unless the callee retains the join (DropRetainedJoinArmPtrTemps).
        if (!deepCopied)
            compiler->HoistOwnedPtrTempsForAddress(mark, value, hoistTo, /*includeBareNew*/ inCallArgument_);
        compiler->FlushOwnedTempsSince(mark, deepCopied ? nullptr : value, hoistTo);
    }

llvm::Value* MainListener::CloneTernaryClosureValue(
        llvm::Value* value, antlr4::ParserRuleContext* ctx) {
        auto* compiler = Compiler(ctx);
        if (value == nullptr || value->getType() != compiler->GetClosureFatPtrType()) return value;

        LLVMBackend::NamedVariable source;
        source.Primary = value;
        source.BaseType = compiler->GetClosureFatPtrType();
        source.TypeAndValue.TypeName = "__closure_fat_ptr";
        auto* cloned = compiler->CreateOverloadedFunctionCall("copy", { source });
        if (cloned == nullptr) return value;
        if (const auto* sources = compiler->FindBondedValue(value))
            compiler->RegisterBondedValue(cloned, *sources);
        compiler->RegisterOwnedClosureTemp(cloned);
        return cloned;
    }

// Two closure signatures are the same only when every spelled and inferred component matches.
static bool SameClosureSignature(const LLVMBackend::TypeAndValue& a, const LLVMBackend::TypeAndValue& b)
{
    if (a.Rare.get().FuncPtrReturnTypeName != b.Rare.get().FuncPtrReturnTypeName
        || a.FuncPtrReturnPointer != b.FuncPtrReturnPointer
        || a.FuncPtrReturnPointerDepth != b.FuncPtrReturnPointerDepth
        || a.FuncPtrReturnOwned != b.FuncPtrReturnOwned
        || a.FuncPtrReturnAlias != b.FuncPtrReturnAlias
        || a.Rare.get().FuncPtrReturnResolvedKey != b.Rare.get().FuncPtrReturnResolvedKey
        || a.Rare.get().FuncPtrParams.size() != b.Rare.get().FuncPtrParams.size())
        return false;
    for (size_t i = 0; i < a.Rare.get().FuncPtrParams.size(); i++)
    {
        const auto& p = a.Rare.get().FuncPtrParams[i];
        const auto& q = b.Rare.get().FuncPtrParams[i];
        if (p.TypeName != q.TypeName || p.Pointer != q.Pointer || p.PointerDepth != q.PointerDepth
            || p.IsMove != q.IsMove || p.IsRvalueRef != q.IsRvalueRef
            || ((p.ConstMask == -1 || q.ConstMask == -1) && p.IsPointeeConst != q.IsPointeeConst)
            || p.ResolvedTypeKey != q.ResolvedTypeKey
            || p.IsOwningSink != q.IsOwningSink || p.IsConsumeInferredSink != q.IsConsumeInferredSink
            || p.IsReturnInferredSink != q.IsReturnInferredSink
            || p.IsWriteInferredSink != q.IsWriteInferredSink)
            return false;
    }
    return true;
}

/*
 * `auto b = t ? f : g;` over two function values of ONE signature keeps that signature, so the
 * declaration stays callable. Arms that disagree record nothing and the join stays refused.
 */
static void CarryCommonFunctionSignature(LLVMBackend* compiler, LLVMBackend::TypedValue& result,
                                         const LLVMBackend::TypedValue& trueShape,
                                         const LLVMBackend::TypedValue& falseShape)
{
    auto carryLenders = [&](const auto& lenders) {
        for (const auto& lender : lenders)
            if (std::find(result.cxxClosureLenders.begin(), result.cxxClosureLenders.end(), lender)
                == result.cxxClosureLenders.end())
                result.cxxClosureLenders.push_back(lender);
    };
    carryLenders(trueShape.cxxClosureLenders);
    carryLenders(falseShape.cxxClosureLenders);
    if (result.value == nullptr) return;
    auto isFunctionValue = [](const LLVMBackend::TypedValue& shape) {
        return shape.hasSourceType
            && (shape.sourceType.get().TypeName == "__closure_fat_ptr" || shape.sourceType.get().IsThinFnPtr())
            && shape.sourceType.get().IsFunctionPointer && !shape.sourceType.get().Pointer;
    };
    if (!isFunctionValue(trueShape) || !isFunctionValue(falseShape)) return;
    const bool fatClosure = trueShape.sourceType.get().TypeName == "__closure_fat_ptr";
    if ((fatClosure && (falseShape.sourceType.get().TypeName != "__closure_fat_ptr"
            || result.value->getType() != compiler->GetClosureFatPtrType()))
        || (!fatClosure && (!falseShape.sourceType.get().IsThinFnPtr()
            || !result.value->getType()->isPointerTy()))) return;
    const auto& t = trueShape.sourceType.get();
    if (!SameClosureSignature(t, falseShape.sourceType)) return;
    LLVMBackend::TypeAndValue type;
    type.TypeName = t.TypeName;
    type.IsFunctionPointer = true;
    if (t.Rare.engaged() || type.Rare.engaged())
    {
        type.Rare.mut().FuncPtrReturnTypeName = t.Rare.get().FuncPtrReturnTypeName;
        type.Rare.mut().FuncPtrReturnAliasSpelling = t.Rare.get().FuncPtrReturnAliasSpelling;
    }
    type.FuncPtrReturnHasStrippedInnerDimensions = t.FuncPtrReturnHasStrippedInnerDimensions;
    type.FuncPtrReturnPointer = t.FuncPtrReturnPointer;
    type.FuncPtrReturnOwned = t.FuncPtrReturnOwned;
    type.FuncPtrReturnAlias = t.FuncPtrReturnAlias;
    type.FuncPtrReturnPointerDepth = t.FuncPtrReturnPointerDepth;
    type.FuncPtrReturnConstMask = t.FuncPtrReturnConstMask;
    if (t.Rare.engaged() || type.Rare.engaged())
        type.Rare.mut().FuncPtrReturnResolvedKey = t.Rare.get().FuncPtrReturnResolvedKey;
    type.FuncPtrVariadic = t.FuncPtrVariadic;
    type.FuncPtrNoPrototype = t.FuncPtrNoPrototype;
    if (t.Rare.engaged() || type.Rare.engaged())
        type.Rare.mut().FuncPtrParams = t.Rare.get().FuncPtrParams;
    result.sourceType = std::move(type);
    result.sourceTypeName = "__closure_fat_ptr";
    result.hasSourceType = true;
}

/*
 * A `?:` over two pointers of ONE primitive shape (same pointee, same depth) has that shape too,
 * so `s + (c ? a : b)` binds like `s + a`. Arms that disagree leave the join unrecorded; class
 * and interface joins keep their own inference (InferTernaryArmType, interface boxing).
 */
void MainListener::JoinTernaryPointerShape(LLVMBackend::TypedValue& result,
                                           const LLVMBackend::TypedValue& trueArm,
                                           const LLVMBackend::TypedValue& falseArm,
                                           bool inCallArgument, bool preserveVolatileMask) {
        auto armDepth = [](const LLVMBackend::TypedValue& arm) {
            if (arm.hasSourceType && arm.sourceType.get().Pointer)
                return arm.sourceType.get().ValuePointerDepth();
            if (arm.pointerDepth > 0) return arm.pointerDepth;
            if (arm.elemPointer) return 2;
            return arm.value != nullptr && arm.value->getType()->isPointerTy() ? 1 : 0;
        };
        auto armTypeName = [](const LLVMBackend::TypedValue& arm) -> const std::string& {
            if (arm.hasSourceType && arm.sourceType.get().Pointer) return arm.sourceType.get().TypeName;
            return arm.sourceTypeName;
        };
        auto isVoidPointer = [&](const LLVMBackend::TypedValue& arm) {
            return armDepth(arm) == 1 && !arm.elemPointer
                && !(arm.hasSourceType && arm.sourceType.get().ElemPointer)
                && armTypeName(arm) == "void"
                && !(arm.hasSourceType && (arm.sourceType.get().IsFunctionPointer
                    || arm.sourceType.get().IsArrayView || arm.sourceType.get().IsInterface));
        };
        auto isDataPointer = [&](const LLVMBackend::TypedValue& arm) {
            return arm.value != nullptr && arm.value->getType()->isPointerTy()
                && arm.hasSourceType && arm.sourceType.get().Pointer
                && !arm.sourceType.get().IsFunctionPointer && !arm.sourceType.get().IsArrayView
                && !arm.sourceType.get().IsInterface && !arm.sourceType.get().IsInterfacePointer
                && !arm.sourceType.get().IsSimd;
        };
        const bool hasVoidComposite = (isVoidPointer(trueArm) && isDataPointer(falseArm)
                && armTypeName(falseArm) != "void")
            || (isVoidPointer(falseArm) && isDataPointer(trueArm)
                && armTypeName(trueArm) != "void");
        const bool bothVoidPointers = isVoidPointer(trueArm) && isVoidPointer(falseArm);
        const bool trueNull = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(trueArm.value)
            || (trueArm.hasSourceType && trueArm.sourceType.get().IsCxxNullptrT);
        const bool falseNull = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(falseArm.value)
            || (falseArm.hasSourceType && falseArm.sourceType.get().IsCxxNullptrT);
        int resultDepth = result.hasSourceType && result.sourceType.get().Pointer
            ? result.sourceType.get().ValuePointerDepth() : result.pointerDepth;
        if (resultDepth <= 0)
        {
            if (trueNull != falseNull)
                resultDepth = armDepth(trueNull ? falseArm : trueArm);
            else if (hasVoidComposite)
                resultDepth = 1;
            else if (armDepth(trueArm) == armDepth(falseArm))
                resultDepth = armDepth(trueArm);
        }
        auto pointeeConstMask = [&](const LLVMBackend::TypedValue& arm) {
            uint32_t mask = arm.cxxPointeeConstMask;
            if (arm.hasSourceType) mask |= arm.sourceType.get().PointeeConstMask();
            if (arm.cxxPointeeConst) mask |= 1u;
            return LLVMBackend::TypeAndValue::RebasePointeeConstMask(
                mask, armDepth(arm), resultDepth);
        };
        if (result.value != nullptr && result.value->getType()->isPointerTy())
        {
            result.cxxPointeeConstMask = pointeeConstMask(trueArm) | pointeeConstMask(falseArm);
            result.cxxPointeeConst = (result.cxxPointeeConstMask & 1u) != 0;
            if (result.hasSourceType && result.sourceType.get().Pointer)
            {
                const uint32_t pointeeBits = LLVMBackend::TypeAndValue::ConstBitsBelow(resultDepth);
                result.sourceType.mut().ConstMask = (result.sourceType.mut().ConstMask & ~pointeeBits)
                    | result.cxxPointeeConstMask;
            }
            if (resultDepth > 0) result.pointerDepth = resultDepth;
            if (resultDepth == 1
                && ((hasVoidComposite && !result.hasSourceType)
                    || (inCallArgument && (hasVoidComposite || bothVoidPointers))))
            {
                result.sourceType.mut().TypeName = "void";
                result.sourceType.mut().Pointer = true;
                result.sourceType.mut().PointerDepth = 1;
                result.sourceType.mut().ConstMask = result.cxxPointeeConstMask;
                result.sourceTypeName = "void";
                result.hasSourceType = true;
            }
        }
        if (result.value != nullptr && result.value->getType()->isPointerTy()
            && (trueArm.cxxSpelledCvrQualifier || falseArm.cxxSpelledCvrQualifier))
            result.cxxSpelledCvrQualifier = true;
        // Two integer arms naming one non-primitive type (an enum) keep it; the reader resolves it.
        if (result.value != nullptr && result.value->getType()->isIntegerTy()
            && trueArm.pointerDepth == 0 && falseArm.pointerDepth == 0
            && !trueArm.sourceTypeName.empty() && trueArm.sourceTypeName == falseArm.sourceTypeName
            && !LLVMBackend::IsPrimitiveTypeName(trueArm.sourceTypeName))
        {
            result.sourceTypeName = trueArm.sourceTypeName;
            return;
        }
        if (result.value == nullptr || !result.value->getType()->isPointerTy()) return;
        // A nullptr/default arm takes its partner's pointer shape (C++ composite pointer type);
        // a view partner is named by the view ledger instead, so it never reaches here.
        if (trueNull && falseNull) return;
        if (trueNull || falseNull)
        {
            const auto& shaped = trueNull ? falseArm : trueArm;
            if (shaped.isArrayView || shaped.pointerDepth < 1
                || !LLVMBackend::IsPrimitiveTypeName(shaped.sourceTypeName)
                || shaped.sourceTypeName == "void") return;
            result.pointerDepth = shaped.pointerDepth;
            result.elemPointer = shaped.elemPointer;
            result.sourceTypeName = shaped.sourceTypeName;
            return;
        }
        if (trueArm.pointerDepth < 1 || !LLVMBackend::IsPrimitiveTypeName(trueArm.sourceTypeName)
            || trueArm.sourceTypeName == "void") return;
        if (trueArm.pointerDepth != falseArm.pointerDepth
            || trueArm.elemPointer != falseArm.elemPointer
            || trueArm.sourceTypeName != falseArm.sourceTypeName) return;
        result.pointerDepth = trueArm.pointerDepth;
        result.elemPointer = trueArm.elemPointer;
        result.sourceTypeName = trueArm.sourceTypeName;
        if (preserveVolatileMask && trueArm.hasSourceType && falseArm.hasSourceType
            && trueArm.sourceType.get().Pointer && falseArm.sourceType.get().Pointer
            && trueArm.sourceType.get().TypeName == falseArm.sourceType.get().TypeName
            && trueArm.sourceType.get().ValuePointerDepth() == falseArm.sourceType.get().ValuePointerDepth())
        {
            const uint32_t volatileMask = trueArm.sourceType.get().CxxVolatileMask
                | falseArm.sourceType.get().CxxVolatileMask;
            if (volatileMask != 0 || trueArm.sourceType.get().IsCxxPointeeVolatile
                || falseArm.sourceType.get().IsCxxPointeeVolatile)
            {
                auto sourceType = trueArm.sourceType.get();
                sourceType.CxxVolatileMask = volatileMask;
                sourceType.CxxTopLevelVolatile = false;
                sourceType.IsCxxPointeeVolatile = trueArm.sourceType.get().IsCxxPointeeVolatile
                    || falseArm.sourceType.get().IsCxxPointeeVolatile;
                sourceType.CxxSpelledCvrQualifier = trueArm.sourceType.get().CxxSpelledCvrQualifier
                    || falseArm.sourceType.get().CxxSpelledCvrQualifier;
                const uint32_t pointeeBits = LLVMBackend::TypeAndValue::ConstBitsBelow(resultDepth);
                sourceType.ConstMask = (sourceType.ConstMask & ~pointeeBits)
                    | result.cxxPointeeConstMask;
                result.sourceType = std::move(sourceType);
                result.hasSourceType = true;
            }
        }
    }

/*
 * A conditional join (`?:`, `??`) over pointers to ONE class at one depth (or one such arm and a
 * null arm) has that class as its pointee, as C++'s composite pointer type. Recorded only on the
 * transient TypedValue: the element ledger and sourceTypeName stay untouched, so interface boxing
 * and ownership guards keep resolving each arm on its own. Call-argument ranking reads it for `?:`
 * only; a member receiver recovers it (see ParsePostfixExpressionInner).
 */
void MainListener::JoinTernaryClassPointee(LLVMBackend::TypedValue& result,
                                           const LLVMBackend::TypedValue& trueArm,
                                           const LLVMBackend::TypedValue& falseArm) {
        if (result.value == nullptr || !result.value->getType()->isPointerTy()) return;
        auto* compiler = compilerLLVM;
        // The arm's class pointee and pointer depth; an empty name = no class pointer.
        auto armClass = [&](const LLVMBackend::TypedValue& arm, bool& isNull, int& depth) -> std::string {
            isNull = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arm.value)
                || (arm.hasSourceType && arm.sourceType.get().IsCxxNullptrT);
            depth = 0;
            if (isNull || arm.value == nullptr) return {};
            // A borrowed `unique<T>` arm joins as its `T*` (the join converts it).
            if (arm.value->getType()->isStructTy() && !arm.isExplicitMove)
            {
                const auto type = InferTernaryArmType(arm);
                if (type.Pointer || !compiler->IsCoreUniqueType(type.TypeName)) return {};
                std::string name = compiler->ResolveTypeAlias(
                    MangledGenericArgument(*compiler, type.TypeName));
                if (name.empty() || compiler->IsInterfaceType(name)
                    || compiler->dataStructures.find(name) == compiler->dataStructures.end())
                    return {};
                depth = 1;
                return name;
            }
            if (!arm.value->getType()->isPointerTy()) return {};
            if (!arm.joinClassPointee.empty())
            {
                depth = arm.joinClassPointeeDepth;
                return arm.joinClassPointee;
            }
            if (arm.isArrayView) return {};
            const auto type = InferTernaryArmType(arm);
            if (!type.Pointer || type.IsArrayView || type.IsSimd || type.IsInterface
                || type.IsInterfacePointer || type.IsFunctionPointer || type.ConstArraySize != 0)
                return {};
            depth = type.ValuePointerDepth();
            if (depth < 1 || type.ElemPointer != (depth > 1)) return {};
            std::string name = compiler->ResolveTypeAlias(type.TypeName);
            if (name.empty() || LLVMBackend::IsPrimitiveTypeName(name)
                || compiler->IsInterfaceType(name)
                || (!compiler->IsCxxRecord(name)
                    && compiler->dataStructures.find(name) == compiler->dataStructures.end()))
                return {};
            return name;
        };
        bool trueNull = false;
        bool falseNull = false;
        int trueDepth = 0;
        int falseDepth = 0;
        const std::string trueClass = armClass(trueArm, trueNull, trueDepth);
        const std::string falseClass = armClass(falseArm, falseNull, falseDepth);
        if (!trueClass.empty() && ((trueClass == falseClass && trueDepth == falseDepth) || falseNull))
        {
            result.joinClassPointee = trueClass;
            result.joinClassPointeeDepth = trueDepth;
        }
        else if (!falseClass.empty() && trueNull)
        {
            result.joinClassPointee = falseClass;
            result.joinClassPointeeDepth = falseDepth;
        }
    }

// Structural: the arm is a `move` expression, possibly parenthesized (no text matching).
static bool ArmIsExplicitMove(antlr4::tree::ParseTree* node)
{
    while (node != nullptr)
    {
        if (RuleAs<CFlatParser::MoveExpressionContext>(node) != nullptr) return true;
        if (node->children.size() == 3 && node->children[0]->getText() == "(")
            node = node->children[1];
        else if (node->children.size() == 1)
            node = node->children[0];
        else
            return false;
    }
    return false;
}

// The (parenthesized) right operand of a plain `=` assignment, by parse shape.
static bool IsPlainAssignmentSource(antlr4::tree::ParseTree* node)
{
    for (auto* cur = node; cur != nullptr && cur->parent != nullptr; cur = cur->parent)
    {
        auto* parent = TreeAs<antlr4::ParserRuleContext>(cur->parent);
        if (parent == nullptr) return false;
        if (auto* asg = RuleAs<CFlatParser::AssignmentExpressionContext>(parent);
            asg != nullptr && asg->assignmentOperator() != nullptr)
            return asg->assignmentExpression() == cur
                && asg->assignmentOperator()->getStart()->getType() == CFlatParser::Assign;
        auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(parent);
        const bool paren = primary != nullptr && primary->expression() == cur
            && parent->children.size() == 3;
        if (!paren && parent->children.size() != 1) return false;
    }
    return false;
}

// Where an owned-join source lands: 0 = not one; 1 = plain `=` to a whole variable;
// 2 = plain `=` to a member/element; 3 = a named brace field (`{ f = join }`).
static int OwnedJoinSourceKind(antlr4::tree::ParseTree* node,
        const std::function<bool(CFlatParser::CastExpressionContext*)>& isSameTypeCast,
        const antlr4::tree::ParseTree* fieldArgument)
{
    auto* cur = node;
    while (cur != nullptr && cur->parent != nullptr)
    {
        auto* parent = TreeAs<antlr4::ParserRuleContext>(cur->parent);
        if (parent == nullptr) return 0;
        if (parent == fieldArgument) return 3;
        if (auto* field = RuleAs<CFlatParser::FieldInitContext>(parent); field != nullptr)
            return field->Identifier() != nullptr && field->Colon() == nullptr
                && field->assignmentExpression().size() == 1 && field->assignmentExpression(0) == cur
                ? 3 : 0;
        if (auto* asg = RuleAs<CFlatParser::AssignmentExpressionContext>(parent);
            asg != nullptr && asg->assignmentOperator() != nullptr)
        {
            if (asg->assignmentExpression() != cur || asg->assignmentOperator()->getStart()->getType()
                    != CFlatParser::Assign || asg->unaryExpression() == nullptr)
                return 0;
            auto* postfix = asg->unaryExpression()->postfixExpression();
            return postfix != nullptr && postfix->children.size() > 1 ? 2 : 1;
        }
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(parent);
            cast != nullptr && cast->castTypeName() != nullptr && cast->castExpression() == cur
            && isSameTypeCast(cast))
        {
            cur = parent;
            continue;
        }
        if (RuleAs<CFlatParser::AssignmentExpressionContext>(parent) == nullptr
            && RuleAs<CFlatParser::PrimaryExpressionContext>(parent) == nullptr)
        {
            if (parent->children.size() != 1) return 0;
        }
        cur = parent;
    }
    return 0;
}

// A tuple literal arm (`(N(5), 1)`, parentheses included) is a temporary: its elements own their values.
static bool IsTupleLiteralArmTree(antlr4::tree::ParseTree* node)
{
    for (auto* cur = node; cur != nullptr;)
    {
        if (RuleAs<CFlatParser::TupleExpressionContext>(cur) != nullptr) return true;
        auto* rule = TreeAs<antlr4::ParserRuleContext>(cur);
        if (rule == nullptr) return false;
        if (rule->children.size() == 1) { cur = rule->children.front(); continue; }
        auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(rule);
        if (primary == nullptr || primary->expression() == nullptr || primary->children.size() != 3)
            return false;
        cur = primary->expression();
    }
    return false;
}

// The outermost `?:` that ctx is an arm of, through parentheses and single-child rules (ctx itself
// when it is no arm). A condition operand is no arm.
static CFlatParser::ConditionalExpressionContext* OutermostArmJoin(
        CFlatParser::ConditionalExpressionContext* ctx)
{
    auto* top = ctx;
    antlr4::tree::ParseTree* from = ctx;
    for (antlr4::tree::ParseTree* p = ctx->parent; p != nullptr; from = p, p = p->parent)
    {
        auto* up = RuleAs<CFlatParser::ConditionalExpressionContext>(p);
        if (up != nullptr && up->expression() != nullptr && up->conditionalExpression() != nullptr)
        {
            if (from == up->children.front()) break;
            top = up;
            continue;
        }
        auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(p);
        const bool paren = primary != nullptr && primary->expression() == from
            && primary->children.size() == 3;
        if (p->children.size() != 1 && !paren) break;
    }
    return top;
}

// A raw owning LOCAL pointer arm reaching a `move` sink is an implicit consume of that local,
// like the bare argument. Fields, elements, borrows and explicit `move` arms keep the old path.
bool MainListener::CollectOwningLocalPointerArm(const LLVMBackend::TypedValue& shape,
        llvm::Value* value, llvm::Value* storage, llvm::BasicBlock* armBlock,
        antlr4::ParserRuleContext* armCtx, std::vector<LLVMBackend::ConditionalMoveSource>& out)
{
    if (storage == nullptr) storage = shape.receiverStorage;
    if (value == nullptr || storage == nullptr || armBlock == nullptr) return false;
    std::string sourceName = shape.sourceCallerName.get();
    if (sourceName.empty()) sourceName = Compiler()->FindVariableNameByStorage(storage);
    if (sourceName.empty() || !value->getType()->isPointerTy() || !shape.sourceFieldName.empty()
        || shape.sourceIsElementAccess || sourceName.find('.') != std::string::npos
        || shape.isExplicitMove || ArmIsExplicitMove(armCtx))
        return false;
    const auto* source = Compiler()->FindVariableByStorage(storage);
    if (source == nullptr || !source->TypeAndValue.Pointer || !Compiler()->IsVariableOwning(sourceName)
        || source->IsBorrowed || source->IsAliasBorrow || source->TypeAndValue.IsAlias)
        return false;
    out.push_back({ storage, value->getType(), armBlock, sourceName, std::string(), false, true });
    out.back().MoveParamSinkArgument = inCallArgument_;
    out.back().IsExplicitMove = shape.isExplicitMove;
    return true;
}

// A call-argument arm naming the active foreach element itself: a move sink takes it from its slot
// after every argument is evaluated, like the direct `sink(p)` does.
bool MainListener::CollectRangeElementArm(const LLVMBackend::TypedValue& shape,
        llvm::Value* value, llvm::Value* storage, llvm::BasicBlock* armBlock,
        std::vector<LLVMBackend::ConditionalMoveSource>& out)
{
    if (!inCallArgument_) return false;
    if (storage == nullptr) storage = shape.receiverStorage;
    if (value == nullptr || storage == nullptr || armBlock == nullptr
        || !value->getType()->isPointerTy() || !shape.sourceFieldName.empty()
        || shape.sourceIsElementAccess || shape.isExplicitMove)
        return false;
    const auto* source = Compiler()->FindVariableByStorage(storage);
    if (source == nullptr || !source->IsRangeForBorrow || !source->TypeAndValue.Pointer)
        return false;
    const auto* range = FindActiveRangeForVariable(*source);
    if (range == nullptr || range->elementStorage != storage) return false;
    out.push_back({ storage, value->getType(), armBlock, range->variableName, std::string(), false });
    out.back().MoveParamSinkArgument = true;
    return true;
}

bool MainListener::CollectBorrowedPointerArm(const LLVMBackend::TypedValue& shape,
        llvm::Value* value, llvm::Value* storage, llvm::BasicBlock* armBlock,
        std::vector<LLVMBackend::ConditionalMoveSource>& out)
{
    if (!inCallArgument_) return false;
    if (storage == nullptr) storage = shape.receiverStorage;
    std::string sourceName = shape.sourceCallerName.get();
    if (sourceName.empty() && storage != nullptr)
        sourceName = Compiler()->FindVariableNameByStorage(storage);
    if (sourceName.empty() && shape.hasSourceType)
        sourceName = shape.sourceType.get().VariableName;
    if (storage == nullptr && !sourceName.empty())
        storage = Compiler()->FindVariableStorage(sourceName).Storage;
    if (value == nullptr || storage == nullptr || armBlock == nullptr
        || !value->getType()->isPointerTy() || shape.sourceIsElementAccess)
        return false;
    if (sourceName.empty()) return false;
    const bool plainPointerSource = shape.hasSourceType && shape.sourceType.get().Pointer
        && !shape.sourceType.get().IsUnique && !shape.sourceType.get().IsArrayView;
    auto recordBorrowedArm = [&]() {
        const bool borrowedThisField = shape.sourceRootIsBorrowedThisField
            && !shape.sourceFieldName.empty();
        const std::string recordedName = borrowedThisField
            ? "this." + shape.sourceFieldName : sourceName;
        out.push_back({ storage, value->getType(), armBlock, recordedName,
            borrowedThisField ? std::string() : shape.sourceFieldName.get(), false });
        auto& recorded = out.back();
        recorded.MoveParamSinkArgument = true;
        recorded.BorrowedPointer = true;
        recorded.BorrowedOrigin = shape.sourceFieldName.empty() ? sourceName : std::string();
        if (borrowedThisField)
        {
            recorded.RootIsBorrowedThisField = true;
            recorded.ThisFieldPath = shape.sourceThisFieldPath;
        }
        recorded.IsExplicitMove = shape.isExplicitMove;
        return true;
    };
    if (!shape.sourceFieldName.empty() && plainPointerSource)
        return recordBorrowedArm();
    if (llvm::isa<llvm::GlobalVariable>(storage) && plainPointerSource)
    {
        const auto global = Compiler()->GetGlobalVariableNV(sourceName);
        if (global.Storage == storage && !global.IsOwning && !global.IsNewAllocated)
            return recordBorrowedArm();
        return false;
    }
    const auto* source = Compiler()->FindVariableByStorage(storage);
    if (source == nullptr || !source->TypeAndValue.Pointer
        || source->BorrowedThroughField || Compiler()->BorrowProofRetiredByRebind(*source))
        return false;
    const bool directBorrowParam = Compiler()->IsFunctionParameter(sourceName)
        && !Compiler()->IsVariableOwning(sourceName);
    const bool copiedBorrow = !source->BorrowedOrigin.empty()
        && Compiler()->IsFunctionParameter(source->BorrowedOrigin);
    // A plain copy of a live OWNING local (`P* view = n;`) still frees what the owner frees.
    const bool copiedOwningLocal = !directBorrowParam && !copiedBorrow
        && source->BorrowsOwningLocal && !source->BorrowedThroughField
        && Compiler()->OwningLocalCopyStillAliases(*source);
    if (Compiler()->IsVariableOwning(sourceName)) return false;
    if (copiedOwningLocal)
    {
        out.push_back({ storage, value->getType(), armBlock, sourceName, std::string(), false });
        auto& recorded = out.back();
        recorded.MoveParamSinkArgument = true;
        recorded.BorrowedPointer = true;
        recorded.BorrowedOrigin = source->RareFields.get().OwningLocalOrigin;
        recorded.BorrowedFromOwningLocal = true;
        recorded.IsExplicitMove = shape.isExplicitMove;
        return true;
    }
    if (!(source->IsBorrowed || source->IsAliasBorrow || source->TypeAndValue.IsAlias
          || directBorrowParam)
        || (!directBorrowParam && !copiedBorrow))
        return false;
    out.push_back({ storage, value->getType(), armBlock, sourceName, std::string(), false });
    auto& recorded = out.back();
    recorded.MoveParamSinkArgument = true;
    recorded.BorrowedPointer = true;
    recorded.BorrowedOrigin = directBorrowParam ? sourceName : source->BorrowedOrigin.get();
    recorded.IsExplicitMove = shape.isExplicitMove;
    return true;
}

/*
 * `c ? a : b` over two function values. An OVERLOADED name arm takes the one overload that binds
 * the other arm's signature (zero or several is refused). Two arms whose signatures provably differ
 * are refused here, once, so the declaration, assignment, argument, return and C-typedef consumers
 * all see the same error and the join never carries a signature. Arms with no known signature are
 * left alone.
 */
void MainListener::UnifyTernaryFunctionArms(antlr4::ParserRuleContext* ctx,
        antlr4::ParserRuleContext* trueArm, antlr4::ParserRuleContext* falseArm,
        llvm::Value*& trueValue, llvm::Value*& falseValue,
        LLVMBackend::TypedValue& trueShape, LLVMBackend::TypedValue& falseShape)
{
        auto* compiler = Compiler(ctx);
        auto armSignature = [&](antlr4::ParserRuleContext* arm, const LLVMBackend::TypedValue& shape,
                                LLVMBackend::TypeAndValue& out) {
            if (shape.hasSourceType && shape.sourceType.get().IsFunctionPointer
                && !shape.sourceType.get().Rare.get().FuncPtrReturnTypeName.empty())
            {
                out = shape.sourceType;
                return true;
            }
            return ResolveBareFunctionArmSignature(arm, out);
        };
        auto findOverloads = [&](const std::string& name) {
            const std::string qualified = compiler->ResolveQualifiedName(name);
            auto overloads = compiler->functionTable.find(qualified);
            if (overloads == compiler->functionTable.end() && qualified != name)
                overloads = compiler->functionTable.find(name);
            return overloads;
        };
        auto overloadedIdentifier = [&](antlr4::ParserRuleContext* arm)
                -> antlr4::tree::TerminalNode* {
            auto* identifier = BareGenericFunctionValueIdentifierInExpression(arm);
            if (identifier == nullptr) return nullptr;
            const std::string name = identifier->getText();
            if (LexicalLocalTypeShadowsValue(compiler, identifier, name)
                || NamesVisibleVariable(compiler, name, identifier->parent)) return nullptr;
            auto overloads = findOverloads(name);
            return overloads != compiler->functionTable.end() && overloads->second.size() > 1
                ? identifier : nullptr;
        };
        // The overload of `name` whose signature is `sig`: the unique match, else refused.
        auto pickOverload = [&](antlr4::ParserRuleContext* arm,
                                antlr4::tree::TerminalNode* identifier,
                                const LLVMBackend::TypeAndValue& sig) -> const LLVMBackend::FunctionSymbol* {
            const std::string name = identifier->getText();
            auto overloads = findOverloads(name);
            if (overloads == compiler->functionTable.end()) return nullptr;
            std::vector<const LLVMBackend::FunctionSymbol*> distinct;
            for (const auto& sym : overloads->second)
            {
                if (sym.IsMethod || sym.Variadic != sig.FuncPtrVariadic
                    || compiler->FuncPtrSignaturesProvablyDiffer(compiler->FuncPtrSigOfSymbol(sym), sig))
                    continue;
                // A C import and its hand-written CFlat declaration can register one symbol twice.
                const bool duplicate = std::any_of(distinct.begin(), distinct.end(), [&](const auto* prior) {
                    return (sym.Function != nullptr && sym.Function == prior->Function)
                        || (sym.Function == nullptr && prior->Function == nullptr
                            && sym.UniqueName == prior->UniqueName);
                });
                if (!duplicate) distinct.push_back(&sym);
            }
            if (distinct.size() == 1) return distinct.front();
            const size_t matches = distinct.size();
            LogErrorContext(arm, matches == 0
                ? std::format("no overload of '{}' has the signature '{}' of the other arm of the conditional expression",
                    name, compiler->FuncPtrSpellingOf(sig))
                : std::format("more than one overload of '{}' has the signature '{}' of the other arm of the conditional expression",
                    name, compiler->FuncPtrSpellingOf(sig)));
            return nullptr;
        };
        auto* trueOverloadedIdentifier = overloadedIdentifier(trueArm);
        auto* falseOverloadedIdentifier = overloadedIdentifier(falseArm);
        const bool trueOverloaded = trueOverloadedIdentifier != nullptr;
        const bool falseOverloaded = falseOverloadedIdentifier != nullptr;
        LLVMBackend::TypeAndValue trueSig;
        LLVMBackend::TypeAndValue falseSig;
        bool haveTrue = !trueOverloaded && armSignature(trueArm, trueShape, trueSig);
        bool haveFalse = !falseOverloaded && armSignature(falseArm, falseShape, falseSig);
        auto bindArm = [&](const LLVMBackend::FunctionSymbol& sym, llvm::Value*& value,
                           LLVMBackend::TypedValue& shape, LLVMBackend::TypeAndValue& sig) {
            sig = compiler->FuncPtrSigOfSymbol(sym);
            if (sym.Function != nullptr) value = sym.Function;
            shape.sourceType = sig;
            shape.sourceTypeName = sig.TypeName;
            shape.hasSourceType = true;
        };
        if (trueOverloaded && haveFalse)
        {
            if (const auto* sym = pickOverload(trueArm, trueOverloadedIdentifier, falseSig); sym != nullptr)
                {
                    bindArm(*sym, trueValue, trueShape, trueSig);
                    haveTrue = true;
                }
        }
        if (falseOverloaded && haveTrue)
        {
            if (const auto* sym = pickOverload(falseArm, falseOverloadedIdentifier, trueSig); sym != nullptr)
                {
                    bindArm(*sym, falseValue, falseShape, falseSig);
                    haveFalse = true;
                }
        }
        if (!haveTrue || !haveFalse) return;
        auto rejectExternCountArm = [&](llvm::Value*& value,
                const LLVMBackend::TypeAndValue& sig) {
            auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value);
            if (fn == nullptr) return false;
            const auto* sym = compiler->FindSymbolForFunction(fn);
            if (sym == nullptr || !compiler->RejectExternMoveCountFuncPtrBind(
                    sym->UniqueName, *sym, &sig))
                return false;
            value = nullptr;
            return true;
        };
        if (rejectExternCountArm(trueValue, trueSig)
            || rejectExternCountArm(falseValue, falseSig))
            return;
        if (compiler->FuncPtrSignaturesProvablyDiffer(trueSig, falseSig)
            || trueSig.FuncPtrVariadic != falseSig.FuncPtrVariadic)
        {
            LogErrorContext(ctx, std::format(
                "the arms of the conditional expression have different signatures '{}' and '{}'",
                compiler->FuncPtrSpellingOf(trueSig), compiler->FuncPtrSpellingOf(falseSig)));
        }
}

/*
 * A named function or thin function<> arm joining a closure arm is lifted into the closure form -
 * the widen a Lambda<> slot applies to the same value - so the join is closure to closure. Only when
 * both signatures are known and agree; otherwise the join is refused as before.
 */
bool MainListener::LiftTernaryFunctionArmToClosure(antlr4::ParserRuleContext* ctx,
        llvm::Value*& trueValue, llvm::Value*& falseValue,
        LLVMBackend::TypedValue& trueShape, LLVMBackend::TypedValue& falseShape,
        llvm::Value*& trueStorage, llvm::Value*& falseStorage,
        const std::function<void()>& atTrue, const std::function<void()>& atFalse)
{
        auto* compiler = Compiler(ctx);
        auto* closureTy = compiler->GetClosureFatPtrType();
        bool lifted = false;
        auto signatureOf = [](const LLVMBackend::TypedValue& shape) -> const LLVMBackend::TypeAndValue* {
            return shape.hasSourceType && shape.sourceType.get().IsFunctionPointer
                && !shape.sourceType.get().Rare.get().FuncPtrReturnTypeName.empty() ? &shape.sourceType.get() : nullptr;
        };
        auto liftArm = [&](llvm::Value*& arm, LLVMBackend::TypedValue& armShape,
                           const LLVMBackend::TypedValue& closureShape,
                           llvm::Value*& storage, llvm::Value*& otherStorage,
                           const std::function<void()>& atArm) {
            const LLVMBackend::TypeAndValue* closureSig = signatureOf(closureShape);
            if (closureSig == nullptr) return;
            LLVMBackend::TypeAndValue armSig;
            if (auto* fn = llvm::dyn_cast<llvm::Function>(arm))
            {
                const auto* symbol = compiler->FindSymbolForFunction(fn);
                if (symbol == nullptr || symbol->IsMethod) return;
                armSig = compiler->FuncPtrSigOfSymbol(*symbol);
            }
            else if (signatureOf(armShape) != nullptr && arm->getType()->isPointerTy()
                     && !arm->getType()->isStructTy())
            {
                armSig = armShape.sourceType;
            }
            else return;
            if (compiler->FuncPtrSignaturesProvablyDiffer(*closureSig, armSig)
                || closureSig->FuncPtrVariadic != armSig.FuncPtrVariadic)
                return;
            atArm();
            arm = compiler->WidenBareOrThinToClosureFat(arm, armSig);
            armShape.sourceType = *closureSig;
            armShape.sourceTypeName = closureSig->TypeName;
            armShape.hasSourceType = true;
            // The arm's storage slot has the function value's type, not the closure's: a storage
            // join would load a closure from it. The join is then a plain value join.
            storage = nullptr;
            otherStorage = nullptr;
            lifted = true;
        };
        const bool trueIsClosure = trueValue != nullptr && trueValue->getType() == closureTy;
        const bool falseIsClosure = falseValue != nullptr && falseValue->getType() == closureTy;
        if (trueIsClosure && !falseIsClosure && falseValue != nullptr)
            liftArm(falseValue, falseShape, trueShape, falseStorage, trueStorage, atFalse);
        else if (falseIsClosure && !trueIsClosure && trueValue != nullptr)
            liftArm(trueValue, trueShape, falseShape, trueStorage, falseStorage, atTrue);
        return lifted;
}

// A lambda literal that IS the whole arm, through single-child chains and plain parentheses.
// Shape probe only.
static bool IsSoleLambdaArm(antlr4::tree::ParseTree* node)
{
    while (node != nullptr)
    {
        if (RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr) return true;
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
            primary != nullptr && primary->expression() != nullptr && primary->children.size() == 3)
        {
            node = primary->expression();
            continue;
        }
        auto* ctx = TreeAs<antlr4::ParserRuleContext>(node);
        if (ctx == nullptr || ctx->children.size() != 1) return false;
        node = ctx->children[0];
    }
    return false;
}

// The signature a lambda-literal arm is parsed against: the enclosing slot when it names a function
// type, else the closure signature of the OTHER arm when that arm is already parsed.
static LLVMBackend::TypeAndValue TernaryLambdaArmHint(const LLVMBackend::TypeAndValue& slot,
    const LLVMBackend::TypedValue* other)
{
    if (slot.IsFunctionPointer || other == nullptr || !other->hasSourceType) return slot;
    if (other->sourceType.get().IsFunctionPointer && !other->sourceType.get().Pointer) return other->sourceType.get();
    return slot;
}

// An arm reads a container-owned element: the predicate the declaration and assignment paths apply to a
// named source, read off the arm's own type (a nested ?: arm carries it on its TypedValue).
static bool ArmBorrowsOwnedElement(LLVMBackend* compiler, const LLVMBackend::TypedValue& shape)
{
    if (shape.borrowsOwnedElement) return true;
    if (!shape.hasSourceType) return false;
    const auto& type = shape.sourceType.get();
    if (type.IsBorrowOfAliasElement) return true;
    return type.IsAlias && !type.IsMove && compiler->IsCoreUniqueType(type.TypeName);
}

// A `?:` / `??` join of two operands borrows an element when either operand does; the container
// is named by that operand (the first one when both do). The other operand may be a fresh `new`.
static void JoinElementBorrow(LLVMBackend* compiler, LLVMBackend::TypedValue& result,
    const LLVMBackend::TypedValue& first, const LLVMBackend::TypedValue& second)
{
    const bool firstElem = ArmBorrowsOwnedElement(compiler, first);
    if (!firstElem && !ArmBorrowsOwnedElement(compiler, second)) return;
    const auto& elem = firstElem ? first : second;
    result.borrowsOwnedElement = true;
    result.borrowedElementExternallyOwned = elem.borrowedElementExternallyOwned
        || (elem.hasSourceType && elem.sourceType.get().IsBorrowOfAliasElement);
    result.ownedElementContainer = elem.borrowsOwnedElement ? elem.ownedElementContainer.get()
        : !elem.sourceType.get().Rare.get().ParentVariableName.empty() ? elem.sourceType.get().Rare.get().ParentVariableName
        : elem.sourceCallerName.get();
}

// Const-ness of the object a move leaf moves (clang's cv of the final operand). Typed unevaluated,
// so the operand's own resolved type decides: a `->` takes the pointee, a `.` inherits the object's
// const and adds the member's, so a mutable pointer to a const N stays mutable, a const member
// under a mutable root is const, and implicit-this and global roots resolve the same way.
bool MainListener::MoveOperandConst(CFlatParser::MoveExpressionContext* mv) {
    if (mv == nullptr || mv->unaryExpression() == nullptr) return false;
    auto operand = EvaluateOperandTypeOnly([&]() {
        return ParseUnaryExpression(mv->unaryExpression(), ResultUse::Value);
    });
    if (!operand.HasValue) return false;
    const auto& type = operand.Type;
    return type.Pointer ? type.PointeeConst() : CxxTernaryArmConst(type);
}

// A member leaf that is not moved (`mkH(1).cd`) is const when its resolved type is: the join
// then copies from it (clang's composite is const). Typed unevaluated; a non-member leaf is no.
bool MainListener::MemberLeafConst(antlr4::tree::ParseTree* arm, bool anyLvalueLeaf) {
    bool memberAccess = false;
    std::function<void(antlr4::tree::ParseTree*)> findMemberAccess =
        [&](antlr4::tree::ParseTree* node) {
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
            postfix != nullptr && !postfix->memberNameToken().empty())
            memberAccess = true;
        for (auto* child : node->children)
            if (!memberAccess) findMemberAccess(child);
    };
    findMemberAccess(arm);
    if (!memberAccess && anyLvalueLeaf)
    {
        // A named or dereferenced leaf, through parentheses; 'default', literals and calls carry no
        // const of their own.
        antlr4::tree::ParseTree* node = arm;
        while (node != nullptr)
        {
            auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
            if (primary != nullptr && primary->expression() != nullptr
                && primary->children.size() == 3)
            {
                node = primary->expression();
                continue;
            }
            if (primary != nullptr)
            {
                memberAccess = primary->genericIdentifier() != nullptr;
                break;
            }
            if (auto* unaryNode = RuleAs<CFlatParser::UnaryExpressionContext>(node);
                unaryNode != nullptr && unaryNode->unaryOperator() != nullptr)
            {
                memberAccess = unaryNode->unaryOperator()->getText() == "*";
                break;
            }
            if (node->children.size() != 1) break;
            node = node->children[0];
        }
    }
    if (!memberAccess) return false;
    auto* unary = [&]() -> CFlatParser::UnaryExpressionContext* {
        auto* node = arm;
        while (node != nullptr)
        {
            if (auto* found = RuleAs<CFlatParser::UnaryExpressionContext>(node))
                return found;
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
                primary != nullptr && primary->expression() != nullptr
                && primary->children.size() == 3)
            {
                node = primary->expression();
                continue;
            }
            if (node->children.size() != 1) return nullptr;
            node = node->children[0];
        }
        return nullptr;
    }();
    if (unary == nullptr) return false;
    auto operand = EvaluateOperandTypeOnly([&]() {
        return ParseUnaryExpression(unary, ResultUse::Value);
    });
    return operand.HasValue && CxxTernaryArmConst(operand.Type);
}

// clang's composite of a move join is const when a move leaf is const (MoveOperandConst). The
// composite then binds no move ctor / move-assign.
bool MainListener::JoinMoveLeafConst(CFlatParser::ConditionalExpressionContext* ctx,
                                     bool inspectMemberLeaves, bool inspectNamedLeaves) {
    std::function<bool(antlr4::tree::ParseTree*)> directLeafConst =
        [&](antlr4::tree::ParseTree* arm) -> bool {
        if (SoleTernaryExpression(arm) != nullptr)
            return false;
        auto* mv = TopLevelMoveExpression(arm);
        if (mv == nullptr && (inspectMemberLeaves || inspectNamedLeaves))
            return MemberLeafConst(arm, inspectNamedLeaves);
        if (mv == nullptr || mv->unaryExpression() == nullptr) return false;
        return MoveOperandConst(mv);
    };
    auto joinHasDirectConstLeaf = [&](CFlatParser::ConditionalExpressionContext* join) {
        return join->expression() != nullptr && join->conditionalExpression() != nullptr
            && (directLeafConst(join->expression()->assignmentExpression())
                || directLeafConst(join->conditionalExpression()));
    };

    // Constness flows down each enclosing join; a nested arm is never inspected as a leaf.
    if (joinHasDirectConstLeaf(ctx)) return true;
    antlr4::tree::ParseTree* from = ctx;
    for (antlr4::tree::ParseTree* p = ctx->parent; p != nullptr; from = p, p = p->parent)
    {
        auto* up = RuleAs<CFlatParser::ConditionalExpressionContext>(p);
        if (up != nullptr && up->expression() != nullptr && up->conditionalExpression() != nullptr)
        {
            if (from == up->children.front()) break;
            if (joinHasDirectConstLeaf(up)) return true;
            continue;
        }
        auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(p);
        const bool paren = primary != nullptr && primary->expression() == from
            && primary->children.size() == 3;
        if (p->children.size() != 1 && !paren) break;
    }
    return false;
}

// The `?:` an arm is, looking through parentheses: `a ? X : (b ? Y : Z)` nests a claim on the
// declaration slot, which a plain operand (not a `?:`) must pass on rather than consume.

// True when `ctx` is the value of the brace `const char*` field at braceCharPtrRhs_: reached upward
// only through `?:` arms, parentheses and single-child wrappers. A call argument or any other
// operand stops the climb, so it keeps the owned join.
bool MainListener::IsBraceCharPtrValueChain(CFlatParser::ConditionalExpressionContext* ctx) const
{
        if (braceCharPtrRhs_ == nullptr || ctx == nullptr) return false;
        antlr4::tree::ParseTree* from = ctx;
        for (antlr4::tree::ParseTree* p = ctx->parent; p != nullptr; from = p, p = p->parent)
        {
            if (p == braceCharPtrRhs_) return true;
            if (auto* up = RuleAs<CFlatParser::ConditionalExpressionContext>(p); up != nullptr)
            {
                if (up->logicalOrExpression() == from) return false;   // a condition is not an arm
                continue;
            }
            auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(p);
            if (primary != nullptr && primary->expression() == from && primary->children.size() == 3)
                continue;
            if (p->children.size() != 1) return false;
        }
        return false;
}

LLVMBackend::TypedValue MainListener::ParseTernaryBranches(
        CFlatParser::ConditionalExpressionContext* ctx,
        const LLVMBackend::TypedValue& condTv,
        CFlatParser::ExpressionContext* expressionTrueCtx,
        CFlatParser::ConditionalExpressionContext* expressionFalseCtx, ResultUse use,
        const LLVMBackend::TypeAndValue& outerExpected, llvm::Value* cxxTernaryDeclDest,
        const std::string& cxxTernaryDeclType, bool collapseLvalueArms,
        bool collapseLvalueSink) {
        // STRARM: a brace `const char*` field reads the data pointers of this join's string arms.
        llvm::SaveAndRestore<bool> braceJoinScope(braceCharPtrJoin_, IsBraceCharPtrValueChain(ctx));
        // Each arm's owning-call state is snapshotted inside the body, before the other arm runs.
        int ownedCallArms = 0;
        // Tuple-literal arms take the declared tuple as their element destination, as a plain
        // literal does: `(unique O*, string) t = c ? (new O(), "a") : (nullptr, "b");`.
        std::optional<DeclExpectedTypeScope> tupleArmScope;
        if (!inCallArgument_ && !outerExpected.Pointer && !outerExpected.IsArrayView
            && !outerExpected.TypeName.empty()
            && MangledBase(Compiler(ctx)->ResolveTypeAlias(outerExpected.TypeName)) == "tuple"
            && ConditionalTupleHasLiteralArms(ctx))
            tupleArmScope.emplace(&declExpectedType, outerExpected);
        auto joined = ParseTernaryBranchesBody(ctx, condTv, expressionTrueCtx, expressionFalseCtx,
            use, outerExpected, cxxTernaryDeclDest, cxxTernaryDeclType, collapseLvalueArms,
            collapseLvalueSink, ownedCallArms);
        joined.ownedCallArms = ownedCallArms;
        if (auto* tested = std::exchange(testedOwnerJoin_, nullptr); tested != nullptr && tested == joined.value)
        {
            AdoptHeldJoinArms(tested);
            HoldJoinedOwner(tested);
        }
        Compiler(ctx)->lastTernaryJoinValue = joined.value;
        Compiler(ctx)->lastTernaryJoinArms = ownedCallArms;
        Compiler(ctx)->lastTernaryJoinShape = joined;
        return joined;
}

/*
 * MVMIX: a same-class C++ `?:` whose join is a prvalue (mixed lvalue / xvalue arms, or a prvalue arm)
 * builds its holder temporary in `slot` ([expr.cond] copy / move), then yields that temporary as a
 * prvalue the consumer converts. The enclosing declaration claim stays unconsumed.
 */
LLVMBackend::TypedValue MainListener::ParseHolderJoinTemp(
        CFlatParser::ConditionalExpressionContext* ctx,
        const LLVMBackend::TypedValue& condTv,
        CFlatParser::ExpressionContext* expressionTrueCtx,
        CFlatParser::ConditionalExpressionContext* expressionFalseCtx, ResultUse use,
        const LLVMBackend::TypeAndValue& outerExpected, llvm::Value* slot,
        const std::string& holderClass, bool collapseLvalueArms, bool collapseLvalueSink) {
        auto* compiler = Compiler(ctx);
        const bool savedConsumed = compiler->pendingCxxTernaryDeclConsumed_;
        const bool savedFailed = compiler->pendingCxxTernaryDeclFailed_;
        compiler->pendingCxxTernaryDeclConsumed_ = false;
        compiler->pendingCxxTernaryDeclFailed_ = false;
        auto joined = ParseTernaryBranches(ctx, condTv, expressionTrueCtx, expressionFalseCtx,
            use, outerExpected, slot, holderClass, collapseLvalueArms, collapseLvalueSink);
        const bool built = compiler->pendingCxxTernaryDeclConsumed_ && !compiler->pendingCxxTernaryDeclFailed_;
        compiler->pendingCxxTernaryDeclConsumed_ = savedConsumed;
        compiler->pendingCxxTernaryDeclFailed_ = savedFailed || !built;
        // A failed holder build leaves the consumer's own refusal to report it.
        if (!built) return {};
        if (joined.value != nullptr && joined.storage == slot && joined.isRvalue)
            return joined;
        auto* type = compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = holderClass });
        auto* value = compiler->CreateLoad(type, slot);
        compiler->RegisterOwnedStructTemp(slot, holderClass);
        compiler->lastCxxRetTemp_ = slot;
        compiler->lastCxxRetValue_ = value;
        LLVMBackend::TypedValue result{ value, false };
        result.isRvalue = true;
        result.storage = slot;
        result.sourceType.mut().TypeName = holderClass;
        result.hasSourceType = true;
        return result;
}

// MVMIX: every bare `move x` leaf of a holder join may have been moved from (either arm can run).
void MainListener::MarkHolderJoinMoveLeaves(antlr4::tree::ParseTree* node)
{
        if (auto* nested = ArmTernaryThroughParens(node))
        {
            if (nested->expression() != nullptr) MarkHolderJoinMoveLeaves(nested->expression());
            if (nested->conditionalExpression() != nullptr)
                MarkHolderJoinMoveLeaves(nested->conditionalExpression());
            return;
        }
        auto* move = TopLevelMoveExpression(node);
        if (move == nullptr || move->unaryExpression() == nullptr) return;
        auto* compiler = Compiler(move);
        auto* bare = BareIdentifierInExpression(move->unaryExpression());
        if (bare != nullptr && compiler->FindLiveNamedVariable(bare->getText()) != nullptr)
            compiler->MarkVariableMoved(bare->getText());
}

LLVMBackend::TypedValue MainListener::ParseTernaryBranchesBody(
        CFlatParser::ConditionalExpressionContext* ctx,
        const LLVMBackend::TypedValue& condTv,
        CFlatParser::ExpressionContext* expressionTrueCtx,
        CFlatParser::ConditionalExpressionContext* expressionFalseCtx, ResultUse use,
        const LLVMBackend::TypeAndValue& outerExpected, llvm::Value* cxxTernaryDeclDest,
        const std::string& cxxTernaryDeclType, bool collapseLvalueArms,
        bool collapseLvalueSink, int& ownedCallArms) {
        auto* compiler = Compiler(ctx);
        auto convertClassArmToPointer = [&](LLVMBackend::TypeAndValue& armType,
                                            llvm::Value*& value, llvm::Value*& storage,
                                            LLVMBackend::TypedValue& shape,
                                            llvm::BasicBlock*& endBlock, bool isRvalue,
                                            bool& isAlias,
                                            const LLVMBackend::TypeAndValue& pointerResultType) {
            if (armType.Pointer || armType.IsCxxNullptrT) return true;
            if (endBlock == nullptr || (value == nullptr && storage == nullptr)) return false;
            auto savedIP = compiler->builder->saveIP();
            compiler->builder->SetInsertPoint(endBlock);
            LLVMBackend::NamedVariable arm;
            arm.Primary = value;
            arm.Storage = storage;
            arm.BaseType = value != nullptr ? value->getType() : compiler->GetType(armType);
            arm.TypeAndValue = armType;
            arm.IsRvalue = isRvalue;
            if (!compiler->ApplyCxxConversionOperator(
                    arm, pointerResultType, /*allowExplicit*/ false))
            {
                compiler->builder->restoreIP(savedIP);
                return false;
            }
            value = arm.Primary;
            storage = arm.Storage;
            armType = pointerResultType;
            shape.value = value;
            shape.storage = storage;
            shape.receiverStorage = storage;
            shape.sourceType = pointerResultType;
            shape.sourceTypeName = pointerResultType.TypeName;
            shape.hasSourceType = true;
            shape.isRvalue = true;
            shape.isAlias = false;
            isAlias = false;
            endBlock = compiler->builder->GetInsertBlock();
            compiler->builder->restoreIP(savedIP);
            return value != nullptr && value->getType()->isPointerTy();
        };
        const bool uniquePointerDestination =
            (outerExpected.IsUnique && outerExpected.Pointer && !outerExpected.ElemPointer
                && !outerExpected.IsArrayView)
            || (compiler->IsCoreUniqueType(outerExpected.TypeName)
                && !outerExpected.Pointer && !outerExpected.IsArrayView
                && !compiler->IsInterfaceType(MangledGenericArgument(
                    *compiler, outerExpected.TypeName)));
        auto trackGlobalUniquePointerArm = [&](llvm::Value* value, llvm::Value* storage,
                                                const LLVMBackend::TypedValue& shape) {
            if (!uniquePointerDestination || value == nullptr || storage == nullptr
                || !shape.hasSourceType || !shape.sourceType.get().IsUnique
                || !shape.sourceType.get().Pointer || shape.isExplicitMove
                || !llvm::isa<llvm::GlobalVariable>(storage))
                return;
            LLVMBackend::NamedVariable source;
            source.Primary = value;
            source.Storage = storage;
            source.BaseType = value->getType();
            source.CallerName = compiler->FindVariableNameByStorage(storage);
            source.TypeAndValue = shape.sourceType;
            source.TypeAndValue.IsMove = false;
            source.IsOwning = true;
            compiler->RegisterUniqueFieldRead(value, storage, {}, source);
        };
        auto isFunctionValueDestination = [&](const LLVMBackend::TypeAndValue& destination) {
            if (!destination.Rare.get().FuncPtrReturnTypeName.empty()) return true;
            if (destination.Pointer) return false;
            const auto* encoded = compiler->GetEncodedClosureType(destination.TypeName);
            return encoded != nullptr && !encoded->Rare.get().FuncPtrReturnTypeName.empty();
        };
        const bool functionValueDestination = isFunctionValueDestination(outerExpected);
        // A nested `?:` arm of a discarded conditional is still an operand of the outer one: it
        // keeps its value (type, category, storage) for the outer join; only the whole result is discarded.
        struct NestedLeafScope
        {
            std::vector<antlr4::misc::Interval>& leaves;
            std::vector<antlr4::ParserRuleContext*>& arms;
            size_t leafMark;
            size_t armMark;
            ~NestedLeafScope() { leaves.resize(leafMark); arms.resize(armMark); }
        } nestedLeafScope{ discardedNestedArmLeaves_, discardedNestedArms_,
                           discardedNestedArmLeaves_.size(), discardedNestedArms_.size() };
        auto nestedArmUse = [&](antlr4::tree::ParseTree* arm) {
            if (use != ResultUse::Discard || ArmTernaryThroughParens(arm) == nullptr) return use;
            auto collect = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
                if (auto* nested = ArmTernaryThroughParens(node))
                {
                    discardedNestedArms_.push_back(nested);
                    self(self, nested->expression());
                    self(self, nested->conditionalExpression());
                    return;
                }
                auto* leaf = TreeAs<antlr4::ParserRuleContext>(node);
                while (leaf != nullptr)
                {
                    if (leaf->children.size() == 1)
                        leaf = TreeAs<antlr4::ParserRuleContext>(leaf->children[0]);
                    else if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(leaf);
                             primary != nullptr && primary->expression() != nullptr
                             && primary->LeftParen() != nullptr)
                        leaf = primary->expression();
                    else
                        break;
                }
                if (leaf != nullptr) discardedNestedArmLeaves_.push_back(leaf->getSourceInterval());
            };
            collect(collect, arm);
            return ResultUse::Value;
        };
        auto parseFunctionDestinationConditionalArm = [&](
                CFlatParser::ConditionalExpressionContext* arm,
                const LLVMBackend::TypeAndValue& destination) {
            LLVMBackend::ConstantDeadArmScope deadArm(Compiler(arm), TernaryArmNotTaken(Compiler(arm), arm, false));
            if (isFunctionValueDestination(destination))
                if (auto* identifier = BareGenericFunctionValueIdentifierInExpression(arm))
                {
                    auto named = ParseIdentifier(identifier);
                    return TypedValueOfNamedOperand(named, arm);
                }
            if (auto* move = TopLevelMoveExpression(arm))
                return ParseTernaryMoveArm(move, arm);
            auto value = ParseConditionalExpression(arm, nestedArmUse(arm));
            CarryNestedTernaryBorrow(compiler, value);
            if (isFunctionValueDestination(destination) && value.value != nullptr
                && value.value->getType()->isPointerTy()
                && compiler->IsNullFunctionSlotJoin(value.value))
                value.value = llvm::ConstantPointerNull::get(
                    llvm::cast<llvm::PointerType>(value.value->getType()));
            return value;
        };
        const bool deferredNewCxxTernarySlot = ctx == newCxxTernaryElisionCandidate_
            && newCxxTernaryElisionDest_ != nullptr && !newCxxTernaryElisionType_.empty();
        const bool autoDeclTernary = std::exchange(autoDeclTernaryActive_, false)
            || deferredNewCxxTernarySlot;
        LLVMBackend::TypeAndValue pointerJoinDest;
        if (outerExpected.Pointer && compiler->IsCxxRecord(outerExpected.TypeName)
            && !inCallArgument_)
            pointerJoinDest = outerExpected;
        auto adjustCxxPointerArm = [&](llvm::Value*& value,
                                       const LLVMBackend::TypeAndValue* sourceOverride = nullptr) {
            if (value == nullptr || !pointerJoinDest.Pointer || !value->getType()->isPointerTy())
                return;
            if (compiler->builder->GetInsertBlock() == nullptr) return;
            auto source = sourceOverride != nullptr ? *sourceOverride : InferTernaryArmType(value);
            if (!source.Pointer || !compiler->IsCxxRecord(source.TypeName)) return;
            value = compiler->AdjustCxxPointerForStore(
                pointerJoinDest, source, value, "conditional expression");
        };
        const bool moveInterfaceReturn = compiler->currentFunctionReturnsOwned
            && compiler->currentFunctionReturnTV.IsInterface;
        std::string deferredPointerJoinDiagnostic;

        // A declaration of a nontrivial C++ class owns the destination slot; each ternary arm is
        // a possible producer, so the caller claims the state before parsing the condition.
        const bool cxxTernaryDecl = cxxTernaryDeclDest != nullptr
            && !cxxTernaryDeclType.empty();
        size_t cxxTernaryDeclArmsMoved = 0;
        size_t cxxTernaryDeclFreshArms = 0;  // arms built from a temporary, not copied from a place
        size_t cxxTernaryDeclScalarArms = 0;
        bool cxxTernaryDeclFailed = false;
        bool nestedArmDeclFailed = false;  // a nested arm already failed (and reported)
        bool trueCxxTernaryDeclDeferred = false;
        bool falseCxxTernaryDeclDeferred = false;
        bool trueCxxTernaryDeclBuilt = false;
        bool falseCxxTernaryDeclBuilt = false;
        if (condTv.value == nullptr)
        {
            if (cxxTernaryDecl) compiler->pendingCxxTernaryDeclFailed_ = true;
            return {};
        }

        // Value category of a derived class arm slicing into a declared base (clang's join rule).
        enum class DerivedArmCat { None, Lvalue, Xvalue, Prvalue };
        struct DerivedArmState
        {
            DerivedArmCat cat = DerivedArmCat::None;
            std::string typeName;
            bool deferred = false;
            llvm::Value* value = nullptr;
            llvm::Value* storage = nullptr;
        };
        DerivedArmState trueDerived;
        DerivedArmState falseDerived;
        bool trueBonded = false;
        bool falseBonded = false;
        std::vector<std::string> ternaryBondedSources;
        auto collectBondedSources = [&](bool bonded) {
            if (!bonded) return;
            for (const auto& source : compiler->lastCallBondedSources)
                if (std::find(ternaryBondedSources.begin(), ternaryBondedSources.end(), source)
                    == ternaryBondedSources.end())
                    ternaryBondedSources.push_back(source);
        };
        auto collectBondedStorage = [&](bool& bonded, llvm::Value* storage) {
            auto* named = compiler->FindStackVariableByStorage(storage);
            if (named == nullptr || !named->IsBonded) return;
            bonded = true;
            for (const auto& source : named->RareFields.get().BondedSources)
                if (std::find(ternaryBondedSources.begin(), ternaryBondedSources.end(), source)
                    == ternaryBondedSources.end())
                    ternaryBondedSources.push_back(source);
        };
        // Both arms explicit moves, parentheses included (`c ? (move a) : move b`): the shape only.
        auto armIsMove = [](antlr4::tree::ParseTree* node) {
            while (node != nullptr)
            {
                if (RuleAs<CFlatParser::MoveExpressionContext>(node) != nullptr) return true;
                auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
                if (primary != nullptr && primary->expression() != nullptr
                    && primary->children.size() == 3)
                {
                    node = primary->expression();
                    continue;
                }
                if (node->children.size() != 1) return false;
                node = node->children[0];
            }
            return false;
        };
        const bool trueExplicitMove = expressionTrueCtx != nullptr
            && armIsMove(expressionTrueCtx->assignmentExpression());
        const bool falseExplicitMove = expressionFalseCtx != nullptr
            && armIsMove(expressionFalseCtx);
        /*
         * A moved arm whose bytes nothing consumes keeps them in its source: the operand of
         * `(c ? move a : move b).x` (read in place through the storage join) and a discarded
         * `c ? move a : move b;`. A discarded mixed join is a prvalue, so its moved bytes are
         * destroyed like the C++ temporary. The source is re-armed either way.
         */
        // A (parenthesised) `?:` whose arms all move counts as a moved arm here, recursively.
        std::function<bool(antlr4::tree::ParseTree*)> armAllMoves =
            [&](antlr4::tree::ParseTree* node) -> bool {
            while (node != nullptr)
            {
                if (RuleAs<CFlatParser::MoveExpressionContext>(node) != nullptr) return true;
                if (auto* cond = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
                    cond != nullptr && cond->expression() != nullptr
                    && cond->conditionalExpression() != nullptr)
                    return armAllMoves(cond->expression())
                        && armAllMoves(cond->conditionalExpression());
                auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
                if (primary != nullptr && primary->expression() != nullptr
                    && primary->children.size() == 3)
                {
                    node = primary->expression();
                    continue;
                }
                if (node->children.size() != 1) return false;
                node = node->children[0];
            }
            return false;
        };
        const bool trueKeepMove = trueExplicitMove
            || (expressionTrueCtx != nullptr && armAllMoves(expressionTrueCtx));
        const bool falseKeepMove = falseExplicitMove
            || (expressionFalseCtx != nullptr && armAllMoves(expressionFalseCtx));
        const bool keepBothMoved = trueKeepMove && falseKeepMove;
        const bool movedReceiverArms = keepBothMoved && IsParenMemberReceiver(ctx);
        // Re-arms the source behind `storage`; a nested join's sources in their own arm blocks.
        std::function<void(llvm::Value*)> rearmMovedSource = [&](llvm::Value* storage) {
            auto* join = llvm::dyn_cast<llvm::PHINode>(storage);
            if (join == nullptr)
            {
                compiler->MarkStorageNotExplicitlyMovedNull(storage);
                return;
            }
            const auto savedIP = compiler->builder->saveIP();
            for (unsigned i = 0; i < join->getNumIncomingValues(); ++i)
                if (auto* term = cflat_llvm::GetTerminatorOrNull(join->getIncomingBlock(i)))
                {
                    compiler->builder->SetInsertPoint(term);
                    rearmMovedSource(join->getIncomingValue(i));
                }
            compiler->builder->restoreIP(savedIP);
        };
        // clang's composite is const when a leaf is const (`c ? mkDCF(1).cd : D(2)`): a derived
        // arm of such a join copies, never moves. Read once, from the source shape.
        std::optional<bool> derivedJoinConstMemo;
        auto derivedJoinConst = [&]() {
            if (!derivedJoinConstMemo)
                derivedJoinConstMemo = JoinMoveLeafConst(ctx, /*inspectMemberLeaves*/ true);
            return *derivedJoinConstMemo;
        };
        // A const lvalue leaf (`k ? move a : c`, c const) makes clang's composite const too: it copies.
        std::optional<bool> lvalueJoinConstMemo;
        auto lvalueJoinConst = [&]() {
            if (!lvalueJoinConstMemo)
                lvalueJoinConstMemo = JoinMoveLeafConst(ctx, /*inspectMemberLeaves*/ true,
                    /*inspectNamedLeaves*/ true);
            return *lvalueJoinConstMemo;
        };
        // A discarded mixed join of a lowered CFlat struct or an imported class is a prvalue: clang
        // materializes the temporary from the selected arm, then destroys it at the statement end.
        // Leaf moves of an arm, through nested `?:`: bit 0 a moved leaf, bit 1 an unmoved one.
        std::function<int(antlr4::tree::ParseTree*)> armMoveLeaves =
            [&](antlr4::tree::ParseTree* node) -> int {
            if (auto* nested = ArmTernaryThroughParens(node); nested != nullptr
                && nested->expression() != nullptr && nested->conditionalExpression() != nullptr)
                return armMoveLeaves(nested->expression()) | armMoveLeaves(nested->conditionalExpression());
            return armIsMove(node) ? 1 : 2;
        };
        UnevaluatedOperandType trueArmCallType, falseArmCallType;
        bool hasTrueArmCallType = false, hasFalseArmCallType = false;
        std::unordered_set<antlr4::tree::ParseTree*> voidCallArms;
        auto armCallCategory = [&](antlr4::tree::ParseTree* node) {
            auto* postfix = SolePostfixExpressionShape(node);
            if (postfix == nullptr || !PostfixExpressionEndsInCall(postfix)) return 2;
            auto resolvedCategory = [&](const std::function<LLVMBackend::NamedVariable()>& emit) {
                const auto operand = EvaluateOperandTypeOnly(emit);
                if (node == expressionTrueCtx)
                {
                    trueArmCallType = operand;
                    hasTrueArmCallType = true;
                }
                if (node == expressionFalseCtx)
                {
                    falseArmCallType = operand;
                    hasFalseArmCallType = true;
                }
                if (operand.Type.TypeName.empty()
                    || compiler->ResolveTypeAlias(operand.Type.TypeName) == "void")
                {
                    voidCallArms.insert(node);
                    return 2;
                }
                if (operand.Type.IsRvalueRef && operand.IsRvalue) return 1;
                return operand.IsRvalue ? 4 : 2;
            };
            if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(node);
                expression != nullptr && expression->assignmentExpression() != nullptr)
                return resolvedCategory([&]() {
                    return ParseAssignmentExpressionNamed(expression->assignmentExpression(),
                        ResultUse::Discard);
                });
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
                return resolvedCategory([&]() {
                    auto value = ParseConditionalExpression(conditional, ResultUse::Discard);
                    LLVMBackend::NamedVariable named;
                    named.Primary = value.value;
                    named.Storage = value.storage;
                    named.TypeAndValue = value.hasSourceType ? value.sourceType.get()
                        : InferTernaryArmType(value.value);
                    named.IsRvalue = value.isRvalue;
                    named.IsExplicitMove = value.isExplicitMove;
                    return named;
                });
            return 2;
        };
        std::function<int(antlr4::tree::ParseTree*)> armValueCategories =
            [&](antlr4::tree::ParseTree* node) -> int {
            if (auto* nested = ArmTernaryThroughParens(node); nested != nullptr
                && nested->expression() != nullptr && nested->conditionalExpression() != nullptr)
                return armValueCategories(nested->expression())
                    | armValueCategories(nested->conditionalExpression());
            if (armIsMove(node)) return 1;
            return armCallCategory(node);
        };
        auto armHasVoidCall = [&](antlr4::tree::ParseTree* node) {
            std::function<bool(antlr4::tree::ParseTree*)> visit =
                [&](antlr4::tree::ParseTree* current) {
                if (current == nullptr) return false;
                if (voidCallArms.contains(current)) return true;
                for (auto* child : current->children)
                    if (visit(child)) return true;
                return false;
            };
            return visit(node);
        };
        auto sameDirectClassType = [&]() {
            auto armType = [&](antlr4::tree::ParseTree* node,
                               const UnevaluatedOperandType& callType, bool hasCallType) {
                if (hasCallType) return callType;
                if (auto* nested = ArmTernaryThroughParens(node); nested != nullptr)
                    node = nested;
                if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(node);
                    expression != nullptr && expression->assignmentExpression() != nullptr)
                    return EvaluateOperandTypeOnly([&]() {
                        return ParseAssignmentExpressionNamed(expression->assignmentExpression(),
                            ResultUse::Discard);
                    });
                if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
                {
                    // Use discarded context for CFlat's nested void joins; other joins need a value type.
                    return EvaluateOperandTypeOnly([&]() {
                        const auto nestedUse = armHasVoidCall(conditional)
                            ? ResultUse::Discard : ResultUse::Value;
                        auto value = ParseConditionalExpression(conditional, nestedUse);
                        LLVMBackend::NamedVariable named;
                        named.Primary = value.value;
                        named.Storage = value.storage;
                        named.TypeAndValue = value.hasSourceType ? value.sourceType.get()
                            : InferTernaryArmType(value.value);
                        named.IsRvalue = value.isRvalue;
                        named.IsExplicitMove = value.isExplicitMove;
                        return named;
                    });
                }
                return UnevaluatedOperandType{};
            };
            const auto trueType = armType(expressionTrueCtx, trueArmCallType, hasTrueArmCallType);
            const auto falseType = armType(expressionFalseCtx, falseArmCallType, hasFalseArmCallType);
            const auto& lhs = trueType.Type;
            const auto& rhs = falseType.Type;
            const auto hasIncompatiblePointerShape = [](const LLVMBackend::TypeAndValue& type) {
                const bool reference = type.IsAlias || type.IsRvalueRef || type.IsCxxRef();
                return type.IsCxxRefToPointer || (type.Pointer && !reference)
                    || (type.PointerDepth != 0 && !reference);
            };
            if (lhs.TypeName.empty() || rhs.TypeName.empty()
                || hasIncompatiblePointerShape(lhs) || hasIncompatiblePointerShape(rhs)
                || compiler->ResolveTypeAlias(lhs.TypeName) != compiler->ResolveTypeAlias(rhs.TypeName))
                return false;
            const auto& typeName = compiler->ResolveTypeAlias(lhs.TypeName);
            return compiler->IsForeignNontrivialCxxClass(typeName)
                || compiler->IsDataStructure(typeName);
        };
        // Differing arm categories form a prvalue even when neither arm spells `move`.
        bool discardedPrvalueJoin = use == ResultUse::Discard && expressionTrueCtx != nullptr
            && expressionFalseCtx != nullptr
            && (armMoveLeaves(expressionTrueCtx) | armMoveLeaves(expressionFalseCtx)) == 3;
        if (use == ResultUse::Discard && expressionTrueCtx != nullptr && expressionFalseCtx != nullptr
            && !discardedPrvalueJoin
            && (armMoveLeaves(expressionTrueCtx) | armMoveLeaves(expressionFalseCtx)) == 2)
        {
            const int categories = armValueCategories(expressionTrueCtx)
                | armValueCategories(expressionFalseCtx);
            discardedPrvalueJoin = categories != 1 && categories != 2 && categories != 4
                && sameDirectClassType();
        }
        /*
         * The i1 "selected leaf was moved" of a nested arm's storage join (incoming 0 = true arm),
         * emitted beside each join PHI. Null when a leaf is neither a move nor an lvalue: a
         * prvalue leaf owns its own temporary.
         */
        std::function<llvm::Value*(antlr4::tree::ParseTree*, llvm::Value*, const LLVMBackend::OwnedTempMark&)>
            nestedLeafMoved = [&](antlr4::tree::ParseTree* arm, llvm::Value* storage,
                                  const LLVMBackend::OwnedTempMark& armMark) -> llvm::Value* {
            if (storage == nullptr || !storage->getType()->isPointerTy()) return nullptr;
            auto* nested = ArmTernaryThroughParens(arm);
            auto* phi = llvm::dyn_cast<llvm::PHINode>(storage);
            if (nested == nullptr)
            {
                if (phi != nullptr) return nullptr;
                if (armIsMove(arm)) return compiler->builder->getTrue();
                const llvm::Value* root = storage->stripInBoundsOffsets();
                if (compiler->FindVariableByStorage(root) == nullptr
                    && compiler->IsOwnedStructTempSince(armMark, const_cast<llvm::Value*>(root)))
                    return nullptr;
                return compiler->builder->getFalse();
            }
            if (phi == nullptr || phi->getNumIncomingValues() != 2 || nested->expression() == nullptr
                || nested->conditionalExpression() == nullptr)
                return nullptr;
            auto* t = nestedLeafMoved(nested->expression(), phi->getIncomingValue(0), armMark);
            auto* f = nestedLeafMoved(nested->conditionalExpression(), phi->getIncomingValue(1), armMark);
            if (t == nullptr || f == nullptr) return nullptr;
            if (t == f) return t;
            const auto savedIP = compiler->builder->saveIP();
            compiler->builder->SetInsertPoint(phi);
            auto* moved = compiler->builder->CreatePHI(compiler->builder->getInt1Ty(), 2, "discard_leaf_moved");
            moved->addIncoming(t, phi->getIncomingBlock(0));
            moved->addIncoming(f, phi->getIncomingBlock(1));
            compiler->builder->restoreIP(savedIP);
            return moved;
        };
        auto discardLoweredArm = [&](bool explicitMove, bool armIsRvalueRef,
                                     llvm::Value* value, llvm::Value* storage,
                                     const std::string& sourceTypeName, bool armIsRvalue,
                                     const LLVMBackend::OwnedTempMark& armMark,
                                     antlr4::tree::ParseTree* armCtx) {
            llvm::Value* sourceStorage = storage;
            if (sourceStorage == nullptr && armIsRvalueRef
                && value != nullptr && value->getType()->isPointerTy())
                sourceStorage = value;
            if (!discardedPrvalueJoin || keepBothMoved
                || sourceStorage == nullptr || !sourceStorage->getType()->isPointerTy())
                return false;
            const bool nestedArm = llvm::isa<llvm::PHINode>(sourceStorage)
                && ArmTernaryThroughParens(armCtx) != nullptr;
            if (llvm::isa<llvm::PHINode>(sourceStorage) && !nestedArm) return false;
            // A discarded lvalue (or imported-class move) arm is not loaded: use the parsed type.
            auto* st = llvm::dyn_cast_or_null<llvm::StructType>(value != nullptr
                ? value->getType() : nullptr);
            if (st == nullptr && !sourceTypeName.empty())
                st = llvm::dyn_cast_or_null<llvm::StructType>(
                    compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = sourceTypeName }));
            if (st == nullptr || !st->hasName()) return false;
            const std::string typeName = st->getName().str();
            // Imported only: a CFlat-declared [cpp] struct's moved arm is restored and moved like a
            // lowered struct's; its copy is deleted, so an unmoved arm keeps the path below.
            const bool foreignClass = compiler->IsForeignNontrivialCxxClass(typeName)
                && !compiler->IsCppStructName(typeName);
            const bool movedCppStruct = explicitMove && value != nullptr
                && compiler->IsCppStructName(typeName) && compiler->NeedsCxxLoweringType(typeName);
            if (!foreignClass && !movedCppStruct && (!compiler->IsLoweredCFlatOnlyStruct(typeName)
                    || (explicitMove && value == nullptr)))
                return false;
            if (nestedArm && !foreignClass) return false;
            if (nestedArm)
            {
                // A nested join selects the leaf at run time: move or copy as that leaf was written.
                auto* moved = nestedLeafMoved(armCtx, sourceStorage, armMark);
                if (moved == nullptr) return false;
                auto* temp = compiler->AllocaAtEntry(st, nullptr, "discardtemp");
                const bool joinConst = lvalueJoinConst();
                auto construct = [&](bool useMove) {
                    return compiler->EmitCxxCopyOrMoveConstruct(typeName, temp, sourceStorage,
                        useMove && !joinConst, "into a conditional expression",
                        /*displayTypeName*/ std::string(), /*constSource*/ joinConst);
                };
                bool built = false;
                if (auto* known = llvm::dyn_cast<llvm::ConstantInt>(moved))
                    built = construct(known->isOne());
                else
                {
                    auto* fn = compiler->builder->GetInsertBlock()->getParent();
                    auto* moveBB = llvm::BasicBlock::Create(*compiler->context, "discard_leaf_move", fn);
                    auto* copyBB = llvm::BasicBlock::Create(*compiler->context, "discard_leaf_copy", fn);
                    auto* doneBB = llvm::BasicBlock::Create(*compiler->context, "discard_leaf_done", fn);
                    compiler->builder->CreateCondBr(moved, moveBB, copyBB);
                    compiler->SwitchToBlock(moveBB);
                    built = construct(true);
                    compiler->CreateJump(doneBB);
                    compiler->SwitchToBlock(copyBB);
                    built = construct(false) && built;
                    compiler->CreateJump(doneBB);
                    compiler->SwitchToBlock(doneBB);
                }
                if (built) compiler->RegisterOwnedStructTemp(temp, typeName);
                return true;
            }
            const llvm::Value* root = sourceStorage->stripInBoundsOffsets();
            // An unmoved lvalue arm (variable, field, `*p`, element) is copied; a prvalue arm already
            // owns its temporary.
            if (!explicitMove && !armIsRvalueRef
                && compiler->FindVariableByStorage(root) == nullptr
                && (armIsRvalue || compiler->IsProducedTempValue(value)
                    || compiler->IsOwnedStructTempSince(armMark, const_cast<llvm::Value*>(root))))
                return false;
            auto* temp = compiler->AllocaAtEntry(st, nullptr, "discardtemp");
            if (foreignClass)
            {
                // An imported class is never zeroed by `move`: construct from the source in place.
                const bool joinConst = lvalueJoinConst();
                if (compiler->EmitCxxCopyOrMoveConstruct(typeName, temp, sourceStorage,
                        /*useMove*/ (explicitMove || armIsRvalueRef) && !joinConst,
                        "into a conditional expression",
                        /*displayTypeName*/ std::string(), /*constSource*/ joinConst))
                {
                    if (armIsRvalueRef && use == ResultUse::Discard)
                    {
                        if (auto* dtor = compiler->GetOrCreateFullDestructor(typeName))
                            compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { temp });
                    }
                    else
                        compiler->RegisterOwnedStructTemp(temp, typeName);
                }
                return true;
            }
            if (explicitMove)
            {
                compiler->builder->CreateStore(value, sourceStorage);
                if (lvalueJoinConst())
                    compiler->EmitLoweredMemberwiseCopy(typeName, st, temp, sourceStorage,
                        "into a conditional expression");
                else
                    compiler->EmitLoweredMemberwiseMove(typeName, st, temp, sourceStorage,
                        "into a conditional expression");
                compiler->MarkStorageNotExplicitlyMovedNull(sourceStorage);
            }
            else
                compiler->EmitLoweredMemberwiseCopy(typeName, st, temp, sourceStorage,
                    "into a conditional expression");
            compiler->RegisterOwnedStructTemp(temp, typeName);
            return true;
        };
        /*
         * A discarded nested all-move join's value is a PHI over its moved leaves, and its storage
         * is a spill: put each leaf load back where it was read, in its own arm block, and re-arm it.
         */
        std::function<void(llvm::Value*)> restoreMovedLeaves = [&](llvm::Value* value) {
            if (auto* join = llvm::dyn_cast<llvm::PHINode>(value))
            {
                compiler->UnregisterOwnedStringTemp(join);
                const auto savedIP = compiler->builder->saveIP();
                for (unsigned i = 0; i < join->getNumIncomingValues(); ++i)
                    if (auto* term = cflat_llvm::GetTerminatorOrNull(join->getIncomingBlock(i)))
                    {
                        compiler->builder->SetInsertPoint(term);
                        restoreMovedLeaves(join->getIncomingValue(i));
                    }
                compiler->builder->restoreIP(savedIP);
                return;
            }
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            {
                compiler->builder->CreateStore(value, load->getPointerOperand());
                compiler->MarkStorageNotExplicitlyMovedNull(load->getPointerOperand());
                return;
            }
            // A leaf with no source slot (a moved prvalue) is dropped.
            if (auto* st = llvm::dyn_cast<llvm::StructType>(value->getType()); st != nullptr && st->hasName())
            {
                auto* temp = compiler->AllocaAtEntry(st, nullptr, "discardtemp");
                compiler->builder->CreateStore(value, temp);
                if (auto* dtor = compiler->GetOrCreateFullDestructor(st->getName().str()))
                    compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { temp });
            }
        };
        auto keepUnconsumedMovedArm = [&](bool explicitMove, llvm::Value* value, llvm::Value* storage,
                                          const LLVMBackend::TypedValue& shape,
                                          const LLVMBackend::OwnedTempMark& armMark,
                                          antlr4::tree::ParseTree* armCtx) {
            const bool discard = use == ResultUse::Discard;
            const bool armIsRvalueRef = (armCtx == expressionTrueCtx && hasTrueArmCallType
                    && trueArmCallType.Type.IsRvalueRef)
                || (armCtx == expressionFalseCtx && hasFalseArmCallType
                    && falseArmCallType.Type.IsRvalueRef)
                || (shape.hasSourceType && shape.sourceType.get().IsRvalueRef);
            if (discardLoweredArm(explicitMove,
                    armIsRvalueRef,
                    value, storage, shape.sourceTypeName, shape.isRvalue,
                    armMark, armCtx))
                return;
            // A discarded moved string: all-move joins keep the bytes in the source (as structs do
            // below); a mixed join is a prvalue, so the moved buffer is freed here, in its arm.
            auto* stringTy = llvm::StructType::getTypeByName(*compiler->context, "string");
            if (discard && explicitMove && value != nullptr && stringTy != nullptr
                && value->getType() == stringTy)
            {
                // A nested join's phi is already a pending owned temp: the arm flush frees it.
                const bool pending = compiler->IsPendingOwnedStringTemp(value);
                if (keepBothMoved && llvm::isa<llvm::PHINode>(value))
                    restoreMovedLeaves(value);
                else if (keepBothMoved && storage != nullptr && storage->getType()->isPointerTy())
                {
                    compiler->UnregisterOwnedStringTemp(value);
                    compiler->builder->CreateStore(value, storage);
                    rearmMovedSource(storage);
                }
                else if (!pending)
                    compiler->EmitOwnedStringTempFree(value);
                return;
            }
            if (!explicitMove || (!discard && !movedReceiverArms) || value == nullptr
                || storage == nullptr || !storage->getType()->isPointerTy())
                return;
            auto* st = llvm::dyn_cast<llvm::StructType>(value->getType());
            if (st == nullptr || !st->hasName()
                || st == llvm::StructType::getTypeByName(*compiler->context, "string")
                || !compiler->IsDataStructure(st->getName().str()))
                return;
            if (discard && !keepBothMoved)
            {
                auto* movedTemp = compiler->AllocaAtEntry(st, nullptr, "discardtemp");
                compiler->builder->CreateStore(value, movedTemp);
                compiler->RegisterOwnedStructTemp(movedTemp, st->getName().str());
            }
            else if (discard && llvm::isa<llvm::PHINode>(value))
            {
                restoreMovedLeaves(value);
                return;
            }
            else
                compiler->builder->CreateStore(value, storage);
            rearmMovedSource(storage);
        };
        // Slices one derived arm into the declared base through the base's move (rvalue) or copy
        // constructor. The arm's temporaries die here, after the one construction.
        // constView: the copy binds a const source (a const object, or an xvalue the join copies).
        auto sliceDerivedArmInto = [&](llvm::Value* armValue, llvm::Value* armStorage, bool isRvalue,
                                       bool constView = false) {
            LLVMBackend::NamedVariable slice;
            slice.Primary = armValue;
            slice.Storage = armStorage;
            slice.BaseType = armValue->getType();
            slice.TypeAndValue.TypeName = llvm::cast<llvm::StructType>(armValue->getType())->getName().str();
            slice.TypeAndValue.ConstMask = constView && !isRvalue ? 1u : 0u;
            slice.IsRvalue = isRvalue;
            std::string refusal;
            if (compiler->ConvertThroughCxxConvertingCtor(slice, cxxTernaryDeclType,
                    cxxTernaryDeclDest, refusal, /*directInit*/ false, /*allowScalarNarrowing*/ true)
                != LLVMBackend::CxxConvertingCtorResult::Converted)
            {
                cxxTernaryDeclFailed = true;
                return false;
            }
            return true;
        };
        auto moveCxxTernaryArmIntoDecl = [&](llvm::Value* armValue, llvm::Value* armStorage,
                                              const LLVMBackend::OwnedTempMark& armMark,
                                              bool explicitMove,
                                              const LLVMBackend::TypeAndValue& armType,
                                              DerivedArmState& arm,
                                              bool& deferred, bool& built) {
            if (!cxxTernaryDecl) return;
            // A scalar arm (a number, an enum value) is no producer of the class: both scalar arms
            // join as a value and the declaration converts it like any other initializer.
            auto* scalarDeclSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(cxxTernaryDeclDest);
            if (armValue != nullptr
                && (armValue->getType()->isIntegerTy() || armValue->getType()->isFloatingPointTy())
                && (scalarDeclSlot == nullptr
                    || armValue->getType() != scalarDeclSlot->getAllocatedType()))
            {
                ++cxxTernaryDeclScalarArms;
                return;
            }
            // So is a pointer (or null) arm, a text literal too: the declaration converts the joined pointer.
            if (armValue != nullptr && armValue->getType()->isPointerTy()
                && (llvm::isa<llvm::ConstantPointerNull>(armValue)
                    || (armType.Pointer && armType.ValuePointerDepth() == 1
                        && compiler->IsCxxRecord(armType.TypeName))
                    || !compiler->IsCxxRecord(compiler->ResolveTypeAlias(armType.TypeName))))
            {
                ++cxxTernaryDeclScalarArms;
                return;
            }
            const bool fieldOfTemp = !explicitMove && armValue != nullptr && armStorage != nullptr
                && compiler->IsFieldOfOwnedStructTemp(armStorage, armValue);
            // A derived class arm (`D(1)`, or a D lvalue or xvalue) slices into the declared base.
            // A prvalue slices now; an lvalue or xvalue waits for the other arm's category.
            if (armValue != nullptr && armStorage != nullptr)
                if (auto* armStruct = llvm::dyn_cast<llvm::StructType>(armValue->getType());
                    armStruct != nullptr && armStruct->hasName()
                    && armStruct->getName().str() != cxxTernaryDeclType)
                {
                    LLVMBackend::NamedVariable slice;
                    slice.Primary = armValue;
                    slice.Storage = armStorage;
                    slice.BaseType = armValue->getType();
                    slice.TypeAndValue.TypeName = armStruct->getName().str();
                    LLVMBackend::NamedVariable ownedProbe = slice;
                    const bool joinConst = derivedJoinConst();
                    const bool derivedMove = explicitMove && !CxxTernaryArmConst(armType)
                        && !joinConst;
                    // A field of an owned temp (`mkH(1).d`) is an xvalue, not a place (clang).
                    slice.IsRvalue = derivedMove || fieldOfTemp || compiler->IsOwnedTempValue(ownedProbe);
                    if (compiler->IsCxxDerivedToBaseValue(slice.TypeAndValue,
                            LLVMBackend::TypeAndValue{ .TypeName = cxxTernaryDeclType }, &slice))
                    {
                        arm.typeName = slice.TypeAndValue.TypeName;
                        arm.cat = explicitMove || fieldOfTemp ? DerivedArmCat::Xvalue
                            : slice.IsRvalue ? DerivedArmCat::Prvalue : DerivedArmCat::Lvalue;
                        if (arm.cat != DerivedArmCat::Prvalue)
                        {
                            arm.deferred = true;
                            arm.value = armValue;
                            arm.storage = armStorage;
                            ++cxxTernaryDeclArmsMoved;
                            return;
                        }
                        const bool sliced = sliceDerivedArmInto(armValue, armStorage,
                            /*isRvalue*/ !derivedJoinConst(), /*constView*/ derivedJoinConst());
                        compiler->FlushOwnedTempsSince(armMark, nullptr, nullptr);
                        if (!sliced) return;
                        built = true;
                        ++cxxTernaryDeclArmsMoved;
                        ++cxxTernaryDeclFreshArms;
                        return;
                    }
                }
            if (armValue != nullptr && compiler->IsForeignNontrivialCxxClass(cxxTernaryDeclType))
                if (auto* armStruct = llvm::dyn_cast<llvm::StructType>(armValue->getType());
                    armStruct != nullptr && armStruct->hasName())
                {
                    const std::string armTypeName = armStruct->getName().str();
                    if (compiler->IsCxxRecord(armTypeName)
                        && compiler->ResolveTypeAlias(armTypeName)
                            != compiler->ResolveTypeAlias(cxxTernaryDeclType))
                    {
                        deferred = true;
                        return;
                    }
                }
            // A field or element of an owned temp is a place inside that temp, not the call's
            // return temporary the arm last published (`mkHA(1).a[0]` keeps `mkHA`'s sret).
            llvm::Value* temp = fieldOfTemp ? nullptr : compiler->lastCxxRetTemp_;
            if (temp == nullptr && armStorage != nullptr)
            {
                LLVMBackend::NamedVariable tempNV;
                tempNV.Primary = armValue;
                tempNV.Storage = armStorage;
                tempNV.BaseType = armValue != nullptr ? armValue->getType() : nullptr;
                tempNV.TypeAndValue.TypeName = cxxTernaryDeclType;
                if (compiler->IsOwnedTempValue(tempNV)) temp = armStorage;
            }
            const bool sameValue = armValue != nullptr
                && (armValue == compiler->lastCxxRetValue_ || armStorage == temp);
            auto* declSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(cxxTernaryDeclDest);
            llvm::Type* declType = declSlot != nullptr ? declSlot->getAllocatedType()
                : compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = cxxTernaryDeclType });
            if (temp == nullptr && armStorage != nullptr && declType != nullptr
                && armValue != nullptr && armValue->getType() == declType)
            {
                if (compiler->IsImmovableCFlatStruct(cxxTernaryDeclType))
                {
                    cxxTernaryDeclFailed = true;
                    return;
                }
                // An explicit move zeroed its source: restore the loaded bytes, then move the C++
                // fields (the source stays a live moved-from object, as in a plain `T x = move y;`).
                const bool lowered = compiler->NeedsCxxLoweringType(cxxTernaryDeclType);
                const bool useMove = (explicitMove && !lvalueJoinConst())
                    || (fieldOfTemp && !CxxTernaryArmConst(armType));
                // Only a CFlat-declared struct's move zeroes the source; an imported class is intact.
                const bool zeroedSource = explicitMove
                    && compiler->IsDataStructure(cxxTernaryDeclType);
                if (zeroedSource || (lowered && useMove))
                    compiler->builder->CreateStore(armValue, armStorage);
                bool copied = false;
                if (lowered && useMove)
                {
                    copied = compiler->EmitLoweredMemberwiseMove(cxxTernaryDeclType, declType,
                        cxxTernaryDeclDest, armStorage, "into a ternary declaration");
                }
                else if (lowered)
                    copied = compiler->EmitLoweredMemberwiseCopy(cxxTernaryDeclType, declType,
                        cxxTernaryDeclDest, armStorage, "into a ternary declaration");
                else
                    copied = compiler->EmitCxxCopyOrMoveConstruct(
                        cxxTernaryDeclType, cxxTernaryDeclDest, armStorage,
                        /*useMove*/ useMove, "into a ternary declaration", {}, false,
                        false, useMove);
                if (!copied)
                {
                    cxxTernaryDeclFailed = true;
                    return;
                }
                // The source is left a live moved-from object, so its scope exit destroys it.
                if (zeroedSource) compiler->MarkStorageNotExplicitlyMovedNull(armStorage);
                built = true;
                ++cxxTernaryDeclArmsMoved;
                return;
            }
            auto* tempSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(temp);
            const bool sameType = tempSlot != nullptr && declType != nullptr
                && tempSlot->getAllocatedType() == declType;
            if (!sameValue || !sameType)
            {
                cxxTernaryDeclFailed = true;
                return;
            }
            if (!compiler->EmitCxxCopyOrMoveConstruct(cxxTernaryDeclType, cxxTernaryDeclDest,
                                                       temp, /*useMove*/ true,
                                                       "into a ternary declaration", {}, false,
                                                       false, true))
            {
                cxxTernaryDeclFailed = true;
                return;
            }
            // The source temporary is selected by this arm, so destroy it here. Hoisting it to
            // the join would either destroy an unselected arm or leave the moved source live.
            compiler->FlushOwnedTempsSince(armMark, nullptr, nullptr);
            built = true;
            ++cxxTernaryDeclArmsMoved;
            ++cxxTernaryDeclFreshArms;
        };

        /*
         * C++17: the selected prvalue initializes the result object. An arm whose VALUE is the
         * outermost call's sret temporary (any shape: `f()`, `(f())`, `a + b`, `f().m()`) is
         * retargeted after the fact - every use of that fresh temporary becomes `dest`, so the
         * call built there and nothing is moved or destroyed. Inner temporaries are untouched.
         */
        auto retargetCxxArmTemp = [&](llvm::Value* armValue, llvm::Value* armStorage,
                                      llvm::Value* dest, llvm::Type* destType) {
            auto* temp = llvm::dyn_cast_or_null<llvm::AllocaInst>(armStorage);
            if (temp == nullptr || dest == nullptr || temp == dest || armValue == nullptr
                || temp != compiler->lastCxxRetTemp_ || destType == nullptr
                || temp->getAllocatedType() != destType || armValue->getType() != destType)
                return false;
            compiler->NoteAdoptedNullConditionalSlot(temp, dest);
            compiler->UnregisterOwnedStructTemp(temp);
            temp->replaceAllUsesWith(dest);
            compiler->lastCxxRetTemp_ = nullptr;
            return true;
        };
        auto cxxTernaryDeclLlvmType = [&]() -> llvm::Type* {
            auto* declSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(cxxTernaryDeclDest);
            return declSlot != nullptr ? declSlot->getAllocatedType()
                : compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = cxxTernaryDeclType });
        };
        // A constructor-expression arm (`T(args)`) builds an owned temp inside its own arm. That
        // temp is the selected object, so the constructor writes the slot directly (C++17 elision).
        auto retargetOwnedCtorArm = [&](llvm::Value* armValue, llvm::Value* armStorage,
                                         const LLVMBackend::OwnedTempMark& armMark) {
            auto* temp = llvm::dyn_cast_or_null<llvm::AllocaInst>(armStorage);
            if (temp == nullptr || temp == cxxTernaryDeclDest || armValue == nullptr
                || temp->getAllocatedType() != cxxTernaryDeclLlvmType()
                || !compiler->IsOwnedStructTempSince(armMark, temp))
                return false;
            compiler->UnregisterOwnedStructTemp(temp);
            temp->replaceAllUsesWith(cxxTernaryDeclDest);
            // Inner temporaries of this arm die here, as on the move path; the selected one does not.
            compiler->FlushOwnedTempsSince(armMark, nullptr, nullptr);
            return true;
        };
        auto cxxTernaryArmBuiltInPlace = [&](llvm::Value* armValue, llvm::Value* armStorage,
                                              const LLVMBackend::OwnedTempMark& armMark) {
            if (!cxxTernaryDecl) return false;
            const bool alreadyInDestination = armStorage == cxxTernaryDeclDest
                && armValue != nullptr && armValue->getType() == cxxTernaryDeclLlvmType();
            auto* loweredTemp = llvm::dyn_cast_or_null<llvm::AllocaInst>(armStorage);
            const bool retargetedLoweredTemp = loweredTemp != nullptr
                && loweredTemp != cxxTernaryDeclDest
                && loweredTemp == compiler->lastLoweredRetTemp_
                && armValue == compiler->lastLoweredRetValue_
                && loweredTemp->getAllocatedType() == cxxTernaryDeclLlvmType()
                && armValue->getType() == cxxTernaryDeclLlvmType();
            if (retargetedLoweredTemp)
            {
                loweredTemp->replaceAllUsesWith(cxxTernaryDeclDest);
                compiler->lastLoweredRetTemp_ = nullptr;
                compiler->lastLoweredRetValue_ = nullptr;
            }
            if (!alreadyInDestination && !retargetedLoweredTemp
                && !retargetCxxArmTemp(armValue, armStorage, cxxTernaryDeclDest,
                    cxxTernaryDeclLlvmType())
                && !retargetOwnedCtorArm(armValue, armStorage, armMark))
                return false;
            ++cxxTernaryDeclArmsMoved;
            ++cxxTernaryDeclFreshArms;
            return true;
        };

        // Outside a declaration, a single-call false arm constructs into the true arm's C++
        // return temporary, so the join is ONE prvalue temporary a declaration can adopt.
        llvm::Value* trueCxxRetTemp = nullptr;
        llvm::Value* falseCxxRetTemp = nullptr;
        llvm::Value* sharedCxxRetTemp = nullptr;
        // Same for a classified CFlat-only result: both arms build in ONE sret slot, so the
        // join is relocated by the adopting local instead of bitwise from two slots.
        llvm::AllocaInst* trueLoweredRetTemp = nullptr;
        llvm::AllocaInst* falseLoweredRetTemp = nullptr;
        // Slot of a nested lowered '?:' join arm (its prvalue is built in place, like a call arm).
        llvm::AllocaInst* trueJoinSlot = nullptr;
        llvm::AllocaInst* falseJoinSlot = nullptr;
        auto loweredJoinSlotOf = [](llvm::Value* value) -> llvm::AllocaInst* {
            auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
            if (load == nullptr || !load->hasMetadata("cflat.lowered.join")) return nullptr;
            return llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
        };
        llvm::AllocaInst* sharedLoweredRetTemp = nullptr;
        std::string sharedCxxRetType;

        struct TernaryCallArgumentDepthScope
        {
            int& depth;
            bool active;
            TernaryCallArgumentDepthScope(int& d, bool enabled) : depth(d), active(enabled) {
                if (active) ++depth;
            }
            ~TernaryCallArgumentDepthScope() { if (active) --depth; }
            bool IsOutermost() const { return active && depth == 1; }
        } ternaryDepth(ternaryCallArgumentDepth_, inCallArgument_);
        // A nested `?:` arm builds the argument slot in place, as in a declaration (MIXRES).
        const bool nestedTernaryArm = ArmTernaryThroughParens(expressionTrueCtx) != nullptr
            || ArmTernaryThroughParens(expressionFalseCtx) != nullptr;
        const PrvalueJoinTest prvalueCallJoin = [this](CFlatParser::ConditionalExpressionContext* join) {
            return CallLeafJoinIsPrvalue(join);
        };
        const bool cxxByValueCallArgumentJoin = cxxTernaryDecl && inCallArgument_
            && ternaryDepth.IsOutermost()
            && (IsDefaultOnlyExpression(expressionTrueCtx)
                || IsDefaultOnlyExpression(expressionFalseCtx)
                || HasDefaultOnlyTernaryArm(expressionTrueCtx)
                || HasDefaultOnlyTernaryArm(expressionFalseCtx)
                || nestedTernaryArm
                || IsClassXvalueArmPair(expressionTrueCtx, expressionFalseCtx, &prvalueCallJoin))
            && IsWholeCxxCallArgumentShape(ctx, outerExpected);
        const bool cxxCallArgumentJoin = cxxTernaryDecl && inCallArgument_
            && inCxxCallArgument_ && ternaryDepth.IsOutermost()
            && (IsDefaultOnlyExpression(expressionTrueCtx)
                || IsDefaultOnlyExpression(expressionFalseCtx)
                || HasDefaultOnlyTernaryArm(expressionTrueCtx)
                || HasDefaultOnlyTernaryArm(expressionFalseCtx))
            && IsWholeCxxCallArgumentShape(ctx, outerExpected);

        auto parseTernaryDefaultArm = [&](antlr4::ParserRuleContext* arm, auto&& parse) {
            struct PendingSretScope
            {
                LLVMBackend* compiler;
                bool active;
                llvm::Value* savedDest;
                llvm::Value* savedTargetDest;
                const void* savedCallSite;
                std::string savedType;
                PendingSretScope(LLVMBackend* c, llvm::Value* dest, const std::string& typeName,
                                 bool enable)
                    : compiler(c), active(enable), savedDest(c->pendingCxxSretDest_),
                      savedTargetDest(c->pendingCxxSretTargetDest_),
                      savedCallSite(c->pendingCxxSretCallSite_),
                      savedType(c->pendingCxxSretTypeName_)
                {
                    if (!active) return;
                    compiler->pendingCxxSretDest_ = dest;
                    compiler->pendingCxxSretTypeName_ = typeName;
                }
                bool Consumed() const { return active && compiler->pendingCxxSretDest_ == nullptr; }
                ~PendingSretScope()
                {
                    if (!active) return;
                    compiler->pendingCxxSretDest_ = savedDest;
                    compiler->pendingCxxSretTargetDest_ = savedTargetDest;
                    compiler->pendingCxxSretCallSite_ = savedCallSite;
                    compiler->pendingCxxSretTypeName_ = std::move(savedType);
                }
            } pendingSret(compiler, cxxTernaryDeclDest, cxxTernaryDeclType,
                (cxxTernaryDecl && (IsDefaultOnlyExpression(arm)
                        || IsSameTypeCastOfDefault(arm, cxxTernaryDeclType))
                    && compiler->ReturnsViaInPlaceSret(cxxTernaryDeclType))
                || (cxxTernaryDecl && compiler->ReturnsViaNativeSret(cxxTernaryDeclType)
                    && SoleCallArmBuildsType(arm, cxxTernaryDeclType)));
            auto value = parse();
            const bool builtInPlace = pendingSret.Consumed();
            if (builtInPlace)
            {
                auto* llvmType = compiler->GetType(
                    LLVMBackend::TypeAndValue{ .TypeName = cxxTernaryDeclType });
                value.value = compiler->CreateLoad(llvmType, cxxTernaryDeclDest);
                value.value->setName("cxx.ternary.default");
                value.storage = cxxTernaryDeclDest;
                value.isRvalue = true;
                value.sourceType.mut().TypeName = cxxTernaryDeclType;
                value.hasSourceType = true;
            }
            return std::pair{ value, builtInPlace };
        };

        auto* trueBlock   = compiler->CreateBasicBlock("ternary_true");
        auto* falseBlock  = compiler->CreateBasicBlock("ternary_false");
        auto* resumeBlock = compiler->CreateBasicBlock("ternary_resume");

        // Coerces a non-bool condition to i1; leaves the insert point in trueBlock.
        compiler->CreateConditionJump(ConvertConditionToBool(condTv), trueBlock, falseBlock);
        // The block holding the branch dominates both arms AND the resume block - the one place
        // an arm's owning struct temp can be zeroed so it can outlive the arm (FinishTernaryArm).
        auto* branchBlock = trueBlock->getSinglePredecessor();
        const size_t ncFlagMark = compiler->adoptedNullConditionalFlags_.size();

        llvm::Value* trueValue  = nullptr;
        llvm::Value* falseValue = nullptr;
        // Each arm's pointer shape (pointee name + depth), joined onto the result when both agree.
        LLVMBackend::TypedValue trueShape, falseShape;
        llvm::Value* trueStorage = nullptr;
        llvm::Value* falseStorage = nullptr;
        llvm::UncondBrInst* trueBr  = nullptr;
        llvm::UncondBrInst* falseBr = nullptr;
        llvm::BasicBlock* trueEnd = nullptr;
        llvm::BasicBlock* falseEnd = nullptr;
        bool deferTrueDiscardCxxTemps = false;
        bool deferFalseDiscardCxxTemps = false;
        auto ternaryArmSourceType = [&](const LLVMBackend::TypedValue& shape,
                                        llvm::Value* value, llvm::Value* storage) {
            LLVMBackend::TypeAndValue type = shape.hasSourceType
                ? shape.sourceType.get() : LLVMBackend::TypeAndValue{};
            if (type.TypeName.empty()) type.TypeName = shape.sourceTypeName;
            if (type.TypeName.empty())
                if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
                        value != nullptr ? value->getType() : nullptr); st != nullptr && st->hasName())
                    type.TypeName = st->getName().str();
            if (type.TypeName.empty())
                if (auto* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(storage))
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(alloca->getAllocatedType());
                        st != nullptr && st->hasName())
                        type.TypeName = st->getName().str();
            if (type.TypeName.empty()
                && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(value))
                type.IsCxxNullptrT = true;
            return type;
        };
        auto consumeNewCxxTernaryElision = [&](LLVMBackend::TypedValue& joined) {
            if (ctx != newCxxTernaryElisionCandidate_
                || newCxxTernaryElisionDest_ == nullptr
                || newCxxTernaryElisionType_.empty() || joined.value == nullptr
                || !joined.isRvalue || joined.isAlias
                || trueValue == nullptr || falseValue == nullptr)
                return false;
            const std::string targetName = compiler->ResolveTypeAlias(newCxxTernaryElisionType_);
            if (targetName.empty() || !compiler->IsForeignNontrivialCxxClass(targetName))
                return false;
            auto* targetType = compiler->GetType(
                LLVMBackend::TypeAndValue{ .TypeName = targetName });
            if (targetType == nullptr || joined.value->getType() != targetType)
                return false;
            auto isExactArm = [&](const LLVMBackend::TypedValue& shape, llvm::Value* value,
                                  llvm::Value* storage) {
                const auto type = ternaryArmSourceType(shape, value, storage);
                return value != nullptr && value->getType() == targetType
                    && !type.Pointer && !type.ElemPointer && !type.IsCxxRef()
                    && !type.IsArrayView && !type.IsInterface && !type.IsUnique
                    && !type.TypeName.empty()
                    && compiler->ResolveTypeAlias(type.TypeName) == targetName;
            };
            if (!isExactArm(trueShape, trueValue, trueStorage)
                || !isExactArm(falseShape, falseValue, falseStorage))
                return false;
            auto* resultSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(joined.storage);
            if (resultSlot == nullptr || resultSlot == newCxxTernaryElisionDest_
                || resultSlot->getAllocatedType() != targetType
                || compiler->FindVariableByStorage(resultSlot) != nullptr)
                return false;
            const auto ownedResult = std::find_if(compiler->pendingOwnedStructTemps.begin(),
                compiler->pendingOwnedStructTemps.end(), [&](const auto& temp) {
                    return temp.Alloca == resultSlot
                        && compiler->ResolveTypeAlias(temp.TypeName) == targetName;
                });
            if (ownedResult == compiler->pendingOwnedStructTemps.end()) return false;

            resultSlot->replaceAllUsesWith(newCxxTernaryElisionDest_);
            compiler->UnregisterOwnedStructTemp(resultSlot);
            joined.storage = newCxxTernaryElisionDest_;
            joined.receiverStorage = newCxxTernaryElisionDest_;
            compiler->lastCxxRetTemp_ = newCxxTernaryElisionDest_;
            compiler->lastCxxRetValue_ = joined.value;
            compiler->pendingCxxTernaryDeclConsumed_ = true;
            compiler->pendingCxxTernaryDeclFailed_ = false;
            return true;
        };
        // Emits a deferred lvalue or xvalue derived arm at the end of its own arm, once the other arm
        // is known. Mixed categories of one derived class join as a prvalue (clang): the arm copies
        // or moves into a class temporary, and that temporary slices into the base.
        auto resolveDerivedArm = [&](DerivedArmState& arm, const DerivedArmState& other,
                                     llvm::BasicBlock*& endBlock) {
            if (!arm.deferred) return;
            arm.deferred = false;
            if (endBlock == nullptr || cflat_llvm::GetTerminatorOrNull(endBlock) != nullptr)
            {
                cxxTernaryDeclFailed = true;
                return;
            }
            auto savedIP = compiler->builder->saveIP();
            compiler->builder->SetInsertPoint(endBlock);
            const auto mark = compiler->MarkOwnedTemps();
            if (other.typeName == arm.typeName && other.cat != arm.cat)
            {
                llvm::Type* classType = compiler->GetType(
                    LLVMBackend::TypeAndValue{ .TypeName = arm.typeName });
                auto* temp = compiler->CreateAlloca(classType);
                // A const join copies the arm into its temporary (clang's const composite).
                const bool joinConst = derivedJoinConst();
                if (compiler->EmitCxxCopyOrMoveConstruct(arm.typeName, temp, arm.storage,
                        /*useMove*/ arm.cat == DerivedArmCat::Xvalue && !joinConst,
                        "into a conditional expression", /*displayTypeName*/ std::string(),
                        /*constSource*/ joinConst))
                {
                    compiler->RegisterOwnedStructTemp(temp, arm.typeName);
                    sliceDerivedArmInto(compiler->builder->CreateLoad(classType, temp), temp,
                        /*isRvalue*/ !joinConst, /*constView*/ joinConst);
                }
                else
                    cxxTernaryDeclFailed = true;
            }
            else
            {
                const bool joinConst = derivedJoinConst();
                sliceDerivedArmInto(arm.value, arm.storage,
                    /*isRvalue*/ arm.cat == DerivedArmCat::Xvalue && !joinConst,
                    /*constView*/ joinConst && arm.cat != DerivedArmCat::Lvalue);
            }
            compiler->FlushOwnedTempsSince(mark, nullptr, nullptr);
            // A constructor call may end the block (an invoke): the arm's end is its continuation.
            endBlock = compiler->builder->GetInsertBlock();
            compiler->builder->restoreIP(savedIP);
        };
        bool trueOwnedString  = false;
        bool falseOwnedString = false;
        bool trueAlias = false;
        bool falseAlias = false;
        bool trueTempField = false;
        bool falseTempField = false;
        bool trueUnsigned = false;
        bool falseUnsigned = false;
        LLVMBackend::OwnedTempMark trueMark  = compiler->MarkOwnedTemps();
        LLVMBackend::OwnedTempMark falseMark = trueMark;
        const auto ternaryPreMovedState = compiler->SaveMovedState();
        auto trueTernaryMovedState = ternaryPreMovedState;
        auto falseTernaryMovedState = ternaryPreMovedState;
        // Give each arm its OWN cast occurrence: both arms share the enclosing argument slot, so
        // without this a cast on one arm launders a bare sibling naming the same constant.
        size_t trueOcc  = compiler->CurrentCastOccurrence();
        size_t falseOcc = trueOcc;
        bool trueDefault = IsDefaultOnlyExpression(expressionTrueCtx);
        bool falseDefault = IsDefaultOnlyExpression(expressionFalseCtx);
        // A lambda-literal arm reads its return type from lambdaExpectedType, which a call or
        // assignment parsed earlier clears (`m ? mk(5) : (int a) => {...}` lost the declared slot).
        // So a literal beside a non-literal arm is parsed AFTER that arm, against its signature.
        const LLVMBackend::TypeAndValue slotLambdaType = lambdaExpectedType;
        const bool trueLambdaArm = IsSoleLambdaArm(expressionTrueCtx);
        const bool falseLambdaArm = IsSoleLambdaArm(expressionFalseCtx);
        const bool falseFirst = trueDefault || (trueLambdaArm && !falseLambdaArm && !falseDefault);
        auto expectedForDefault = [&](llvm::Value* otherValue, bool otherIsDefault) {
            auto expected = otherIsDefault ? LLVMBackend::TypeAndValue{} : InferTernaryArmType(otherValue);
            if (expected.TypeName.empty()) expected = outerExpected;
            return expected;
        };
        auto isBorrowedTernaryArm = [&](llvm::Value* storage) {
            const auto* source = storage != nullptr ? compiler->FindVariableByStorage(storage) : nullptr;
            return source != nullptr && (source->IsAliasBorrow || source->IsBorrowedOwningValue
                || source->RootIsBorrowedByValueParam || source->TypeAndValue.IsAlias);
        };
        auto isOwningRecordValue = [&](llvm::Value* value) {
            auto* structType = llvm::dyn_cast_or_null<llvm::StructType>(value != nullptr
                ? value->getType() : nullptr);
            if (structType == nullptr || !structType->hasName()) return false;
            const std::string typeName = structType->getName().str();
            return !compiler->IsCxxRecord(typeName) && compiler->IsOwningValueType(typeName);
        };
        auto isAddressableLvalue = [&](llvm::Value* value, llvm::Value* storage) {
            if (value == nullptr || storage == nullptr) return false;
            LLVMBackend::NamedVariable armNV;
            armNV.Primary = value;
            armNV.Storage = storage;
            if (auto* structType = llvm::dyn_cast<llvm::StructType>(value->getType());
                structType != nullptr && structType->hasName())
                armNV.TypeAndValue.TypeName = structType->getName().str();
            return !compiler->IsOwnedTempValue(armNV);
        };
        // Redundant primitive casts keep their operand slot in IR, but are still prvalues.
        auto isExplicitValueCastArm = [](antlr4::tree::ParseTree* node) { return IsExplicitValueCastArmNode(node); };
        auto collapseThisLvalue = [&](llvm::Value* value, llvm::Value* storage) {
            return collapseLvalueArms || (collapseLvalueSink
                && isOwningRecordValue(value) && isAddressableLvalue(value, storage)
                && !compiler->IsTempFieldValue(value));
        };
        auto markImplicitTernaryMove = [&](llvm::Value* storage, llvm::Value* value) {
            if (!collapseThisLvalue(value, storage) || storage == nullptr || value == nullptr
                // An operator's receiver is borrowed: the declared destination takes the result.
                || TernaryIsOperatorReceiver(ctx)
                || outerExpected.IsAlias || outerExpected.IsMove
                || outerExpected.Pointer || outerExpected.TypeName.empty()
                || !compiler->IsOwningValueType(outerExpected.TypeName)
                || compiler->IsCopyableType(outerExpected.TypeName))
                return;
            const auto* source = compiler->FindVariableByStorage(storage);
            if (source != nullptr && isBorrowedTernaryArm(storage))
                return;
            const std::string sourceName = compiler->FindVariableNameByStorage(storage);
            if (!sourceName.empty()) compiler->MarkVariableMoved(sourceName);
        };
        /*
         * `T(args)` builds an owned temporary that is no call's sret slot. In an `auto`
         * declaration's arms it joins exactly like one, so publish it as the arm's C++ return
         * temporary: the lvalue-arm copy and the declaration's elision then treat it alike.
         */
        auto publishCxxCtorTemp = [&](llvm::Value* value, llvm::Value* storage) {
            if (!autoDeclTernary || cxxTernaryDecl || value == nullptr
                || !llvm::isa_and_nonnull<llvm::AllocaInst>(storage)
                || storage == compiler->lastCxxRetTemp_)
                return;
            auto* st = llvm::dyn_cast<llvm::StructType>(value->getType());
            if (st == nullptr || !st->hasName()
                || !compiler->IsForeignNontrivialCxxReturnClass(st->getName().str()))
                return;
            LLVMBackend::NamedVariable probe;
            probe.Primary = value;
            probe.Storage = storage;
            probe.TypeAndValue.TypeName = st->getName().str();
            if (!compiler->IsOwnedTempValue(probe)) return;
            compiler->lastCxxRetTemp_ = storage;
            compiler->lastCxxRetValue_ = value;
        };
        // A nested `?:` arm of a declaration claims the same slot, so its selected arm is built in
        // place too. The state it leaves: 1 = built the slot, 2 = failed, 0 = a plain value.
        auto armNestedCxxTernary = [&](bool nested) {
            if (!nested) return;
            compiler->pendingCxxTernaryDeclDest_ = cxxTernaryDeclDest;
            compiler->pendingCxxTernaryDeclTypeName_ = cxxTernaryDeclType;
            compiler->pendingCxxTernaryDeclConsumed_ = false;
            compiler->pendingCxxTernaryDeclFailed_ = false;
        };
        // A consumed nested join of one derived class is an arm of that class with the category it
        // joined to: the other arm then joins it through a temporary, as clang does.
        auto adoptNestedDerivedArm = [&](int nestedState, DerivedArmState& arm) {
            if (nestedState == 1 && !compiler->pendingCxxTernaryDeclArmType_.empty())
            {
                arm.typeName = compiler->pendingCxxTernaryDeclArmType_;
                arm.cat = static_cast<DerivedArmCat>(compiler->pendingCxxTernaryDeclArmCat_);
            }
            compiler->pendingCxxTernaryDeclArmType_.clear();
            compiler->pendingCxxTernaryDeclArmCat_ = 0;
        };
        // `p++` / `p--` arms load the old value and then store the slot (now, or queued in PlusPlus
        // until the arm's postfix flush): a prvalue, not the slot.
        bool trueSlotRewritten = false, falseSlotRewritten = false;
        auto loadSlotRewrittenAfter = [](llvm::LoadInst* load) {
            for (auto* i = load->getNextNode(); i != nullptr; i = i->getNextNode())
                if (auto* st = llvm::dyn_cast<llvm::StoreInst>(i))
                    if (st->getPointerOperand() == load->getPointerOperand()) return true;
            return false;
        };
        auto takeNestedCxxTernaryArm = [&](bool nested) -> int {
            if (!nested) return 0;
            compiler->pendingCxxTernaryDeclDest_ = nullptr;
            compiler->pendingCxxTernaryDeclTypeName_.clear();
            const bool failed = compiler->pendingCxxTernaryDeclFailed_;
            const bool consumed = compiler->pendingCxxTernaryDeclConsumed_;
            compiler->pendingCxxTernaryDeclConsumed_ = false;
            compiler->pendingCxxTernaryDeclFailed_ = false;
            return failed ? 2 : (consumed ? 1 : 0);
        };
        auto restoreNestedDeclArm = [&](int nestedState, LLVMBackend::TypedValue& shape,
                                        llvm::Value*& value, llvm::Value*& storage, bool& built) {
            if (nestedState != 1) return;
            llvm::Type* objectType = compiler->GetType(
                LLVMBackend::TypeAndValue{ .TypeName = cxxTernaryDeclType });
            if (objectType == nullptr || cxxTernaryDeclDest == nullptr)
            {
                cxxTernaryDeclFailed = true;
                return;
            }
            value = compiler->CreateLoad(objectType, cxxTernaryDeclDest);
            storage = cxxTernaryDeclDest;
            shape.value = value;
            shape.storage = storage;
            shape.receiverStorage = storage;
            shape.sourceType = LLVMBackend::TypeAndValue{ .TypeName = cxxTernaryDeclType };
            shape.sourceTypeName = cxxTernaryDeclType;
            shape.hasSourceType = true;
            shape.isRvalue = true;
            shape.isAlias = false;
            built = true;
        };
        auto normalizeOwningArmType = [&](LLVMBackend::NamedVariable& armNV) {
            auto* st = llvm::dyn_cast<llvm::StructType>(armNV.BaseType);
            if (st == nullptr || !st->hasName()) return;
            const std::string actualName = st->getName().str();
            if (compiler->IsOwningValueType(actualName)
                && !armNV.TypeAndValue.TypeName.empty()
                && compiler->ResolveTypeAlias(armNV.TypeAndValue.TypeName)
                    != compiler->ResolveTypeAlias(actualName))
            {
                armNV.TypeAndValue.TypeName = actualName;
                armNV.TypeAndValue.IsInterface = false;
                armNV.TypeAndValue.IsInterfacePointer = false;
            }
        };
        /*
         * [expr.cond]/4: a scoped-enum arm beside a C++ class arm it converts to (and not back) is
         * that class's prvalue `C(e)`. Build it in the enum's own arm, before the arm is classified,
         * so the join, the declaration slot and the call argument see a class prvalue arm.
         */
        struct EnumArmLeafMemoScope
        {
            MainListener* listener;
            std::optional<std::map<std::pair<antlr4::tree::ParseTree*, llvm::Function*>, std::string>> owned;
            explicit EnumArmLeafMemoScope(MainListener* l) : listener(l) {
                if (listener->enumArmLeafClassMemo_ != nullptr) return;
                owned.emplace();
                listener->enumArmLeafClassMemo_ = &*owned;
            }
            ~EnumArmLeafMemoScope() { if (owned) listener->enumArmLeafClassMemo_ = nullptr; }
        } enumArmLeafMemoScope(this);
        auto convertScopedEnumArmToClass = [&](LLVMBackend::TypedValue& arm, bool otherParsed,
                                               const LLVMBackend::TypedValue& otherShape,
                                               antlr4::ParserRuleContext* otherCtx) {
            if (use == ResultUse::Discard || arm.value == nullptr
                || !arm.value->getType()->isIntegerTy() || !arm.hasSourceType
                || !arm.sourceType.get().IsScopedEnum || arm.sourceType.get().Pointer || otherCtx == nullptr
                || IsDefaultOnlyExpression(otherCtx))
                return;
            LLVMBackend::TypeAndValue otherType;
            if (otherParsed)
            {
                if (otherShape.value == nullptr || !otherShape.value->getType()->isStructTy()) return;
                otherType = otherShape.hasSourceType ? otherShape.sourceType.get()
                    : InferTernaryArmType(otherShape);
                auto* record = llvm::cast<llvm::StructType>(otherShape.value->getType());
                if (otherType.TypeName.empty() && record->hasName())
                    otherType.TypeName = record->getName().str();
            }
            else
            {
                // An unevaluated pass needs only the type, which the join gives (no nested pre-pass).
                if (unevaluatedOperandDepth_ > 0) return;
                // Type the unparsed arm from its leaves (through nested `?:`), each leaf once per chain.
                std::function<std::string(antlr4::tree::ParseTree*, bool&)> leafClass =
                    [&](antlr4::tree::ParseTree* node, bool& conflict) -> std::string {
                    if (auto* nested = ArmTernaryThroughParens(node))
                    {
                        if (nested->expression() == nullptr || nested->conditionalExpression() == nullptr)
                            return std::string();
                        const std::string first = leafClass(nested->expression(), conflict);
                        const std::string second = leafClass(nested->conditionalExpression(), conflict);
                        if (!first.empty() && !second.empty() && first != second) conflict = true;
                        return first.empty() ? second : first;
                    }
                    if (IsDefaultOnlyExpression(TreeAs<antlr4::ParserRuleContext>(node))) return std::string();
                    const auto key = std::make_pair(node, compiler->currentFunction);
                    if (auto found = enumArmLeafClassMemo_->find(key); found != enumArmLeafClassMemo_->end())
                        return found->second;
                    UnevaluatedOperandType operand;
                    if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(node);
                        expression != nullptr && expression->assignmentExpression() != nullptr)
                        operand = EvaluateOperandTypeOnly([&]() {
                            return ParseAssignmentExpressionNamed(expression->assignmentExpression());
                        });
                    else if (auto* conditional =
                                 RuleAs<CFlatParser::ConditionalExpressionContext>(node))
                        operand = EvaluateOperandTypeOnly([&]() {
                            auto value = ParseConditionalExpression(conditional, ResultUse::Value);
                            LLVMBackend::NamedVariable named;
                            named.Primary = value.value;
                            named.Storage = value.storage;
                            named.TypeAndValue = value.hasSourceType ? value.sourceType.get()
                                : InferTernaryArmType(value.value);
                            return named;
                        });
                    std::string name;
                    const auto& type = operand.Type;
                    const bool reference = type.IsCxxRef()
                        || (type.Pointer && (type.IsAlias || type.IsRvalueRef));
                    if (operand.HasValue && operand.ValueType != nullptr
                        && operand.ValueType->isStructTy() && (!type.Pointer || reference)
                        && compiler->IsCxxRecord(compiler->ResolveTypeAlias(type.TypeName)))
                        name = compiler->ResolveTypeAlias(type.TypeName);
                    enumArmLeafClassMemo_->emplace(key, name);
                    return name;
                };
                bool conflict = false;
                otherType.TypeName = leafClass(otherCtx, conflict);
                if (otherType.TypeName.empty() || conflict) return;
            }
            const bool otherIsReference = otherType.IsCxxRef()
                || (otherType.Pointer && (otherType.IsAlias || otherType.IsRvalueRef));
            if (otherType.Pointer && !otherIsReference) return;
            const std::string className = compiler->ResolveTypeAlias(otherType.TypeName);
            if (!compiler->IsCxxRecord(className)) return;
            const LLVMBackend::TypeAndValue classType{ .TypeName = className };
            // A class -> enum conversion (alone, or both ways: ambiguous) stays with the join.
            if (!compiler->CxxConversionOperatorTo(className, arm.sourceType, false).empty()) return;
            LLVMBackend::NamedVariable source;
            source.Primary = arm.value;
            source.BaseType = arm.value->getType();
            source.TypeAndValue = arm.sourceType;
            source.Storage = arm.storage;
            source.IsRvalue = arm.isRvalue;
            if (!compiler->CanImplicitlyConstructCxxClass(source, classType, /*cxxByValueParam*/ true))
                return;
            std::string refusal;
            if (compiler->ConvertThroughCxxConvertingCtor(source, className, nullptr, refusal)
                != LLVMBackend::CxxConvertingCtorResult::Converted)
                return;
            LLVMBackend::TypedValue built{ source.Primary, false };
            built.storage = source.Storage;
            built.isRvalue = true;
            built.sourceType = classType;
            built.sourceTypeName = className;
            built.hasSourceType = true;
            arm = std::move(built);
        };
        auto parseTrueArm = [&]() {
            compiler->SwitchToBlock(trueBlock);
            OwnershipControlScope armControlScope(compiler);
            BranchPostfixScope armPostfix(this);  // this arm's postfix ++/-- land in this arm only
            trueMark = compiler->MarkOwnedTemps();
            if (cxxTernaryDecl)
            {
                compiler->lastCxxRetTemp_ = nullptr;
                compiler->lastCxxRetValue_ = nullptr;
            }
            LLVMBackend::CastOccurrenceScope armScope(compiler);
            trueOcc = armScope.Id;
            std::optional<DeclExpectedTypeScope> expectedScope;
            if (trueDefault)
            {
                auto expected = expectedForDefault(falseValue, falseDefault);
                if (!expected.TypeName.empty())
                    expectedScope.emplace(&declExpectedType, expected,
                        isFunctionValueDestination(expected));
            }
            else if (functionValueDestination && use != ResultUse::Discard)
                expectedScope.emplace(&declExpectedType, outerExpected, true);
            std::optional<LambdaExpectedTypeRestoreGuard> lambdaArmScope;
            if (trueLambdaArm)
            {
                lambdaArmScope.emplace(&lambdaExpectedType);
                lambdaExpectedType = TernaryLambdaArmHint(slotLambdaType,
                    falseFirst && !falseLambdaArm ? &falseShape : nullptr);
            }
            const bool trueNested = cxxTernaryDecl && use != ResultUse::Discard
                && (ArmTernaryThroughParens(expressionTrueCtx) != nullptr
                    || IsSoleCoalesceExpression(expressionTrueCtx));
            armNestedCxxTernary(trueNested);
            if (use == ResultUse::Discard)
            {
                auto trueNV = ParseAssignmentExpressionNamed(
                    expressionTrueCtx->assignmentExpression(), nestedArmUse(expressionTrueCtx));
                trueValue = trueNV.Primary;
                trueStorage = trueNV.Storage;
                trueAlias = trueNV.TypeAndValue.IsAlias || trueNV.IsAliasBorrow;
                trueUnsigned = trueNV.TypeAndValue.IsUnsignedInteger() != -1;
                trueShape.value = trueValue;
                trueShape.sourceType = trueNV.TypeAndValue;
                trueShape.sourceTypeName = trueNV.TypeAndValue.TypeName;
                trueShape.hasSourceType = !trueNV.TypeAndValue.TypeName.empty()
                    || trueNV.TypeAndValue.IsFunctionPointer
                    || trueNV.TypeAndValue.IsCxxNullptrT;
                trueShape.isArrayView = trueNV.TypeAndValue.IsArrayView;
                trueShape.isAlias = trueAlias;
                trueShape.storage = trueStorage;
                trueShape.isBitfieldLvalue = CxxArgumentLvalueKind(expressionTrueCtx) == 1
                    && (trueNV.IsBitfieldLvalue || trueNV.RarePtrs.get().BitfieldStorage != nullptr);
                const bool functionReferenceLvalue = compiler->IsCxxFunctionReferenceLvalue(trueNV);
                const bool functionDereference = LeadingUnaryOperator(expressionTrueCtx) == "*"
                    && trueNV.TypeAndValue.IsFunctionPointer && !trueNV.TypeAndValue.Pointer
                    && !trueNV.TypeAndValue.IsCxxRefToPointer
                    && compiler->IsCxxFunctionPointerStorage(trueNV);
                trueShape.isCxxFunctionReferenceValue = trueNV.IsCxxFunctionReferenceValue
                    || functionReferenceLvalue || functionDereference
                    || compiler->IsCxxDeclaredFunctionDesignator(trueNV)
                    || compiler->IsCxxFunctionCallResultArgument(trueNV);
                trueShape.cxxFunctionReferenceStorageIsCode =
                    trueNV.CxxFunctionReferenceStorageIsCode || functionReferenceLvalue;
                // Same value category as TypedValueOfNamedOperand: a call result or `move x` is an rvalue.
                trueShape.isRvalue = trueNV.IsRvalue || (trueNV.IsExplicitMove
                    && compiler->IsCxxRecord(trueNV.TypeAndValue.TypeName));
                trueShape.isExplicitMove = trueNV.IsExplicitMove;
                trueShape.isDataNullCast = trueNV.IsDataNullCast;
                OperandPointerDepth(trueNV, trueValue, trueShape.pointerDepth, trueShape.elemPointer);
                if (trueShape.hasSourceType && trueShape.sourceType.get().Pointer
                    && trueShape.pointerDepth > 0)
                    trueShape.sourceType.mut().PointerDepth = trueShape.pointerDepth;
                else if (trueShape.hasSourceType && trueShape.pointerDepth > 0
                    && trueValue != nullptr && trueValue->getType()->isPointerTy()
                    && !trueShape.sourceType.get().IsArrayView
                    && !trueShape.sourceType.get().IsFunctionPointer)
                {
                    trueShape.sourceType.mut().Pointer = true;
                    trueShape.sourceType.mut().PointerDepth = trueShape.pointerDepth;
                    trueShape.sourceType.mut().ElemPointer = trueShape.elemPointer;
                }
                ProcessPlusPlus();
            }
            else
            {
                auto parsedTrue = parseTernaryDefaultArm(expressionTrueCtx, [&] {
                    return ParseTernaryArmExpression(expressionTrueCtx);
                });
                auto trueTv = parsedTrue.first;
                convertScopedEnumArmToClass(trueTv, falseFirst, falseShape, expressionFalseCtx);
                trueValue = trueTv.value;
                trueShape = trueTv;
                trueStorage = trueTv.storage;
                // A NESTED `?:` arm publishes its own storage join on receiverStorage: a PHI
                // beside the value PHI names the selected object, so seed this arm from it.
                // An incomplete class read (`*p`) also names its object only there.
                if (trueStorage == nullptr && (llvm::isa_and_nonnull<llvm::PHINode>(trueValue)
                        || IsIncompleteRecordPoison(trueValue)))
                    trueStorage = trueTv.receiverStorage;
                trueAlias = trueTv.isAlias;
                trueUnsigned = TernaryArmIsUnsigned(compiler, trueTv);
            }
            // Owning-call snapshot of the TRUE arm, taken before the false arm can overwrite the last call.
            // A parenthesized nested ?: arm arrives with its join value but without its TypedValue bits.
            const bool trueNestedOwned = trueValue != nullptr
                && trueValue == compiler->lastTernaryJoinValue && compiler->lastTernaryJoinArms != 0;
            if (trueShape.ownedCallArms != 0 || trueNestedOwned
                || compiler->ValueIsUniqueCallResult(trueValue))
                ownedCallArms |= 1;
            // An arm value loaded from storage keeps that storage, so the join stays an lvalue.
            // A classified call result loaded from its sret slot is an rvalue, not a load.
            // The rewrite flag is read even when the arm already names storage: a postfix arm does.
            if (trueValue != nullptr && !compiler->IsProducedTempValue(trueValue))
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(trueValue))
                {
                    if (trueStorage == nullptr) trueStorage = load->getPointerOperand();
                    trueSlotRewritten = loadSlotRewrittenAfter(load)
                        || PlusPlus.count(load->getPointerOperand()) != 0;
                }
            trueAlias = trueAlias || compiler->IsAliasValue(trueValue);
            const int trueNestedState = takeNestedCxxTernaryArm(trueNested);
            restoreNestedDeclArm(trueNestedState, trueShape, trueValue,
                trueStorage, trueCxxTernaryDeclBuilt);
            if (trueNestedState == 2) cxxTernaryDeclFailed = nestedArmDeclFailed = true;
            adoptNestedDerivedArm(trueNestedState, trueDerived);
            trueTempField = compiler->IsTempFieldValue(trueValue);
            publishCxxCtorTemp(trueValue, trueStorage);
            if (trueValue != nullptr && trueValue == compiler->lastLoweredRetValue_)
                if (auto* st = llvm::dyn_cast<llvm::StructType>(trueValue->getType());
                    st != nullptr && st->hasName()
                    && (compiler->NeedsCxxLoweringType(st->getName().str())
                        || compiler->ReturnsViaNativeSret(st->getName().str())))
                    trueLoweredRetTemp =
                        llvm::dyn_cast_or_null<llvm::AllocaInst>(compiler->lastLoweredRetTemp_);
            trueJoinSlot = loweredJoinSlotOf(trueValue);
            if (!cxxTernaryDecl && use != ResultUse::Discard && trueStorage != nullptr
                && trueStorage == compiler->lastCxxRetTemp_
                && llvm::isa<llvm::AllocaInst>(trueStorage) && trueValue != nullptr)
                if (auto* st = llvm::dyn_cast<llvm::StructType>(trueValue->getType());
                    st != nullptr && st->hasName()
                    && compiler->IsForeignNontrivialCxxReturnClass(st->getName().str()))
                {
                    trueCxxRetTemp = trueStorage;
                    sharedCxxRetType = st->getName().str();
                }
            if (trueNestedState == 1)
            {
                ++cxxTernaryDeclArmsMoved;
                ++cxxTernaryDeclFreshArms;
            }
            else if (trueNestedState == 0)
            {
                trueCxxTernaryDeclBuilt = cxxTernaryArmBuiltInPlace(
                    trueValue, trueStorage, trueMark);
                if (!trueCxxTernaryDeclBuilt)
                    moveCxxTernaryArmIntoDecl(trueValue, trueStorage, trueMark,
                        trueExplicitMove,
                        trueShape.hasSourceType ? trueShape.sourceType.get() : InferTernaryArmType(trueValue),
                        trueDerived, trueCxxTernaryDeclDeferred,
                        trueCxxTernaryDeclBuilt);
            }
            if (ternaryDepth.IsOutermost() && !TernaryIsBinaryOperand(ctx)
                && trueValue != nullptr && !outerExpected.IsMove
                && !(outerExpected.IsOwningSink && compiler->OwningSinkConsumesConcrete(outerExpected)))
            {
                LLVMBackend::NamedVariable armNV;
                armNV.Primary = trueValue;
                armNV.BaseType = trueValue->getType();
                armNV.TypeAndValue = outerExpected;
                if (armNV.TypeAndValue.TypeName.empty())
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(trueValue->getType()); st && st->hasName())
                        armNV.TypeAndValue.TypeName = st->getName().str();
                armNV.TypeAndValue.Pointer = false;
                armNV.TypeAndValue.IsAlias = false;
                armNV.TypeAndValue.IsMove = false;
                normalizeOwningArmType(armNV);
                // A moved plain-struct arm passed by value: its bytes left the zeroed source, so a
                // per-arm temp owns them until the call returns, as for a produced arm.
                const std::string& armTypeName = armNV.TypeAndValue.TypeName;
                if (trueExplicitMove && inCallArgument_ && !movedReceiverArms
                    && trueValue->getType()->isStructTy()
                    && trueValue->getType()
                        != llvm::StructType::getTypeByName(*compiler->context, "string")
                    && compiler->IsDataStructure(armTypeName)
                    && !compiler->IsForeignNontrivialCxxClass(armTypeName)
                    && compiler->IsOwningValueType(armTypeName)
                    && compiler->GetType(armNV.TypeAndValue) == trueValue->getType())
                {
                    auto* movedTemp = compiler->AllocaAtEntry(trueValue->getType(), nullptr, "argtemp");
                    compiler->builder->CreateStore(trueValue, movedTemp);
                    compiler->RegisterOwnedStructTemp(movedTemp, armTypeName);
                    compiler->NoteArmOwnedSlot(trueValue, movedTemp);
                }
                else if (llvm::Value* armSlot = compiler->RegisterBorrowedOwningStructTemp(armNV, true))
                    compiler->NoteArmOwnedSlot(trueValue, armSlot);
            }
            keepUnconsumedMovedArm(trueKeepMove, trueValue, trueStorage, trueShape, trueMark,
                expressionTrueCtx);
            if (use == ResultUse::Discard)
            {
                const auto type = ternaryArmSourceType(trueShape, trueValue, trueStorage);
                deferTrueDiscardCxxTemps = !type.Pointer && compiler->IsCxxRecord(type.TypeName);
                if (!deferTrueDiscardCxxTemps)
                    compiler->FlushOwnedTempsSince(trueMark, nullptr, branchBlock);
            }
            else if (!trueCxxTernaryDeclDeferred)
                FinishTernaryArm(compiler, trueValue, trueMark, trueOwnedString, branchBlock,
                    trueExplicitMove);
            armPostfix.Flush();
            trueEnd = compiler->builder->GetInsertBlock();
            trueBonded = compiler->lastCallIsBonded;
            collectBondedStorage(trueBonded, trueStorage);
            collectBondedSources(trueBonded);
        };
        /*
         * C++: `c ? lvalue : prvalue` of one class is a prvalue - the lvalue arm COPY-constructs
         * the other arm's return temporary, which then joins as one slot a declaration adopts.
         * Only for an `auto` declaration (a typed one copies in moveCxxTernaryArmIntoDecl);
         * other sinks keep the mixed-ownership rejection.
         */
        // A reference-returning C++ call is an alias arm with real storage, so it copies too.
        // A const field of a temp is copied, not moved (clang): only a mutable one is an xvalue.
        auto isOwnedTempField = [&](llvm::Value* value, llvm::Value* storage,
                                    const LLVMBackend::TypeAndValue& armType) {
            return value != nullptr && storage != nullptr && !CxxTernaryArmConst(armType)
                && compiler->IsFieldOfOwnedStructTemp(storage, value);
        };
        auto isCopyableCxxLvalueArm = [&](llvm::Value* value, llvm::Value* storage,
                                          llvm::Type* joinType, bool explicitMove,
                                          const LLVMBackend::TypeAndValue& armType) {
            return !cxxTernaryDecl && use != ResultUse::Discard && !trueDefault
                && autoDeclTernary && !outerExpected.IsAlias && !compiler->currentFunctionReturnTV.IsAlias
                && value != nullptr && value->getType() == joinType
                && isAddressableLvalue(value, storage)
                && (explicitMove || !compiler->IsTempFieldValue(value)
                    || isOwnedTempField(value, storage, armType));
        };
        auto materializeCxxLvalueArm = [&]() {
            if (sharedCxxRetTemp != nullptr || trueValue == nullptr || falseValue == nullptr)
                return;
            if (trueCxxRetTemp != nullptr
                && isCopyableCxxLvalueArm(falseValue, falseStorage, trueValue->getType(),
                                           falseExplicitMove, falseShape.sourceType))
            {
                if (!compiler->EmitCxxCopyOrMoveConstruct(sharedCxxRetType, trueCxxRetTemp,
                        falseStorage, /*useMove*/ falseExplicitMove
                            || isOwnedTempField(falseValue, falseStorage, falseShape.sourceType),
                        "into a conditional expression"))
                    return;
                sharedCxxRetTemp = trueCxxRetTemp;
                compiler->RegisterOwnedStructTemp(sharedCxxRetTemp, sharedCxxRetType);
                falseStorage = sharedCxxRetTemp;
                falseValue = compiler->builder->CreateLoad(trueValue->getType(), sharedCxxRetTemp);
                falseAlias = false;   // now the copy in the temporary, no longer the referent
                return;
            }
            // The mirror: the FALSE arm is the temporary, so the copy goes at the true arm's end.
            auto* falseTemp = llvm::dyn_cast_or_null<llvm::AllocaInst>(falseStorage);
            auto* st = llvm::dyn_cast<llvm::StructType>(falseValue->getType());
            if (trueCxxRetTemp != nullptr || falseTemp == nullptr
                || falseStorage != compiler->lastCxxRetTemp_ || st == nullptr || !st->hasName()
                || !compiler->IsForeignNontrivialCxxReturnClass(st->getName().str())
                || !isCopyableCxxLvalueArm(trueValue, trueStorage, st, trueExplicitMove,
                                           trueShape.sourceType)
                || trueEnd == nullptr || cflat_llvm::GetTerminatorOrNull(trueEnd) != nullptr)
                return;
            const std::string typeName = st->getName().str();
            auto savedIP = compiler->builder->saveIP();
            compiler->builder->SetInsertPoint(trueEnd);
            const auto mark = compiler->MarkOwnedTemps();
            if (compiler->EmitCxxCopyOrMoveConstruct(typeName, falseTemp, trueStorage,
                    /*useMove*/ trueExplicitMove
                        || isOwnedTempField(trueValue, trueStorage, trueShape.sourceType),
                    "into a conditional expression"))
            {
                sharedCxxRetTemp = falseTemp;
                compiler->RegisterOwnedStructTemp(falseTemp, typeName);
                trueStorage = falseTemp;
                trueValue = compiler->builder->CreateLoad(st, falseTemp);
                trueAlias = false;
                compiler->FlushOwnedTempsSince(mark, nullptr, branchBlock);
                trueEnd = compiler->builder->GetInsertBlock();
            }
            compiler->builder->restoreIP(savedIP);
        };
        auto parseFalseArm = [&]() {
            compiler->SwitchToBlock(falseBlock);
            OwnershipControlScope armControlScope(compiler);
            BranchPostfixScope armPostfix(this);  // this arm's postfix ++/-- land in this arm only
            falseMark = compiler->MarkOwnedTemps();
            if (cxxTernaryDecl)
            {
                compiler->lastCxxRetTemp_ = nullptr;
                compiler->lastCxxRetValue_ = nullptr;
            }
            LLVMBackend::CastOccurrenceScope armScope(compiler);
            falseOcc = armScope.Id;
            std::optional<DeclExpectedTypeScope> expectedScope;
            if (falseDefault)
            {
                auto expected = expectedForDefault(trueValue, trueDefault);
                if (!expected.TypeName.empty())
                    expectedScope.emplace(&declExpectedType, expected,
                        isFunctionValueDestination(expected));
            }
            else if (functionValueDestination && use != ResultUse::Discard)
                expectedScope.emplace(&declExpectedType, outerExpected, true);
            std::optional<LambdaExpectedTypeRestoreGuard> lambdaArmScope;
            if (falseLambdaArm)
            {
                lambdaArmScope.emplace(&lambdaExpectedType);
                lambdaExpectedType = TernaryLambdaArmHint(slotLambdaType,
                    !falseFirst && !trueLambdaArm ? &trueShape : nullptr);
            }
            const bool falseNested = cxxTernaryDecl && use != ResultUse::Discard
                && (ArmTernaryThroughParens(expressionFalseCtx) != nullptr
                    || IsSoleCoalesceExpression(expressionFalseCtx));
            armNestedCxxTernary(falseNested);
            auto parsedFalse = parseTernaryDefaultArm(expressionFalseCtx, [&] {
                return parseFunctionDestinationConditionalArm(expressionFalseCtx, outerExpected);
            });
            auto falseTv = parsedFalse.first;
            convertScopedEnumArmToClass(falseTv, !falseFirst, trueShape, expressionTrueCtx);
            falseValue = falseTv.value;
            falseShape = falseTv;
            falseShape.isBitfieldLvalue = CxxArgumentLvalueKind(expressionFalseCtx) == 1
                && (falseTv.isBitfieldLvalue || falseTv.bitfieldStorage != nullptr);
            falseUnsigned = TernaryArmIsUnsigned(compiler, falseTv);
            falseStorage = falseTv.storage;
            // A NESTED `?:` arm publishes its own storage join on receiverStorage: a PHI
            // beside the value PHI names the selected object, so seed this arm from it.
            // An incomplete class read (`*q`) also names its object only there.
            if (falseStorage == nullptr && (llvm::isa_and_nonnull<llvm::PHINode>(falseValue)
                    || IsIncompleteRecordPoison(falseValue)))
                falseStorage = falseTv.receiverStorage;
            falseAlias = falseTv.isAlias;
            // Owning-call snapshot of the FALSE arm, right after it is emitted.
            const bool falseNestedOwned = falseValue != nullptr
                && falseValue == compiler->lastTernaryJoinValue && compiler->lastTernaryJoinArms != 0;
            if (falseShape.ownedCallArms != 0 || falseNestedOwned
                || compiler->ValueIsUniqueCallResult(falseValue))
                ownedCallArms |= 2;
            // A classified call result loaded from its sret slot is an rvalue, not a load.
            if (falseValue != nullptr && !compiler->IsProducedTempValue(falseValue))
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(falseValue))
                {
                    if (falseStorage == nullptr) falseStorage = load->getPointerOperand();
                    falseSlotRewritten = loadSlotRewrittenAfter(load)
                        || PlusPlus.count(load->getPointerOperand()) != 0;
                }
            falseAlias = falseAlias || compiler->IsAliasValue(falseValue);
            const int falseNestedState = takeNestedCxxTernaryArm(falseNested);
            restoreNestedDeclArm(falseNestedState, falseShape, falseValue,
                falseStorage, falseCxxTernaryDeclBuilt);
            if (falseNestedState == 2) cxxTernaryDeclFailed = nestedArmDeclFailed = true;
            adoptNestedDerivedArm(falseNestedState, falseDerived);
            falseTempField = compiler->IsTempFieldValue(falseValue);
            publishCxxCtorTemp(falseValue, falseStorage);
            if (falseValue != nullptr && falseValue == compiler->lastLoweredRetValue_)
                if (auto* st = llvm::dyn_cast<llvm::StructType>(falseValue->getType());
                    st != nullptr && st->hasName()
                    && (compiler->NeedsCxxLoweringType(st->getName().str())
                        || compiler->ReturnsViaNativeSret(st->getName().str())))
                    falseLoweredRetTemp =
                        llvm::dyn_cast_or_null<llvm::AllocaInst>(compiler->lastLoweredRetTemp_);
            falseJoinSlot = loweredJoinSlotOf(falseValue);
            if (!cxxTernaryDecl && use != ResultUse::Discard && falseStorage != nullptr
                && falseStorage == compiler->lastCxxRetTemp_
                && llvm::isa<llvm::AllocaInst>(falseStorage) && falseValue != nullptr)
                if (auto* st = llvm::dyn_cast<llvm::StructType>(falseValue->getType());
                    st != nullptr && st->hasName()
                    && compiler->IsForeignNontrivialCxxReturnClass(st->getName().str()))
                    falseCxxRetTemp = falseStorage;
            if (trueLoweredRetTemp != nullptr && falseValue != nullptr && trueValue != nullptr
                && falseValue == compiler->lastLoweredRetValue_
                && falseValue->getType() == trueValue->getType())
                if (auto* falseTemp =
                        llvm::dyn_cast_or_null<llvm::AllocaInst>(compiler->lastLoweredRetTemp_);
                    falseTemp != nullptr && falseTemp != trueLoweredRetTemp
                    && falseTemp->getAllocatedType() == trueLoweredRetTemp->getAllocatedType())
                {
                    falseTemp->replaceAllUsesWith(trueLoweredRetTemp);
                    falseTemp->eraseFromParent();
                    falseLoweredRetTemp = trueLoweredRetTemp;
                    sharedLoweredRetTemp = trueLoweredRetTemp;
                }
            // Outside a declaration the false arm's temporary becomes the true arm's, so the
            // join is ONE prvalue temporary; its own live flag guards the shared destructor.
            if (trueCxxRetTemp != nullptr && !trueDefault && trueValue != nullptr
                && retargetCxxArmTemp(falseValue, falseStorage, trueCxxRetTemp, trueValue->getType()))
            {
                sharedCxxRetTemp = trueCxxRetTemp;
                falseStorage = sharedCxxRetTemp;
                compiler->RegisterOwnedStructTemp(sharedCxxRetTemp, sharedCxxRetType);
            }
            materializeCxxLvalueArm();
            if (falseNestedState == 1)
            {
                ++cxxTernaryDeclArmsMoved;
                ++cxxTernaryDeclFreshArms;
            }
            else if (falseNestedState == 0)
            {
                falseCxxTernaryDeclBuilt = cxxTernaryArmBuiltInPlace(
                    falseValue, falseStorage, falseMark);
                if (!falseCxxTernaryDeclBuilt)
                    moveCxxTernaryArmIntoDecl(falseValue, falseStorage, falseMark,
                        falseExplicitMove,
                        falseShape.hasSourceType ? falseShape.sourceType.get() : InferTernaryArmType(falseValue),
                        falseDerived, falseCxxTernaryDeclDeferred,
                        falseCxxTernaryDeclBuilt);
            }
            if (ternaryDepth.IsOutermost() && !TernaryIsBinaryOperand(ctx)
                && falseValue != nullptr && !outerExpected.IsMove
                && !(outerExpected.IsOwningSink && compiler->OwningSinkConsumesConcrete(outerExpected)))
            {
                LLVMBackend::NamedVariable armNV;
                armNV.Primary = falseValue;
                armNV.BaseType = falseValue->getType();
                armNV.TypeAndValue = outerExpected;
                if (armNV.TypeAndValue.TypeName.empty())
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(falseValue->getType()); st && st->hasName())
                        armNV.TypeAndValue.TypeName = st->getName().str();
                armNV.TypeAndValue.Pointer = false;
                armNV.TypeAndValue.IsAlias = false;
                armNV.TypeAndValue.IsMove = false;
                normalizeOwningArmType(armNV);
                // A moved plain-struct arm passed by value: its bytes left the zeroed source, so a
                // per-arm temp owns them until the call returns, as for a produced arm.
                const std::string& armTypeName = armNV.TypeAndValue.TypeName;
                if (falseExplicitMove && inCallArgument_ && !movedReceiverArms
                    && falseValue->getType()->isStructTy()
                    && falseValue->getType()
                        != llvm::StructType::getTypeByName(*compiler->context, "string")
                    && compiler->IsDataStructure(armTypeName)
                    && !compiler->IsForeignNontrivialCxxClass(armTypeName)
                    && compiler->IsOwningValueType(armTypeName)
                    && compiler->GetType(armNV.TypeAndValue) == falseValue->getType())
                {
                    auto* movedTemp = compiler->AllocaAtEntry(falseValue->getType(), nullptr, "argtemp");
                    compiler->builder->CreateStore(falseValue, movedTemp);
                    compiler->RegisterOwnedStructTemp(movedTemp, armTypeName);
                    compiler->NoteArmOwnedSlot(falseValue, movedTemp);
                }
                else if (llvm::Value* armSlot = compiler->RegisterBorrowedOwningStructTemp(armNV, true))
                    compiler->NoteArmOwnedSlot(falseValue, armSlot);
            }
            keepUnconsumedMovedArm(falseKeepMove, falseValue, falseStorage, falseShape, falseMark,
                expressionFalseCtx);
            if (use == ResultUse::Discard)
            {
                const auto type = ternaryArmSourceType(falseShape, falseValue, falseStorage);
                deferFalseDiscardCxxTemps = !type.Pointer && compiler->IsCxxRecord(type.TypeName);
                if (!deferFalseDiscardCxxTemps)
                    compiler->FlushOwnedTempsSince(falseMark, nullptr, branchBlock);
            }
            else if (!falseCxxTernaryDeclDeferred)
                FinishTernaryArm(compiler, falseValue, falseMark, falseOwnedString, branchBlock,
                    falseExplicitMove);
            armPostfix.Flush();
            falseEnd = compiler->builder->GetInsertBlock();
            falseBonded = compiler->lastCallIsBonded;
            collectBondedStorage(falseBonded, falseStorage);
            collectBondedSources(falseBonded);
        };
        try
        {
            if (falseFirst)
            {
                parseFalseArm();
                falseTernaryMovedState = compiler->SaveMovedState();
                compiler->RestoreMovedState(ternaryPreMovedState);
                parseTrueArm();
                trueTernaryMovedState = compiler->SaveMovedState();
            }
            else
            {
                parseTrueArm();
                trueTernaryMovedState = compiler->SaveMovedState();
                compiler->RestoreMovedState(ternaryPreMovedState);
                parseFalseArm();
                falseTernaryMovedState = compiler->SaveMovedState();
            }
            if (functionValueDestination)
            {
                auto normalizeNullMacroArm = [&](llvm::Value*& value) {
                    if (value != nullptr && value->getType()->isPointerTy()
                        && compiler->IsNullFunctionSlotJoin(value))
                        value = llvm::ConstantPointerNull::get(
                            llvm::cast<llvm::PointerType>(value->getType()));
                };
                normalizeNullMacroArm(trueValue);
                normalizeNullMacroArm(falseValue);
            }
            resolveDerivedArm(trueDerived, falseDerived, trueEnd);
            resolveDerivedArm(falseDerived, trueDerived, falseEnd);
            const bool lvalueArmCandidate = (collapseThisLvalue(trueValue, trueStorage)
                    && collapseThisLvalue(falseValue, falseStorage)) && trueValue != nullptr
                && falseValue != nullptr && trueValue->getType() == falseValue->getType()
                && !trueValue->getType()->isPointerTy()
                && trueStorage != nullptr && falseStorage != nullptr
                && !isBorrowedTernaryArm(trueStorage) && !isBorrowedTernaryArm(falseStorage);
            if (lvalueArmCandidate)
            {
                compiler->RestoreMovedState(trueTernaryMovedState);
                markImplicitTernaryMove(trueStorage, trueValue);
                trueTernaryMovedState = compiler->SaveMovedState();
                compiler->RestoreMovedState(falseTernaryMovedState);
                markImplicitTernaryMove(falseStorage, falseValue);
                falseTernaryMovedState = compiler->SaveMovedState();
            }
            compiler->MergeMovedStates(trueTernaryMovedState, falseTernaryMovedState);
            if (use == ResultUse::Discard)
            {
                LLVMBackend::NamedVariable arm;
                arm.Primary = trueValue;
                DiagnoseDiscardedOwningReturn(ctx, arm);
                arm.Primary = falseValue;
                DiagnoseDiscardedOwningReturn(ctx, arm);
                // A `new` arm owns its object just as a call's owned return does.
                if (!IsCoalesceValueConsumed(ctx))
                for (llvm::Value* armValue : { trueValue, falseValue })
                    if (armValue != nullptr && armValue->getType()->isPointerTy()
                        && compiler->FindOwnedNewTemp(armValue) != nullptr)
                        LogErrorContext(ctx, "owning return value of 'new' must not be discarded; "
                            "bind it, move it, delete it, pass it on, or discard it explicitly with '_ ='");
            }
        }
        catch (...)
        {
            // An error thrown mid-arm leaves half-emitted blocks; terminate them so the module
            // still verifies when the error is caught (expect_error) and compilation continues.
            if (compiler->IsInsertBlockLive()) compiler->builder->CreateBr(resumeBlock);
            for (auto* bb : { trueBlock, falseBlock })
            {
                if (cflat_llvm::GetTerminatorOrNull(bb) != nullptr) continue;
                compiler->SwitchToBlock(bb);
                compiler->builder->CreateBr(resumeBlock);
            }
            compiler->SwitchToBlock(resumeBlock);
            // Drop, without emitting anything, whatever the aborted arms registered: those
            // entries are keyed to arm blocks and would otherwise outlive this expression.
            compiler->DiscardOwnedTempsSince(falseMark);
            if (!trueDefault || trueEnd != nullptr)
                compiler->DiscardOwnedTempsSince(trueMark);
            throw;
        }

        std::string constPrvalueJoinType; // class of a prvalue join beside a const place leaf
        // C++ makes a same-type conditional a prvalue when one arm is a prvalue. Copy the
        // corresponding lvalue arm into its own branch temporary before the join.
        if (!cxxTernaryDecl && use != ResultUse::Discard && trueValue != nullptr
            && falseValue != nullptr && trueValue->getType() == falseValue->getType())
            if (auto* classType = llvm::dyn_cast<llvm::StructType>(trueValue->getType());
                classType != nullptr && classType->hasName()
                && compiler->IsCxxRecord(classType->getName().str()))
            {
                const std::string typeName = classType->getName().str();
                auto isOwnedCxxTemp = [&](llvm::Value* value, llvm::Value* storage) {
                    if (storage == nullptr || value == nullptr) return false;
                    LLVMBackend::NamedVariable probe;
                    probe.Primary = value;
                    probe.Storage = storage;
                    probe.BaseType = value->getType();
                    probe.TypeAndValue.TypeName = typeName;
                    return compiler->IsOwnedTempValue(probe);
                };
                auto materializeArm = [&](bool trueArm, bool useMove, bool constSource = false) {
                    llvm::Value*& value = trueArm ? trueValue : falseValue;
                    llvm::Value*& storage = trueArm ? trueStorage : falseStorage;
                    LLVMBackend::TypedValue& shape = trueArm ? trueShape : falseShape;
                    bool& alias = trueArm ? trueAlias : falseAlias;
                    llvm::BasicBlock*& endBlock = trueArm ? trueEnd : falseEnd;
                    auto* temp = compiler->CreateAlloca(classType);
                    auto savedIP = compiler->builder->saveIP();
                    if (auto* term = cflat_llvm::GetTerminatorOrNull(endBlock))
                        compiler->builder->SetInsertPoint(term);
                    else
                        compiler->builder->SetInsertPoint(endBlock);
                    const auto mark = compiler->MarkOwnedTemps();
                    if (compiler->EmitCxxCopyOrMoveConstruct(typeName, temp, storage,
                            useMove, "into a conditional expression",
                            /*displayTypeName*/ std::string(), constSource))
                    {
                        compiler->RegisterOwnedStructTemp(temp, typeName);
                        value = compiler->builder->CreateLoad(classType, temp);
                        storage = temp;
                        shape.value = value;
                        shape.storage = temp;
                        shape.receiverStorage = temp;
                        shape.isRvalue = true;
                        alias = false;
                        compiler->FlushOwnedTempsSince(mark, value, branchBlock);
                        endBlock = compiler->builder->GetInsertBlock();
                    }
                    compiler->builder->restoreIP(savedIP);
                };
                // A nested join arm owns when every storage leaf is an unnamed owned class temp.
                auto isOwnedCxxJoinTemp = [&](llvm::Value* value, llvm::Value* storage) {
                    if (isOwnedCxxTemp(value, storage)) return true;
                    if (!llvm::isa_and_nonnull<llvm::PHINode>(storage)) return false;
                    llvm::SmallPtrSet<llvm::PHINode*, 16> visitedJoins;
                    return ForEachPointerPhiLeaf(storage, visitedJoins, [&](llvm::Value* leaf) {
                        auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(leaf);
                        return slot != nullptr && compiler->FindVariableByStorage(slot) == nullptr
                            && std::any_of(compiler->pendingOwnedStructTemps.begin(),
                                compiler->pendingOwnedStructTemps.end(),
                                [&](const auto& temp) { return temp.Alloca == slot; });
                    });
                };
                const bool trueTemp = isOwnedCxxTemp(trueValue, trueStorage);
                const bool falseTemp = isOwnedCxxTemp(falseValue, falseStorage);
                auto xvalueMemberArm = [&](bool trueArm, bool ownedTemp) {
                    llvm::Value* storage = trueArm ? trueStorage : falseStorage;
                    return !ownedTemp && llvm::isa_and_nonnull<llvm::GetElementPtrInst>(storage)
                        && compiler->IsFieldOfOwnedStructTemp(storage, trueArm ? trueValue : falseValue)
                        && !MemberOfRvalueReferenceJoin(trueArm ? static_cast<antlr4::tree::ParseTree*>(
                            expressionTrueCtx) : static_cast<antlr4::tree::ParseTree*>(expressionFalseCtx));
                };
                const bool trueMoveLvalueJoin = trueShape.isExplicitMove
                    && !falseShape.isExplicitMove && !falseShape.isRvalue;
                const bool falseMoveLvalueJoin = falseShape.isExplicitMove
                    && !trueShape.isExplicitMove && !trueShape.isRvalue;
                // The copied place arm is a plain class prvalue now, not the `T&` / alias it read.
                auto materializePlaceArm = [&](bool trueArm) {
                    LLVMBackend::TypedValue& shape = trueArm ? trueShape : falseShape;
                    llvm::Value* const before = trueArm ? trueValue : falseValue;
                    materializeArm(trueArm, false, lvalueJoinConst());
                    if ((trueArm ? trueValue : falseValue) == before) return;
                    if (shape.hasSourceType && shape.sourceType.get().IsCxxRef())
                        shape.sourceType = LLVMBackend::TypeAndValue{ .TypeName = typeName };
                    shape.isAlias = false;
                    if (lvalueJoinConst()) constPrvalueJoinType = typeName;
                };
                if (TernaryIsMemberReceiver(ctx) && trueMoveLvalueJoin)
                {
                    const bool joinConst = lvalueJoinConst();
                    materializeArm(true, !joinConst, joinConst);
                    materializeArm(false, false, joinConst);
                }
                else if (TernaryIsMemberReceiver(ctx) && falseMoveLvalueJoin)
                {
                    const bool joinConst = lvalueJoinConst();
                    materializeArm(true, false, joinConst);
                    materializeArm(false, !joinConst, joinConst);
                }
                else if (trueTemp && trueShape.isCxxSameTypeCastCopy && !falseTemp && !falseShape.isRvalue
                    && isAddressableLvalue(falseValue, falseStorage))
                    materializeArm(false, false);
                else if (falseTemp && falseShape.isCxxSameTypeCastCopy && !trueTemp && !trueShape.isRvalue
                    && isAddressableLvalue(trueValue, trueStorage))
                    materializeArm(true, false);
                /*
                 * TERNARY4: a member of an owned class temporary (`mkHH(6).h`) is an xvalue. Beside a
                 * prvalue or an unmoved place the join is a prvalue: the member moves into its own
                 * temporary and the place arm is copied, as clang does.
                 */
                else if (compiler->IsForeignNontrivialCxxClass(typeName)
                    && (xvalueMemberArm(true, trueTemp) || xvalueMemberArm(false, falseTemp))
                    && !(xvalueMemberArm(true, trueTemp) && xvalueMemberArm(false, falseTemp))
                    && !trueShape.isExplicitMove && !falseShape.isExplicitMove && !trueDefault && !falseDefault)
                {
                    const bool trueMember = xvalueMemberArm(true, trueTemp);
                    const bool otherOwned = trueMember ? isOwnedCxxJoinTemp(falseValue, falseStorage)
                        : isOwnedCxxJoinTemp(trueValue, trueStorage);
                    const bool otherPlace = trueMember
                        ? !falseShape.isRvalue && isAddressableLvalue(falseValue, falseStorage)
                        : !trueShape.isRvalue && isAddressableLvalue(trueValue, trueStorage);
                    if (otherOwned || otherPlace)
                    {
                        materializeArm(trueMember, true);
                        if (otherPlace) materializePlaceArm(!trueMember);
                    }
                }
                // Imported class prvalue arm beside an unmoved place: the join is a prvalue and the
                // place arm is copied, as clang does; a const leaf makes it a const prvalue.
                else if (compiler->IsForeignNontrivialCxxClass(typeName)
                    && isOwnedCxxJoinTemp(trueValue, trueStorage) && !falseTemp
                    && !falseShape.isRvalue && !falseShape.isExplicitMove
                    && !falseDefault
                    && isAddressableLvalue(falseValue, falseStorage))
                    materializePlaceArm(false);
                else if (compiler->IsForeignNontrivialCxxClass(typeName)
                    && isOwnedCxxJoinTemp(falseValue, falseStorage) && !trueTemp
                    && !trueShape.isRvalue && !trueShape.isExplicitMove
                    && !trueDefault
                    && isAddressableLvalue(trueValue, trueStorage))
                    materializePlaceArm(true);
            }

        // A C++ prvalue conditional used as a call argument (C++ or CFlat callee) or an operator operand
        // is the by-value parameter object: redirect every selected-arm producer to one slot.
        const bool nativeCxxByValueArgument = !outerExpected.TypeName.empty()
            && !outerExpected.Pointer && outerExpected.PointerDepth == 0
            && !outerExpected.IsAlias && !outerExpected.IsRvalueRef
            && compiler->IsForeignNontrivialCxxClass(
                compiler->ResolveTypeAlias(outerExpected.TypeName))
            && (IsDirectCallArgument(ctx) || IsCallArgumentThroughParens(ctx));
        // An unbound C++ free call names no parameter yet: one slot serves every binding clang picks.
        const bool unboundCxxFreeArgument = inCxxUnboundFreeCallArgument_
            && outerExpected.TypeName.empty()
            && (IsDirectCallArgument(ctx) || IsCallArgumentThroughParens(ctx));
        const bool cxxCallArgumentShape = (inCxxCallArgument_
                && IsWholeCxxCallArgumentShape(ctx, outerExpected))
            || nativeCxxByValueArgument || unboundCxxFreeArgument
            || IsParenthesizedBinaryOperandShape(ctx);
        if (!cxxTernaryDecl && use != ResultUse::Discard
            && cxxCallArgumentShape
            && trueValue != nullptr && falseValue != nullptr
            && trueValue->getType() == falseValue->getType()
            && !trueShape.isExplicitMove && !falseShape.isExplicitMove
            && trueShape.isRvalue && falseShape.isRvalue
            && !trueShape.isAlias && !falseShape.isAlias
            && !(trueShape.hasSourceType && trueShape.sourceType.get().IsCxxRef())
            && !(falseShape.hasSourceType && falseShape.sourceType.get().IsCxxRef()))
        {
            const auto trueType = ternaryArmSourceType(trueShape, trueValue, trueStorage);
            const auto falseType = ternaryArmSourceType(falseShape, falseValue, falseStorage);
            const std::string trueName = compiler->ResolveTypeAlias(trueType.TypeName);
            const std::string falseName = compiler->ResolveTypeAlias(falseType.TypeName);
            if (!trueName.empty() && trueName == falseName
                && compiler->IsForeignNontrivialCxxClass(trueName))
            {
                auto* objectType = compiler->GetType(
                    LLVMBackend::TypeAndValue{ .TypeName = trueName });
                std::vector<llvm::AllocaInst*> producerSlots;
                llvm::SmallPtrSet<llvm::PHINode*, 16> visitedStorageJoins;
                llvm::SmallPtrSet<llvm::AllocaInst*, 16> seenProducerSlots;
                auto collectProducerSlot = [&](llvm::Value* storage) {
                    auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(storage);
                    if (slot == nullptr) return false;
                    if (objectType == nullptr || slot->getAllocatedType() != objectType
                        || compiler->FindVariableByStorage(slot) != nullptr
                        || std::none_of(compiler->pendingOwnedStructTemps.begin(),
                            compiler->pendingOwnedStructTemps.end(), [&](const auto& temp) {
                                return temp.Alloca == slot
                                    && compiler->ResolveTypeAlias(temp.TypeName) == trueName;
                            })) return false;
                    if (seenProducerSlots.insert(slot).second) producerSlots.push_back(slot);
                    return true;
                };
                if (ForEachPointerPhiLeaf(trueStorage, visitedStorageJoins, collectProducerSlot)
                    && ForEachPointerPhiLeaf(falseStorage, visitedStorageJoins, collectProducerSlot)
                    && !producerSlots.empty()
                    && trueEnd != nullptr && falseEnd != nullptr
                    && cflat_llvm::GetTerminatorOrNull(trueEnd) == nullptr
                    && cflat_llvm::GetTerminatorOrNull(falseEnd) == nullptr)
                {
                    auto* resultSlot = compiler->AllocaAtEntry(
                        objectType, nullptr, "cxx.ternary.arg");
                    for (llvm::AllocaInst* slot : producerSlots)
                    {
                        compiler->NoteAdoptedNullConditionalSlot(slot, resultSlot);
                        slot->replaceAllUsesWith(resultSlot);
                        compiler->UnregisterOwnedStructTemp(slot);
                    }
                    compiler->builder->SetInsertPoint(trueEnd);
                    compiler->CreateJump(resumeBlock);
                    compiler->builder->SetInsertPoint(falseEnd);
                    compiler->CreateJump(resumeBlock);
                    compiler->SwitchToBlock(resumeBlock);
                    // A `?.` arm may build nothing, so its live flag follows the slot into the join.
                    auto* joinedLive = compiler->TakeNullConditionalJoinFlag(ncFlagMark, branchBlock, resultSlot);
                    if (joinedLive != nullptr)
                        compiler->MarkNullConditionalCallTemp(resultSlot);
                    compiler->RegisterOwnedStructTemp(resultSlot, trueName, joinedLive);
                    auto* result = compiler->CreateLoad(objectType, resultSlot);
                    result->setName("cxx.ternary.arg.value");
                    compiler->lastCxxRetTemp_ = resultSlot;
                    compiler->lastCxxRetValue_ = result;
                    LLVMBackend::TypedValue joined{ result, false };
                    joined.isRvalue = true;
                    joined.storage = resultSlot;
                    joined.receiverStorage = resultSlot;
                    joined.sourceType = LLVMBackend::TypeAndValue{ .TypeName = trueName };
                    // A copied const place leaf keeps clang's const composite (binds const T&, not T&&).
                    if (!constPrvalueJoinType.empty()) joined.sourceType.mut().ConstMask = 1u;
                    joined.sourceTypeName = trueName;
                    joined.hasSourceType = true;
                    consumeNewCxxTernaryElision(joined);
                    return joined;
                }
            }
        }

        // T306 r3: a default-only argument joins into the destination only when the other arm IS
        // that class. Any other arm type (a derived class, or a cast to another class) refuses here.
        if (cxxCallArgumentJoin && trueValue != nullptr && falseValue != nullptr)
        {
            const bool trueIsDefault = IsDefaultOnlyExpression(expressionTrueCtx);
            const bool falseIsDefault = IsDefaultOnlyExpression(expressionFalseCtx);
            llvm::Value* otherValue = trueIsDefault ? falseValue : trueValue;
            if (!(trueIsDefault && falseIsDefault)
                && otherValue->getType() != cxxTernaryDeclLlvmType())
            {
                antlr4::ParserRuleContext* defaultArmCtx = trueIsDefault ? expressionTrueCtx
                    : static_cast<antlr4::ParserRuleContext*>(expressionFalseCtx);
                antlr4::ParserRuleContext* otherArmCtx = trueIsDefault
                    ? static_cast<antlr4::ParserRuleContext*>(expressionFalseCtx) : expressionTrueCtx;
                // A place (named variable, field, deref) owns nothing here: the arms differ in TYPE.
                // A call result or other temporary lives in an unnamed slot and keeps the ownership text.
                llvm::Value* otherStorage = trueIsDefault ? falseStorage : trueStorage;
                const bool otherIsPlace = otherStorage != nullptr
                    && isAddressableLvalue(otherValue, otherStorage)
                    && !compiler->IsProducedTempValue(otherValue)
                    && (!llvm::isa<llvm::AllocaInst>(otherStorage)
                        || compiler->FindVariableByStorage(otherStorage) != nullptr);
                // Only a nontrivial C++ class temporary can own; a scalar, pointer or CFlat value is a type mismatch.
                const auto otherArmType = InferTernaryArmType(otherValue);
                const std::string otherSpelled = SpellType(*compiler, otherArmType);
                if (!otherIsPlace && otherSpelled.empty())
                    LogErrorContext(ctx, compiler->LocalizeMessage(
                        "'?:' arms differ in type: 'default' builds the argument type '{}', but '{}' is not "
                        "that type. Convert that arm to the argument type.",
                        { SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = cxxTernaryDeclType }),
                          CollapsedSourceText(otherArmCtx) }));
                else if (otherIsPlace || !compiler->IsForeignNontrivialCxxClass(otherArmType.TypeName))
                    LogErrorContext(ctx, compiler->LocalizeMessage(
                        "'?:' arms differ in type: '{}' is a '{}', but 'default' builds the argument type "
                        "'{}'. Convert that arm to the argument type.",
                        { CollapsedSourceText(otherArmCtx),
                          otherSpelled,
                          SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = cxxTernaryDeclType }) }));
                else
                    ReportMixedOwnershipTernaryJoin(otherArmCtx, defaultArmCtx, ctx);
            }
        }
        enum class CxxValueJoinResult { NotApplicable, DeclarationBuilt, CallArgumentBuilt };
        LLVMBackend::TypedValue cxxCallArgumentValue;
        std::vector<LLVMBackend::ConditionalMoveSource> cxxCallArgumentMoveSources;
        auto collectCallArgumentMoveSources = [&](const LLVMBackend::TypedValue& shape,
                                                   llvm::Value* value, llvm::Value* storage,
                                                   llvm::BasicBlock* armBlock) {
            auto appendUnique = [&](const LLVMBackend::ConditionalMoveSource& source) {
                auto existing = std::find_if(cxxCallArgumentMoveSources.begin(),
                    cxxCallArgumentMoveSources.end(), [&](const auto& candidate) {
                        return candidate.Storage == source.Storage
                            && candidate.ArmBlock == source.ArmBlock
                            && candidate.CallerName == source.CallerName;
                    });
                if (existing == cxxCallArgumentMoveSources.end())
                    cxxCallArgumentMoveSources.push_back(source);
            };
            for (const auto& source : shape.conditionalMoveSources) appendUnique(source);
            if (!shape.isExplicitMove || armBlock == nullptr || value == nullptr) return;
            if (storage == nullptr) storage = shape.receiverStorage;
            if (storage == nullptr) return;
            const std::string sourceName = shape.sourceCallerName.empty()
                ? compiler->FindVariableNameByStorage(storage) : shape.sourceCallerName.get();
            if (sourceName.empty()) return;
            LLVMBackend::ConditionalMoveSource source;
            source.Storage = storage;
            source.ValueType = value->getType();
            source.ArmBlock = armBlock;
            source.CallerName = sourceName;
            source.FieldName = shape.sourceFieldName;
            source.IsElementAccess = shape.sourceIsElementAccess;
            source.MoveParamSinkArgument = true;
            source.MovePathKey = shape.sourceMovePathKey;
            source.MovePathHasDynamicIndex = shape.sourceMovePathHasDynamicIndex;
            source.PointeeMove = shape.sourceIsPointeeMove;
            source.IsExplicitMove = true;
            appendUnique(source);
        };
        auto lowerMixedCxxValueJoin = [&]() {
            if (use == ResultUse::Discard || trueValue == nullptr || falseValue == nullptr
                || trueValue->getType()->isVoidTy() || falseValue->getType()->isVoidTy())
                return CxxValueJoinResult::NotApplicable;
            auto trueType = ternaryArmSourceType(trueShape, trueValue, trueStorage);
            auto falseType = ternaryArmSourceType(falseShape, falseValue, falseStorage);
            auto rvalueRefClassArm = [&](const LLVMBackend::TypeAndValue& type,
                                         const LLVMBackend::TypedValue& shape,
                                         llvm::Value* value) {
                return type.Pointer && type.IsRvalueRef && !type.ElemPointer
                    && type.PointerDepth <= 1 && shape.isRvalue && value != nullptr
                    && value->getType()->isPointerTy();
            };
            const bool trueRvalueRef = rvalueRefClassArm(trueType, trueShape, trueValue);
            const bool falseRvalueRef = rvalueRefClassArm(falseType, falseShape, falseValue);
            if ((trueType.TypeName.empty() && !trueType.IsCxxNullptrT)
                || (falseType.TypeName.empty() && !falseType.IsCxxNullptrT)
                || trueType.IsArrayView || falseType.IsArrayView
                || trueType.IsInterface || falseType.IsInterface
                || trueType.IsUnique || falseType.IsUnique)
                return CxxValueJoinResult::NotApplicable;
            const std::string trueName = compiler->ResolveTypeAlias(trueType.TypeName);
            const std::string falseName = compiler->ResolveTypeAlias(falseType.TypeName);
            auto plainCxxClassPointer = [&](const LLVMBackend::TypeAndValue& type,
                                            const std::string& name, bool rvalueRef) {
                return type.Pointer && !rvalueRef && !type.ElemPointer
                    && type.PointerDepth <= 1 && compiler->IsCxxRecord(name);
            };
            const bool trueClassPointer = plainCxxClassPointer(trueType, trueName, trueRvalueRef);
            const bool falseClassPointer = plainCxxClassPointer(falseType, falseName, falseRvalueRef);
            const bool pointerClassPair = trueClassPointer != falseClassPointer;
            const bool nullptrClassPair = (trueType.IsCxxNullptrT && compiler->IsCxxRecord(falseName))
                || (falseType.IsCxxNullptrT && compiler->IsCxxRecord(trueName));
            if ((trueType.Pointer || falseType.Pointer) && !pointerClassPair
                && !trueRvalueRef && !falseRvalueRef)
                return CxxValueJoinResult::NotApplicable;
            if ((trueType.Pointer && !trueRvalueRef && !trueClassPointer)
                || (falseType.Pointer && !falseRvalueRef && !falseClassPointer))
                return CxxValueJoinResult::NotApplicable;
            using CxxArmCategory = LLVMBackend::CxxArmCategory;
            auto armCategory = [&](const LLVMBackend::TypedValue& shape) {
                if (shape.storage != nullptr
                    && (shape.storage == trueCxxRetTemp || shape.storage == falseCxxRetTemp))
                    return CxxArmCategory::Prvalue;
                if (shape.isExplicitMove) return CxxArmCategory::Xvalue;
                if (!shape.isRvalue) return CxxArmCategory::Lvalue;
                if (shape.hasSourceType && shape.sourceType.get().IsRvalueRef)
                    return CxxArmCategory::Xvalue;
                if (shape.hasSourceType && shape.sourceType.get().IsCxxRef())
                    return CxxArmCategory::Lvalue;
                return CxxArmCategory::Prvalue;
            };
            CxxArmCategory trueCategory = armCategory(trueShape);
            CxxArmCategory falseCategory = armCategory(falseShape);
            if (!nullptrClassPair && (trueName.empty() || falseName.empty()
                || !compiler->IsCxxRecord(trueName) || !compiler->IsCxxRecord(falseName)))
                return CxxValueJoinResult::NotApplicable;
            const bool sameClass = trueName == falseName;
            const bool lvalueXvalueMix = (trueCategory == CxxArmCategory::Lvalue
                    && falseCategory == CxxArmCategory::Xvalue)
                || (trueCategory == CxxArmCategory::Xvalue
                    && falseCategory == CxxArmCategory::Lvalue);
            const bool prvalueXvalueMix = (trueCategory == CxxArmCategory::Prvalue
                    && falseCategory == CxxArmCategory::Xvalue)
                || (trueCategory == CxxArmCategory::Xvalue
                    && falseCategory == CxxArmCategory::Prvalue);
            if (sameClass && !pointerClassPair && !lvalueXvalueMix
                && !(trueCategory == CxxArmCategory::Xvalue
                    && falseCategory == CxxArmCategory::Xvalue)
                && !prvalueXvalueMix)
                return CxxValueJoinResult::NotApplicable;

            const bool callArgument = !cxxTernaryDecl && inCallArgument_
                && !cxxTernaryCallPrefixIncompatible_
                && ternaryDepth.IsOutermost()
                && (outerExpected.TypeName.empty()
                    || ((!outerExpected.Pointer && !outerExpected.IsAlias
                            && !outerExpected.IsRvalueRef)
                        || (outerExpected.IsCxxRef()
                            && outerExpected.PointerDepth == 0))
                        && compiler->IsForeignNontrivialCxxClass(
                            compiler->ResolveTypeAlias(outerExpected.TypeName)))
                && IsWholeCxxCallArgumentShape(ctx, outerExpected);
            const bool callThroughSink = callArgument && cxxTernaryCallSink_ != nullptr;
            const bool rvalueRefValueJoin = trueRvalueRef || falseRvalueRef;

            auto bindRvalueRefArm = [&](LLVMBackend::TypeAndValue& type, llvm::Value*& value,
                                        llvm::Value*& storage, llvm::BasicBlock* endBlock) {
                type.Pointer = false;
                type.PointerDepth = 0;
                type.IsRvalueRef = false;
                storage = value;
                auto savedIP = compiler->builder->saveIP();
                compiler->builder->SetInsertPoint(endBlock);
                value = compiler->CreateLoad(compiler->GetType(type), storage);
                compiler->builder->restoreIP(savedIP);
            };
            if (rvalueRefClassArm(trueType, trueShape, trueValue))
                bindRvalueRefArm(trueType, trueValue, trueStorage, trueEnd);
            if (rvalueRefClassArm(falseType, falseShape, falseValue))
                bindRvalueRefArm(falseType, falseValue, falseStorage, falseEnd);
            trueType.TypeName = trueName;
            falseType.TypeName = falseName;

            using Kind = LLVMBackend::CxxTernaryVerdict::Kind;
            LLVMBackend::CxxTernaryVerdict verdict;
            verdict = compiler->ClassifyCxxTernary(
                trueType, trueCategory, falseType, falseCategory);
            if (verdict.kind == Kind::Ambiguous)
                LogErrorContext(ctx, std::format(
                    "ternary branches have ambiguous C++ conversions between '{}' and '{}'",
                    compiler->DisplayCxxClassName(trueName),
                    compiler->DisplayCxxClassName(falseName)));
            if (verdict.kind == Kind::Ill)
            {
                if (callArgument)
                    LogErrorContext(ctx, std::format(
                        "ternary branches have no common C++ type: '{}' and '{}'",
                        compiler->DisplayCxxClassName(trueName),
                        compiler->DisplayCxxClassName(falseName)));
                return CxxValueJoinResult::NotApplicable;
            }
            if (!cxxTernaryDecl && (pointerClassPair || nullptrClassPair)
                && !verdict.resultIsClass)
            {
                const auto& pointerResultType = verdict.hasResultType
                    ? verdict.resultType : (verdict.resultIsTrue ? trueType : falseType);
                const std::string& classArmName = trueType.IsCxxNullptrT ? falseName
                    : falseType.IsCxxNullptrT ? trueName : trueType.Pointer ? falseName : trueName;
                if (!convertClassArmToPointer(trueType, trueValue,
                        trueStorage, trueShape, trueEnd,
                        trueCategory != CxxArmCategory::Lvalue, trueAlias, pointerResultType)
                    || !convertClassArmToPointer(falseType, falseValue,
                        falseStorage, falseShape, falseEnd,
                        falseCategory != CxxArmCategory::Lvalue, falseAlias, pointerResultType))
                    LogErrorContext(ctx, std::format(
                        "cannot convert C++ class '{}' to pointer '{}' in conditional expression",
                        compiler->DisplayCxxClassName(classArmName),
                        SpellType(*compiler, pointerResultType)));
                return CxxValueJoinResult::NotApplicable;
            }
            const bool pointerClassValueJoin = (pointerClassPair || nullptrClassPair)
                && verdict.resultIsClass;
            if (cxxTernaryDecl && !trueCxxTernaryDeclDeferred
                && !falseCxxTernaryDeclDeferred && !rvalueRefValueJoin
                && !pointerClassValueJoin)
                return CxxValueJoinResult::NotApplicable;
            if (!cxxTernaryDecl && !callArgument && !rvalueRefValueJoin
                && !pointerClassValueJoin)
                return CxxValueJoinResult::NotApplicable;
            const std::string resultName = compiler->ResolveTypeAlias(
                verdict.resultIsTrue ? trueType.TypeName : falseType.TypeName);
            std::unordered_map<std::string, bool> byValueCtorMemo;
            auto hasUniqueLvalueByValueConversion = [&](const std::string& sourceName) {
                auto found = byValueCtorMemo.find(sourceName);
                if (found != byValueCtorMemo.end()) return found->second;
                const bool unique = compiler->FindUniqueByValueConvertingCtor(resultName, sourceName);
                byValueCtorMemo.emplace(sourceName, unique);
                return unique;
            };
            const bool lvalueByValueConversion =
                (trueCategory == CxxArmCategory::Lvalue
                    && hasUniqueLvalueByValueConversion(trueName))
                || (falseCategory == CxxArmCategory::Lvalue
                    && hasUniqueLvalueByValueConversion(falseName));
            // CFlat callees keep the legacy lowering for lvalue by-value conversions; C++ callees
            // without a sink (methods, ctors) take the join below, like clang (MIXRES).
            if (callArgument && !callThroughSink && lvalueByValueConversion && !inCxxCallArgument_)
                return CxxValueJoinResult::NotApplicable;
            const std::string targetName = cxxTernaryDecl
                ? compiler->ResolveTypeAlias(cxxTernaryDeclType)
                : outerExpected.TypeName.empty()
                    || compiler->ResolveTypeAlias(outerExpected.TypeName) == "auto" ? resultName
                : compiler->ResolveTypeAlias(outerExpected.TypeName);
            if (resultName.empty() || resultName != targetName)
                return CxxValueJoinResult::NotApplicable;
            llvm::Type* resultObject = compiler->GetType(
                LLVMBackend::TypeAndValue{ .TypeName = resultName });
            if (resultObject == nullptr || !resultObject->isSized())
                return CxxValueJoinResult::NotApplicable;
            const bool lvalueReferenceJoin = verdict.kind == Kind::LvalueRef
                && trueCategory == CxxArmCategory::Lvalue
                && falseCategory == CxxArmCategory::Lvalue;
            const bool xvalueReferenceJoin = sameClass && verdict.kind == Kind::XvalueRef
                && trueCategory == CxxArmCategory::Xvalue
                && falseCategory == CxxArmCategory::Xvalue;
            const std::string callSinkReturnName = compiler->ResolveTypeAlias(
                cxxTernaryCallSinkReturnType_.TypeName);
            const bool callSinkReturnsClass = !callSinkReturnName.empty()
                && compiler->IsCxxRecord(callSinkReturnName);
            const bool directByValueXvalueJoin = callArgument && xvalueReferenceJoin
                && callThroughSink && !outerExpected.IsCxxRef()
                && !cxxTernaryCallSinkTakesReference_;
            // Keep direct by-value xvalue joins on the legacy sink path and bookkeeping.
            if (callThroughSink && !callSinkReturnsClass && !directByValueXvalueJoin)
            {
                collectCallArgumentMoveSources(trueShape, trueValue, trueStorage, trueEnd);
                collectCallArgumentMoveSources(falseShape, falseValue, falseStorage, falseEnd);
            }
            if (callArgument && ((outerExpected.IsCxxRef() && lvalueReferenceJoin)
                || (xvalueReferenceJoin && !directByValueXvalueJoin)))
            {
                auto lowerReferenceAddress = [&](bool trueArm) -> llvm::Value* {
                    const auto& armType = trueArm ? trueType : falseType;
                    llvm::Value*& address = trueArm ? trueStorage : falseStorage;
                    const auto& armValue = trueArm ? trueValue : falseValue;
                    if (address == nullptr || armValue == nullptr) return nullptr;
                    if (compiler->ResolveTypeAlias(armType.TypeName) != resultName)
                    {
                        LLVMBackend::NamedVariable source;
                        source.Primary = armValue;
                        source.Storage = address;
                        source.BaseType = armValue->getType();
                        source.TypeAndValue = armType;
                        source.IsRvalue = xvalueReferenceJoin;
                        if (!compiler->LowerCxxReferenceToBase(armType.TypeName, resultName,
                                                               source, address))
                            return nullptr;
                    }
                    return address;
                };
                if (trueEnd == nullptr || falseEnd == nullptr)
                    return CxxValueJoinResult::NotApplicable;
                std::array<llvm::Value*, 2> addresses{};
                std::array<llvm::BasicBlock*, 2> incomingBlocks{};
                for (bool trueArm : { true, false })
                {
                    llvm::BasicBlock* endBlock = trueArm ? trueEnd : falseEnd;
                    compiler->builder->SetInsertPoint(endBlock);
                    // `move a` of a CFlat-declared class zeroed `a`: the callee binds the object
                    // itself, so restore it; it stays a live moved-from object (destroyed later).
                    llvm::Value* armSource = trueArm ? trueStorage : falseStorage;
                    llvm::Value* armBytes = trueArm ? trueValue : falseValue;
                    if (xvalueReferenceJoin && (trueArm ? trueExplicitMove : falseExplicitMove)
                        && armSource != nullptr && armBytes != nullptr
                        && armBytes->getType()->isStructTy()
                        && compiler->IsDataStructure((trueArm ? trueType : falseType).TypeName))
                    {
                        compiler->builder->CreateStore(armBytes, armSource);
                        compiler->MarkStorageNotExplicitlyMovedNull(armSource);
                    }
                    llvm::Value* address = lowerReferenceAddress(trueArm);
                    if (address == nullptr) return CxxValueJoinResult::NotApplicable;
                    const size_t index = trueArm ? 0 : 1;
                    addresses[index] = address;
                    incomingBlocks[index] = compiler->builder->GetInsertBlock();
                }
                compiler->SwitchToBlock(resumeBlock);
                auto* resultAddress = compiler->builder->CreatePHI(
                    cflat_llvm::PointerTo(resultObject), 2, "cxx.ternary.lvalue");
                resultAddress->addIncoming(addresses[0], incomingBlocks[0]);
                resultAddress->addIncoming(addresses[1], incomingBlocks[1]);
                for (llvm::BasicBlock* incoming : incomingBlocks)
                {
                    compiler->builder->SetInsertPoint(incoming);
                    if (cflat_llvm::GetTerminatorOrNull(incoming) == nullptr)
                        compiler->CreateJump(resumeBlock);
                }
                compiler->SwitchToBlock(resumeBlock);
                auto* joined = compiler->CreateLoad(resultObject, resultAddress);
                joined->setName(xvalueReferenceJoin
                    ? "cxx.ternary.xvalue.value" : "cxx.ternary.lvalue.value");
                cxxCallArgumentValue = LLVMBackend::TypedValue{ joined, false };
                cxxCallArgumentValue.storage = resultAddress;
                cxxCallArgumentValue.isRvalue = xvalueReferenceJoin;
                cxxCallArgumentValue.isExplicitMove = xvalueReferenceJoin;
                cxxCallArgumentValue.sourceType.mut().TypeName = resultName;
                const bool constResult = CxxTernaryArmConst(trueType)
                    || CxxTernaryArmConst(falseType);
                if (constResult)
                    cxxCallArgumentValue.sourceType.mut().ConstMask = 1;
                cxxCallArgumentValue.sourceType.mut().IsMove = xvalueReferenceJoin && !constResult;
                cxxCallArgumentValue.hasSourceType = true;
                return CxxValueJoinResult::CallArgumentBuilt;
            }
            std::string callReturnSpelling;
            llvm::Type* callReturnType = nullptr;
            if (callThroughSink)
            {
                callReturnType = cxxTernaryCallSink_->getReturnType();
                // A void callee's sink returns no value: both arms are the void call itself.
                const bool voidSink = callReturnType != nullptr && callReturnType->isVoidTy();
                const unsigned sinkArity = cxxTernaryCallSink_->arg_size();
                if (callReturnType == nullptr || callReturnType->isAggregateType()
                    || (sinkArity != 1 && sinkArity != 2)
                    || !cxxTernaryCallSink_->getFunctionType()->getParamType(0)->isPointerTy())
                    return CxxValueJoinResult::NotApplicable;
                if (sinkArity == 2
                    && (cxxTernaryCallSinkEnvironment_ == nullptr
                        || !cxxTernaryCallSink_->getFunctionType()->getParamType(1)->isPointerTy()))
                    return CxxValueJoinResult::NotApplicable;
                if (voidSink) callReturnSpelling = "void";
                else if (cxxTernaryCallSinkReturnType_.TypeName.empty()
                    || !compiler->CxxSpellingForCflatType(
                        cxxTernaryCallSinkReturnType_.TypeName, callReturnSpelling))
                    return CxxValueJoinResult::NotApplicable;
            }
            const bool callerOwnsSinkResult = callThroughSink && !lvalueByValueConversion
                && (cxxTernaryCallSinkTakesReference_
                    || !compiler->IsCxxParamDestroyedInCallee(resultName));
            llvm::Value* resultSlot = cxxTernaryDecl ? cxxTernaryDeclDest
                : callThroughSink && !callerOwnsSinkResult ? nullptr
                : compiler->AllocaAtEntry(resultObject, nullptr, "cxx.ternary.arg");
            if (resultSlot == nullptr && !callThroughSink)
                return CxxValueJoinResult::NotApplicable;

            auto lowerArm = [&](bool trueArm, bool alreadyBuilt) {
                if (alreadyBuilt) return true;
                LLVMBackend::TypedValue& shape = trueArm ? trueShape : falseShape;
                llvm::Value*& value = trueArm ? trueValue : falseValue;
                llvm::Value*& storage = trueArm ? trueStorage : falseStorage;
                llvm::BasicBlock*& endBlock = trueArm ? trueEnd : falseEnd;
                const auto& armType = trueArm ? trueType : falseType;
                const auto armKind = trueArm ? trueCategory : falseCategory;
                const bool armIsCxxRetTemp = storage != nullptr
                    && storage == (trueArm ? trueCxxRetTemp : falseCxxRetTemp);
                if (endBlock == nullptr) return false;
                auto savedIP = compiler->builder->saveIP();
                compiler->builder->SetInsertPoint(endBlock);
                LLVMBackend::NamedVariable arm;
                arm.Primary = value;
                arm.Storage = storage;
                arm.BaseType = value != nullptr ? value->getType() : nullptr;
                arm.TypeAndValue = armType;
                arm.IsRvalue = armKind != CxxArmCategory::Lvalue;
                const auto& armMark = trueArm ? trueMark : falseMark;
                std::vector<llvm::Value*> callerOwnedProducerSlots;
                auto tracksByValueConversion = [&](const LLVMBackend::TypeAndValue& sourceType,
                                                    const std::string& sourceName) {
                    const bool calleeDestroysSource =
                        compiler->IsCxxParamDestroyedInCallee(sourceName);
                    if ((!callArgument && !calleeDestroysSource)
                        || sourceType.Pointer || sourceType.ElemPointer
                        || (armKind != CxxArmCategory::Prvalue && !armIsCxxRetTemp
                            && armKind != CxxArmCategory::Lvalue)
                        || sourceName == resultName)
                        return false;
                    return hasUniqueLvalueByValueConversion(sourceName)
                        && !compiler->HasImplicitClassConversionOperator(sourceName);
                };
                const bool trackConvertedProducer = tracksByValueConversion(armType,
                    compiler->ResolveTypeAlias(armType.TypeName));
                if (!compiler->LowerCxxTernaryArm(arm, trueType, trueCategory,
                        falseType, falseCategory, trueArm, verdict, false, resultSlot,
                        callThroughSink ? cxxTernaryCallSink_ : nullptr, callReturnSpelling,
                        &callerOwnedProducerSlots,
                        trackConvertedProducer,
                        callThroughSink ? cxxTernaryCallSinkEnvironment_ : nullptr,
                        callThroughSink && cxxTernaryCallSinkTakesReference_))
                {
                    compiler->builder->restoreIP(savedIP);
                    return false;
                }
                if (trackConvertedProducer
                    && compiler->IsCxxParamDestroyedInCallee(
                        compiler->ResolveTypeAlias(armType.TypeName)))
                {
                    llvm::SmallPtrSet<llvm::PHINode*, 16> visitedProducerJoins;
                    auto unregisterProducer = [&](llvm::Value* slot) {
                        compiler->UnregisterOwnedStructTemp(slot);
                        return true;
                    };
                    for (llvm::Value* slot : callerOwnedProducerSlots)
                        ForEachPointerPhiLeaf(slot, visitedProducerJoins, unregisterProducer, true);
                    callerOwnedProducerSlots.clear();
                }
                llvm::Value* keepCallerOwnedProducer = nullptr;
                // Keep ledger order so reverse cleanup preserves C++ temporary interleaving.
                auto hoistArmStructTemps = [&](size_t from, llvm::Value* keep) {
                    for (size_t i = from; i < compiler->pendingOwnedStructTemps.size(); ++i)
                    {
                        auto& temp = compiler->pendingOwnedStructTemps[i];
                        if (temp.Alloca == nullptr || temp.Alloca == keep) continue;
                        compiler->HoistOwnedStructTempTo(temp, branchBlock);
                    }
                };
                if (callerOwnedProducerSlots.size() == 1)
                {
                    keepCallerOwnedProducer = callerOwnedProducerSlots.front();
                    if (!compiler->IsOwnedStructTempSince(armMark, keepCallerOwnedProducer))
                        compiler->RegisterOwnedStructTemp(keepCallerOwnedProducer, armType.TypeName);
                    auto producer = std::find_if(compiler->pendingOwnedStructTemps.begin(),
                        compiler->pendingOwnedStructTemps.end(), [&](const auto& temp) {
                            return temp.Alloca == keepCallerOwnedProducer;
                        });
                    if (producer != compiler->pendingOwnedStructTemps.end())
                        compiler->HoistOwnedStructTempTo(*producer, branchBlock);
                }
                else
                {
                    size_t insertAt = armMark.Structs;
                    LLVMBackend::OwnedTempMark armFlushMark = armMark;
                    for (llvm::Value* slot : callerOwnedProducerSlots)
                    {
                        // Each leaf of an inner join keeps its own arm's live flag: an unflagged
                        // re-registration would destroy the never-built leaf too.
                        llvm::Value* leafLive = nullptr;
                        for (size_t i = armMark.Structs;
                             i < compiler->pendingOwnedStructTemps.size(); ++i)
                            if (compiler->pendingOwnedStructTemps[i].Alloca == slot)
                                leafLive = compiler->pendingOwnedStructTemps[i].LiveFlag;
                        if (compiler->IsOwnedStructTempSince(armMark, slot))
                            compiler->ReleaseOwnedStructTempInPlace(slot);
                        compiler->RegisterOwnedCxxParamTempAt(slot, armType.TypeName, insertAt++,
                            leafLive);
                    }
                    for (llvm::Value* slot : callerOwnedProducerSlots)
                    {
                        auto producer = std::find_if(compiler->pendingOwnedStructTemps.rbegin(),
                            compiler->pendingOwnedStructTemps.rend(), [&](const auto& temp) {
                                return temp.Alloca == slot;
                            });
                        if (producer != compiler->pendingOwnedStructTemps.rend())
                            compiler->HoistOwnedStructTempTo(*producer, branchBlock);
                    }
                    armFlushMark.Structs = insertAt;
                    hoistArmStructTemps(armFlushMark.Structs, nullptr);
                    armFlushMark.Structs = compiler->pendingOwnedStructTemps.size();
                    compiler->FlushOwnedTempsSince(armFlushMark, nullptr, branchBlock);
                }
                if (callerOwnedProducerSlots.size() <= 1)
                {
                    auto armOtherTempsMark = armMark;
                    hoistArmStructTemps(armOtherTempsMark.Structs, keepCallerOwnedProducer);
                    armOtherTempsMark.Structs = compiler->pendingOwnedStructTemps.size();
                    compiler->FlushOwnedTempsSince(armOtherTempsMark,
                        keepCallerOwnedProducer, branchBlock);
                }
                value = arm.Primary;
                storage = arm.Storage;
                shape.value = value;
                shape.storage = storage;
                shape.receiverStorage = storage;
                shape.sourceType = LLVMBackend::TypeAndValue{ .TypeName = resultName };
                shape.sourceTypeName = resultName;
                shape.hasSourceType = true;
                shape.isRvalue = true;
                shape.isAlias = false;
                if (trueArm) trueAlias = false;
                else falseAlias = false;
                endBlock = compiler->builder->GetInsertBlock();
                compiler->builder->restoreIP(savedIP);
                return true;
            };
            if (!lowerArm(true, cxxTernaryDecl && trueCxxTernaryDeclBuilt)
                || !lowerArm(false, cxxTernaryDecl && falseCxxTernaryDeclBuilt))
                LogErrorContext(ctx, std::format(
                    "cannot lower the common C++ conditional type '{}' into its destination",
                    compiler->DisplayCxxClassName(resultName)));

            if (cxxTernaryDecl)
            {
                trueCxxTernaryDeclBuilt = true;
                falseCxxTernaryDeclBuilt = true;
                cxxTernaryDeclArmsMoved = 2;
                cxxTernaryDeclFreshArms = 2;
                cxxTernaryDeclFailed = false;
                return CxxValueJoinResult::DeclarationBuilt;
            }

            for (llvm::BasicBlock* endBlock : { trueEnd, falseEnd })
            {
                if (endBlock == nullptr || cflat_llvm::GetTerminatorOrNull(endBlock) != nullptr)
                    continue;
                compiler->builder->SetInsertPoint(endBlock);
                compiler->CreateJump(resumeBlock);
            }
            compiler->SwitchToBlock(resumeBlock);
            if (callThroughSink)
            {
                if (callerOwnsSinkResult)
                    compiler->RegisterOwnedStructTemp(resultSlot, resultName);
                // No PHI for a void result: the true arm's void call stands for the expression, and
                // only its type is read (no value flows out of the join).
                llvm::Value* joined = trueValue;
                if (!callReturnType->isVoidTy())
                {
                    auto* phi = compiler->builder->CreatePHI(callReturnType, 2,
                        "cxx.ternary.call.result");
                    phi->addIncoming(trueValue, trueEnd);
                    phi->addIncoming(falseValue, falseEnd);
                    joined = phi;
                }
                cxxTernaryCallResult_ = joined;
                cxxTernaryCallResultType_ = cxxTernaryCallSinkReturnType_;
                cxxTernaryCallConsumed_ = true;
                cxxCallArgumentValue = LLVMBackend::TypedValue{ joined, false };
                cxxCallArgumentValue.sourceType = cxxTernaryCallSinkReturnType_;
                cxxCallArgumentValue.hasSourceType = true;
                return CxxValueJoinResult::CallArgumentBuilt;
            }
            auto* joined = compiler->CreateLoad(resultObject, resultSlot);
            joined->setName("cxx.ternary.arg.value");
            auto* joinedLive = llvm::isa<llvm::AllocaInst>(resultSlot)
                ? compiler->TakeNullConditionalJoinFlag(ncFlagMark, branchBlock,
                      llvm::cast<llvm::AllocaInst>(resultSlot))
                : nullptr;
            compiler->RegisterOwnedStructTemp(resultSlot, resultName, joinedLive);
            compiler->lastCxxRetTemp_ = resultSlot;
            compiler->lastCxxRetValue_ = joined;
            cxxCallArgumentValue = LLVMBackend::TypedValue{ joined, false };
            cxxCallArgumentValue.isRvalue = true;
            cxxCallArgumentValue.storage = resultSlot;
            cxxCallArgumentValue.sourceType.mut().TypeName = resultName;
            cxxCallArgumentValue.hasSourceType = true;
            return CxxValueJoinResult::CallArgumentBuilt;
        };
        const auto cxxValueJoinResult = lowerMixedCxxValueJoin();
        if (cxxValueJoinResult == CxxValueJoinResult::CallArgumentBuilt)
        {
            cxxCallArgumentValue.conditionalMoveSources = std::move(cxxCallArgumentMoveSources);
            if (deferredConditionalCallMoveSlot_ != nullptr)
                for (auto& source : cxxCallArgumentValue.conditionalMoveSources)
                    if (source.MoveParamSinkArgument && !source.BorrowedPointer)
                        source.DeferredSourceSlot = deferredConditionalCallMoveSlot_;
            const std::string callSinkReturnName = compiler->ResolveTypeAlias(
                cxxTernaryCallSinkReturnType_.TypeName);
            const bool callSinkReturnsClass = !callSinkReturnName.empty()
                && compiler->IsCxxRecord(callSinkReturnName);
            if (cxxTernaryCallConsumed_ && !callSinkReturnsClass)
                for (const auto& source : cxxCallArgumentValue.conditionalMoveSources)
                {
                    if (!source.IsExplicitMove || source.CallerName.empty()) continue;
                    if (!source.MovePathKey.empty())
                        compiler->MarkVariableFieldMoved(source.CallerName, source.MovePathKey);
                    else if (!source.FieldName.empty())
                        compiler->MarkVariableFieldMoved(source.CallerName, source.FieldName);
                    else if (!compiler->IsExplicitMoveExemptCxxVariable(source.CallerName))
                        compiler->MarkVariableMoved(source.CallerName, source.PointeeMove);
                }
            consumeNewCxxTernaryElision(cxxCallArgumentValue);
            return cxxCallArgumentValue;
        }

        if (cxxTernaryDecl && !cxxTernaryDeclFailed && cxxTernaryDeclArmsMoved == 2)
        {
            if (trueEnd != nullptr && cflat_llvm::GetTerminatorOrNull(trueEnd) == nullptr)
            {
                compiler->builder->SetInsertPoint(trueEnd);
                compiler->CreateJump(resumeBlock);
            }
            if (falseEnd != nullptr && cflat_llvm::GetTerminatorOrNull(falseEnd) == nullptr)
            {
                compiler->builder->SetInsertPoint(falseEnd);
                compiler->CreateJump(resumeBlock);
            }
            compiler->SwitchToBlock(resumeBlock);
            compiler->pendingCxxTernaryDeclConsumed_ = true;
            // A nested join publishes its derived class and category to the enclosing arm.
            compiler->pendingCxxTernaryDeclArmType_.clear();
            compiler->pendingCxxTernaryDeclArmCat_ = 0;
            if (!trueDerived.typeName.empty() && trueDerived.typeName == falseDerived.typeName)
            {
                compiler->pendingCxxTernaryDeclArmType_ = trueDerived.typeName;
                compiler->pendingCxxTernaryDeclArmCat_ = static_cast<int>(
                    trueDerived.cat == falseDerived.cat ? trueDerived.cat : DerivedArmCat::Prvalue);
            }
            if (cxxByValueCallArgumentJoin)
            {
                auto* joined = compiler->CreateLoad(cxxTernaryDeclLlvmType(), cxxTernaryDeclDest);
                joined->setName("cxx.ternary.arg.value");
                auto* declSlot = llvm::dyn_cast<llvm::AllocaInst>(cxxTernaryDeclDest);
                compiler->RegisterOwnedStructTemp(cxxTernaryDeclDest, cxxTernaryDeclType,
                    declSlot != nullptr
                        ? compiler->TakeNullConditionalJoinFlag(ncFlagMark, branchBlock, declSlot) : nullptr);
                compiler->lastCxxRetTemp_ = cxxTernaryDeclDest;
                compiler->lastCxxRetValue_ = joined;
                LLVMBackend::TypedValue result{ joined, false };
                result.isRvalue = true;
                result.storage = cxxTernaryDeclDest;
                result.sourceType.mut().TypeName = cxxTernaryDeclType;
                result.hasSourceType = true;
                return result;
            }
            // Two fresh arms built the slot in place: the join is a prvalue, not a place.
            LLVMBackend::TypedValue consumed{};
            consumed.isRvalue = cxxTernaryDeclFreshArms == 2;
            return consumed;
        }
        const bool cxxTernaryDeclScalarJoin = cxxTernaryDecl && !cxxTernaryDeclFailed
            && cxxTernaryDeclArmsMoved == 0 && cxxTernaryDeclScalarArms == 2;
        if (cxxTernaryDecl && !cxxTernaryDeclScalarJoin)
        {
            // A nested call-argument claim that fails to build reports the arm clash, not the
            // overload fallthrough of an empty argument (MIXRES).
            if (cxxNestedCallTernaryClaim_ && !nestedArmDeclFailed)
            {
                auto describeArm = [](llvm::Value* v) -> std::string {
                    llvm::Type* t = v != nullptr ? v->getType() : nullptr;
                    if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(t))
                        return st->hasName() ? st->getName().str() : std::string("struct");
                    if (t != nullptr && t->isPointerTy()) return "pointer";
                    if (t != nullptr && t->isIntegerTy()) return "i" + std::to_string(t->getIntegerBitWidth());
                    return "unknown";
                };
                LogErrorContext(ctx, std::format(
                    "ternary branches have incompatible types '{}' and '{}'",
                    describeArm(trueValue), describeArm(falseValue)));
            }
            if (trueEnd != nullptr && cflat_llvm::GetTerminatorOrNull(trueEnd) == nullptr)
            {
                compiler->builder->SetInsertPoint(trueEnd);
                compiler->CreateJump(resumeBlock);
            }
            if (falseEnd != nullptr && cflat_llvm::GetTerminatorOrNull(falseEnd) == nullptr)
            {
                compiler->builder->SetInsertPoint(falseEnd);
                compiler->CreateJump(resumeBlock);
            }
            compiler->SwitchToBlock(resumeBlock);
            compiler->pendingCxxTernaryDeclFailed_ = true;
            return {};
        }

        // A nested arm of a discarded conditional is parsed for its value; with a void branch it has
        // none for the outer join, so it finishes as the discarded statement it is.
        if (use == ResultUse::Value
            && (trueValue == nullptr || trueValue->getType()->isVoidTy()
                || falseValue == nullptr || falseValue->getType()->isVoidTy())
            && std::find(discardedNestedArms_.begin(), discardedNestedArms_.end(), ctx)
                != discardedNestedArms_.end())
            use = ResultUse::Discard;
        // A ternary statement evaluates an arm for side effects only. In particular, both arms
        // may be void calls. It still has to validate any value-producing arms as one join.
        if (use == ResultUse::Discard)
        {
            auto soleUnary = [](antlr4::tree::ParseTree* node)
                    -> CFlatParser::UnaryExpressionContext* {
                while (node != nullptr)
                {
                    if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
                        return unary;
                    if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
                        primary != nullptr && primary->expression() != nullptr
                        && primary->children.size() == 3)
                    {
                        node = primary->expression();
                        continue;
                    }
                    auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
                    if (rule == nullptr || rule->children.size() != 1) return nullptr;
                    node = rule->children[0];
                }
                return nullptr;
            };
            auto recoverNamedArmShape = [&](antlr4::tree::ParseTree* arm,
                                            LLVMBackend::TypedValue& shape,
                                            llvm::Value* value) {
                auto* identifier = BareIdentifierInExpression(arm);
                bool addressOf = false;
                if (identifier == nullptr)
                {
                    auto* unary = soleUnary(arm);
                    if (unary != nullptr && unary->unaryOperator() != nullptr
                        && unary->unaryOperator()->And() != nullptr)
                    {
                        identifier = BareIdentifierInExpression(unary->castExpression());
                        addressOf = identifier != nullptr;
                    }
                }
                if (identifier == nullptr) return;
                const std::string name = identifier->getText();
                if (!NamesVisibleVariable(compiler, name, identifier->parent)) return;
                auto source = VisibleVariableType(compiler, name, identifier->parent);
                const bool fixedArray = source.ConstArraySize != 0;
                if (addressOf)
                {
                    if (source.Pointer)
                    {
                        source.PointerDepth = std::max(1, source.PointerDepth) + 1;
                        source.ElemPointer = true;
                    }
                    else
                    {
                        source.Pointer = true;
                        source.PointerDepth = 1;
                    }
                    source.IsArrayView = false;
                }
                else if (fixedArray)
                {
                    source.IsArrayView = false;
                    source.Pointer = true;
                    source.PointerDepth = 1;
                }
                shape.value = value;
                shape.sourceType = source;
                shape.sourceTypeName = source.TypeName;
                shape.hasSourceType = !source.TypeName.empty()
                    || source.IsFunctionPointer || source.IsCxxNullptrT;
                shape.isArrayView = source.IsArrayView && !fixedArray;
                shape.pointerDepth = source.PointerDepth;
                shape.elemPointer = source.ElemPointer;
            };
            recoverNamedArmShape(expressionTrueCtx, trueShape, trueValue);
            recoverNamedArmShape(expressionFalseCtx, falseShape, falseValue);
            // Each arm's category comes from the arm expression: `move x` and a T&& call are
            // xvalues, a T& call or a named object an lvalue, any other value-producing arm a prvalue.
            using CxxArmCategory = LLVMBackend::CxxArmCategory;
            auto armCategory = [&](const LLVMBackend::TypedValue& shape) {
                if (shape.isExplicitMove) return CxxArmCategory::Xvalue;
                if (!shape.isRvalue) return CxxArmCategory::Lvalue;
                if (shape.hasSourceType && shape.sourceType.get().IsRvalueRef) return CxxArmCategory::Xvalue;
                if (shape.hasSourceType && shape.sourceType.get().IsCxxRef()) return CxxArmCategory::Lvalue;
                return CxxArmCategory::Prvalue;
            };
            const CxxArmCategory trueCategory = armCategory(trueShape);
            const CxxArmCategory falseCategory = armCategory(falseShape);
            auto rejectUnmaterializedAggregateMismatch = [&]() {
                if (!trueShape.hasSourceType || !falseShape.hasSourceType) return false;
                const auto trueType = trueShape.sourceType.get();
                const auto falseType = falseShape.sourceType.get();
                if (trueType.TypeName.empty() || falseType.TypeName.empty()
                    || trueType.Pointer || falseType.Pointer
                    || trueType.IsArrayView || falseType.IsArrayView
                    || trueType.IsFunctionPointer || falseType.IsFunctionPointer
                    || trueType.IsInterface || falseType.IsInterface
                    || trueType.IsUnique || falseType.IsUnique)
                    return false;
                const std::string trueName = compiler->ResolveTypeAlias(trueType.TypeName);
                const std::string falseName = compiler->ResolveTypeAlias(falseType.TypeName);
                if (trueName.empty() || falseName.empty() || trueName == falseName)
                    return false;
                const bool trueCxx = compiler->IsCxxRecord(trueName);
                const bool falseCxx = compiler->IsCxxRecord(falseName);
                if (trueCxx != falseCxx) return false;
                if (trueCxx)
                {
                    if (cxxTernaryDecl) return false;
                    using CxxKind = LLVMBackend::CxxTernaryVerdict::Kind;
                    const auto verdict = compiler->ClassifyCxxTernary(trueType, trueCategory,
                                                                      falseType, falseCategory);
                    if (verdict.kind == CxxKind::Ambiguous)
                    {
                        LogErrorContext(ctx, std::format(
                            "ternary branches have ambiguous C++ conversions between '{}' and '{}'",
                            compiler->DisplayCxxClassName(trueName),
                            compiler->DisplayCxxClassName(falseName)));
                        return true;
                    }
                    if (verdict.kind != CxxKind::Ill) return false;
                    const std::string target = compiler->DisplayCxxClassName(trueName);
                    LogErrorContext(ctx, std::format(
                        "cannot initialize C++ class '{}' from this expression; use '{}(args)', "
                        "'= default', a '{}' lvalue, or 'move <{}> lvalue'",
                        target, target, target, target));
                    return true;
                }
                if (!compiler->IsDataStructure(trueName)
                    || !compiler->IsDataStructure(falseName))
                    return false;
                LogErrorContext(ctx, std::format(
                    "ternary branches have incompatible types '{}' and '{}'",
                    SpellType(*compiler, trueType), SpellType(*compiler, falseType)));
                return true;
            };
            const bool trueLive = trueEnd != nullptr
                && cflat_llvm::GetTerminatorOrNull(trueEnd) == nullptr;
            const bool falseLive = falseEnd != nullptr
                && cflat_llvm::GetTerminatorOrNull(falseEnd) == nullptr;
            const bool trueVoidArm = trueValue != nullptr && trueValue->getType()->isVoidTy();
            const bool falseVoidArm = falseValue != nullptr && falseValue->getType()->isVoidTy();
            auto flushDeferredCxxArm = [&](bool trueArm) {
                bool& deferred = trueArm ? deferTrueDiscardCxxTemps : deferFalseDiscardCxxTemps;
                if (!deferred) return;
                llvm::BasicBlock*& endBlock = trueArm ? trueEnd : falseEnd;
                if (endBlock == nullptr) return;
                auto savedIP = compiler->builder->saveIP();
                if (auto* term = cflat_llvm::GetTerminatorOrNull(endBlock))
                    compiler->builder->SetInsertPoint(term);
                else
                    compiler->builder->SetInsertPoint(endBlock);
                compiler->FlushOwnedTempsSince(trueArm ? trueMark : falseMark, nullptr, nullptr);
                if (auto* current = compiler->builder->GetInsertBlock()) endBlock = current;
                compiler->builder->restoreIP(savedIP);
                deferred = false;
            };
            if (trueLive && falseLive && !trueVoidArm && !falseVoidArm)
            {
                auto trueClassType = ternaryArmSourceType(trueShape, trueValue, trueStorage);
                auto falseClassType = ternaryArmSourceType(falseShape, falseValue, falseStorage);
                const std::string trueClassName = compiler->ResolveTypeAlias(trueClassType.TypeName);
                const std::string falseClassName = compiler->ResolveTypeAlias(falseClassType.TypeName);
                // A T&& call result arrives as a pointer to the referent; as an arm it is a T xvalue.
                auto rvalueRefClassArm = [&](const LLVMBackend::TypeAndValue& type,
                                             const LLVMBackend::TypedValue& shape, llvm::Value* value) {
                    return type.Pointer && type.IsRvalueRef && !type.ElemPointer
                        && type.PointerDepth <= 1 && shape.isRvalue && value != nullptr
                        && value->getType()->isPointerTy();
                };
                const bool trueRvalueRef = rvalueRefClassArm(trueClassType, trueShape, trueValue);
                const bool falseRvalueRef = rvalueRefClassArm(falseClassType, falseShape, falseValue);
                auto isCxxClassObject = [&](const LLVMBackend::TypeAndValue& type, bool rvalueRef) {
                    return !type.TypeName.empty()
                        && compiler->IsCxxRecord(compiler->ResolveTypeAlias(type.TypeName))
                        && (!type.Pointer || rvalueRef);
                };
                auto isPlainCxxClassPointer = [&](const LLVMBackend::TypeAndValue& type,
                                                  bool rvalueRef) {
                    return type.Pointer && !rvalueRef && !type.ElemPointer
                        && type.PointerDepth <= 1 && !type.TypeName.empty()
                        && compiler->IsCxxRecord(compiler->ResolveTypeAlias(type.TypeName));
                };
                const bool pointerClassConditional =
                    (isPlainCxxClassPointer(trueClassType, trueRvalueRef)
                        && isCxxClassObject(falseClassType, falseRvalueRef))
                    || (isPlainCxxClassPointer(falseClassType, falseRvalueRef)
                        && isCxxClassObject(trueClassType, trueRvalueRef));
                const bool nullptrClassConditional =
                    (trueClassType.IsCxxNullptrT
                        && isCxxClassObject(falseClassType, falseRvalueRef))
                    || (falseClassType.IsCxxNullptrT
                        && isCxxClassObject(trueClassType, trueRvalueRef));
                const bool hasPointerClassConditional = pointerClassConditional
                    || nullptrClassConditional;
                const bool cxxClassConditional = hasPointerClassConditional
                    || ((!trueClassType.Pointer || trueRvalueRef)
                    && (!falseClassType.Pointer || falseRvalueRef)
                    && !trueClassName.empty() && !falseClassName.empty()
                    && (trueClassName != falseClassName
                        || (trueRvalueRef && use == ResultUse::Discard)
                        || (trueCategory == CxxArmCategory::Xvalue
                            && falseCategory == CxxArmCategory::Xvalue))
                    && compiler->IsCxxRecord(trueClassName) && compiler->IsCxxRecord(falseClassName));
                auto bindRvalueRefArm = [&](LLVMBackend::TypeAndValue& type, llvm::Value*& value,
                                            llvm::Value*& storage, llvm::BasicBlock* endBlock) {
                    type.Pointer = false;
                    type.PointerDepth = 0;
                    type.IsRvalueRef = false;
                    storage = value;
                    auto savedIP = compiler->builder->saveIP();
                    compiler->builder->SetInsertPoint(endBlock);
                    value = compiler->CreateLoad(compiler->GetType(type), storage);
                    compiler->builder->restoreIP(savedIP);
                };
                if (cxxClassConditional)
                {
                    if (trueRvalueRef) bindRvalueRefArm(trueClassType, trueValue, trueStorage, trueEnd);
                    if (falseRvalueRef)
                        bindRvalueRefArm(falseClassType, falseValue, falseStorage, falseEnd);
                    trueClassType.TypeName = trueClassName;
                    falseClassType.TypeName = falseClassName;
                    trueShape.sourceType = trueClassType;
                    trueShape.sourceTypeName = trueClassName;
                    trueShape.hasSourceType = true;
                    falseShape.sourceType = falseClassType;
                    falseShape.sourceTypeName = falseClassName;
                    falseShape.hasSourceType = true;
                    // clang's conditional rules decide validity, ambiguity and the result type/category.
                    const auto cxxVerdict = compiler->ClassifyCxxTernary(
                        trueClassType, trueCategory, falseClassType, falseCategory);
                    using CxxKind = LLVMBackend::CxxTernaryVerdict::Kind;
                    if (cxxVerdict.kind == CxxKind::Ambiguous || cxxVerdict.kind == CxxKind::Ill)
                    {
                        if (!hasPointerClassConditional)
                            rejectUnmaterializedAggregateMismatch();
                        else if (cxxVerdict.kind == CxxKind::Ambiguous)
                            LogErrorContext(ctx, std::format(
                                "ternary branches have ambiguous C++ conversions between '{}' and '{}'",
                                compiler->DisplayCxxClassName(trueClassName),
                                compiler->DisplayCxxClassName(falseClassName)));
                        else
                        {
                            auto describeArm = [](const LLVMBackend::TypeAndValue& type,
                                                  llvm::Value* value) {
                                if (type.Pointer || (value != nullptr && value->getType()->isPointerTy()))
                                    return std::string("pointer");
                                if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
                                        value != nullptr ? value->getType() : nullptr))
                                    return st->hasName() ? st->getName().str() : std::string("struct");
                                if (!type.TypeName.empty()) return type.TypeName;
                                return std::string("unknown");
                            };
                            LogErrorContext(ctx, std::format(
                                "ternary branches have incompatible types '{}' and '{}'",
                                describeArm(trueClassType, trueValue),
                                describeArm(falseClassType, falseValue)));
                        }
                    }
                    else if (hasPointerClassConditional && !cxxVerdict.resultIsClass)
                    {
                        const auto& pointerResultType = cxxVerdict.hasResultType
                            ? cxxVerdict.resultType
                            : (cxxVerdict.resultIsTrue ? trueClassType : falseClassType);
                        const std::string& classArmName = trueClassType.IsCxxNullptrT
                            ? falseClassName : falseClassType.IsCxxNullptrT ? trueClassName
                            : trueClassType.Pointer ? falseClassName : trueClassName;
                        if (!convertClassArmToPointer(trueClassType,
                                trueValue, trueStorage, trueShape, trueEnd,
                                trueCategory != CxxArmCategory::Lvalue, trueAlias,
                                pointerResultType)
                            || !convertClassArmToPointer(falseClassType,
                                falseValue, falseStorage, falseShape, falseEnd,
                                falseCategory != CxxArmCategory::Lvalue, falseAlias,
                                pointerResultType))
                            LogErrorContext(ctx, std::format(
                                "cannot convert C++ class '{}' to pointer '{}' in conditional expression",
                                compiler->DisplayCxxClassName(classArmName),
                                SpellType(*compiler, pointerResultType)));
                    }
                    else if (use == ResultUse::Discard && trueRvalueRef
                        && trueClassName == falseClassName)
                    {
                        // The discarded arm parser already materialized the selected xvalue.
                        flushDeferredCxxArm(false);
                        flushDeferredCxxArm(true);
                        for (llvm::BasicBlock* bb : { trueEnd, falseEnd })
                        {
                            if (bb == nullptr || cflat_llvm::GetTerminatorOrNull(bb) != nullptr)
                                continue;
                            compiler->SwitchToBlock(bb);
                            compiler->CreateJump(resumeBlock);
                        }
                        compiler->SwitchToBlock(resumeBlock);
                        return {};
                    }
                    else
                    {
                        // Each arm is lowered in its own block; the join merges the storage it leaves.
                        const LLVMBackend::TypeAndValue& resultType = cxxVerdict.resultIsTrue
                            ? trueClassType : falseClassType;
                        auto lowerCxxArm = [&](bool trueArm) {
                            LLVMBackend::TypedValue& shape = trueArm ? trueShape : falseShape;
                            llvm::Value*& value = trueArm ? trueValue : falseValue;
                            llvm::Value*& storage = trueArm ? trueStorage : falseStorage;
                            llvm::BasicBlock*& endBlock = trueArm ? trueEnd : falseEnd;
                            bool& alias = trueArm ? trueAlias : falseAlias;
                            if (endBlock == nullptr) return false;
                            auto savedIP = compiler->builder->saveIP();
                            compiler->builder->SetInsertPoint(endBlock);
                            LLVMBackend::NamedVariable arm;
                            arm.Primary = value;
                            arm.Storage = storage;
                            arm.BaseType = value != nullptr ? value->getType() : nullptr;
                            arm.TypeAndValue = trueArm ? trueClassType : falseClassType;
                            arm.IsRvalue = (trueArm ? trueCategory : falseCategory)
                                != CxxArmCategory::Lvalue;
                            LLVMBackend::OwnedTempMark armMark = compiler->MarkOwnedTemps();
                            if (!compiler->LowerCxxTernaryArm(arm, trueClassType, trueCategory,
                                    falseClassType, falseCategory, trueArm, cxxVerdict,
                                    use == ResultUse::Discard))
                            {
                                compiler->builder->restoreIP(savedIP);
                                return false;
                            }
                            // A discarded result dies with its arm (clang: end of the full expression);
                            // a used result is hoisted to the branch block, zeroed so it outlives the arm.
                            compiler->FlushOwnedTempsSince(armMark, nullptr,
                                use == ResultUse::Discard ? nullptr : branchBlock);
                            value = arm.Primary;
                            storage = arm.Storage;
                            shape.value = value;
                            shape.storage = storage;
                            shape.receiverStorage = storage;
                            shape.sourceType = resultType;
                            shape.sourceTypeName = resultType.TypeName;
                            shape.hasSourceType = true;
                            shape.isRvalue = cxxVerdict.kind != CxxKind::LvalueRef;
                            shape.isExplicitMove = cxxVerdict.kind == CxxKind::XvalueRef;
                            shape.isAlias = false;
                            alias = false;
                            endBlock = compiler->builder->GetInsertBlock();
                            compiler->builder->restoreIP(savedIP);
                            return true;
                        };
                        if (!lowerCxxArm(true) || !lowerCxxArm(false))
                            LogErrorContext(ctx, std::format(
                                "cannot initialize C++ class '{}' from this expression",
                                compiler->DisplayCxxClassName(trueClassName)));
                    }
                }
                UnifyTernaryFunctionArms(ctx, expressionTrueCtx, expressionFalseCtx,
                    trueValue, falseValue, trueShape, falseShape);
                if (trueValue == nullptr || falseValue == nullptr)
                {
                    if (rejectUnmaterializedAggregateMismatch())
                    {
                        for (auto* bb : { trueEnd, falseEnd })
                        {
                            if (bb == nullptr || cflat_llvm::GetTerminatorOrNull(bb) != nullptr)
                                continue;
                            compiler->SwitchToBlock(bb);
                            compiler->CreateJump(resumeBlock);
                        }
                        compiler->SwitchToBlock(resumeBlock);
                        return {};
                    }
                    auto trueType = trueShape.hasSourceType
                        ? trueShape.sourceType.get() : InferTernaryArmType(trueShape);
                    auto falseType = falseShape.hasSourceType
                        ? falseShape.sourceType.get() : InferTernaryArmType(falseShape);
                    const bool trueNull = trueType.IsCxxNullptrT
                        || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(trueValue);
                    const bool falseNull = falseType.IsCxxNullptrT
                        || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(falseValue);
                    const bool voidDataDestination =
                        IsVoidDataPointerJoinDestination(compiler, &outerExpected);
                    const bool carriesCode = ConditionalArmCarriesCodeValue(compiler,
                            trueType, trueValue, trueOcc)
                        || ConditionalArmCarriesCodeValue(compiler, falseType, falseValue, falseOcc);
                    const bool explicitCast = carriesCode && IsJoinOperandOfExplicitCast(ctx);
                    const bool functionAndDataJoin = explicitCast && IsFunctionAndDataPointerJoin(
                        trueType, trueValue, trueOcc, falseType, falseValue, falseOcc, compiler);
                    const bool thinFunctionAndDataJoin = explicitCast && IsThinFunctionAndDataPointerJoin(
                        trueType, trueValue, trueOcc, falseType, falseValue, falseOcc, compiler);
                    if ((voidDataDestination && carriesCode) || thinFunctionAndDataJoin)
                    {
                        if (functionAndDataJoin && voidDataDestination)
                        {
                            LogErrorContext(ctx, std::format(
                                "the '{}' arms join a data pointer and a function pointer; cast the function-pointer arm to 'void*'",
                                "?:"));
                        }
                        if (thinFunctionAndDataJoin)
                        {
                            LogErrorContext(ctx, FunctionAndDataPointerJoinDiagnostic("?:",
                                trueType, trueValue, trueOcc, falseType, falseValue, falseOcc, compiler));
                        }
                        if (!explicitCast || !IsFunctionPointerOrNullJoin(
                                trueType, trueValue, falseType, falseValue, trueNull, falseNull))
                            LogErrorContext(ctx, compiler->DescribeCodeValueIntoData(
                                CodeValueDestSpelling(outerExpected), "initialize",
                                CodeValueCastAdvice(outerExpected)));
                    }
                    const bool constVoidContextJoin = ConstVoidPointerJoinNeedsContext(
                            compiler, trueType, falseType, trueShape, falseShape)
                        && (inCallArgument_ || IsNestedConditionalJoinArm(ctx));
                    if (!VoidPointerJoinIntoVoidDestination(compiler, trueType, falseType,
                            &outerExpected, inCallArgument_ && !callArgDestinationUnique_)
                        && !constVoidContextJoin
                        && TernaryPointerJoinIsRejected(compiler, trueType, falseType,
                            trueType.IsSimd, falseType.IsSimd,
                            trueShape.isArrayView || trueType.IsArrayView,
                            falseShape.isArrayView || falseType.IsArrayView,
                            trueNull, falseNull,
                            TernaryInterfaceDestination(*compiler, outerExpected),
                            !inCallArgument_ && (outerExpected.Pointer || outerExpected.PointerDepth > 0)))
                        LogErrorContext(ctx, UnrelatedPointerJoinDiagnostic(
                            compiler, trueType, falseType, "?:"));
                }
                if (trueValue != nullptr && falseValue != nullptr)
                {
                    llvm::BasicBlock** activeArmEnd = nullptr;
                    auto saveActiveArmEnd = [&]() {
                        if (activeArmEnd != nullptr)
                            if (auto* block = compiler->builder->GetInsertBlock())
                                *activeArmEnd = block;
                    };
                    auto atTrue = [&]() {
                        saveActiveArmEnd();
                        compiler->builder->SetInsertPoint(trueEnd);
                        activeArmEnd = &trueEnd;
                    };
                    auto atFalse = [&]() {
                        saveActiveArmEnd();
                        compiler->builder->SetInsertPoint(falseEnd);
                        activeArmEnd = &falseEnd;
                    };
                    const bool validTypes = UnifyTernaryArmTypes(ctx,
                        trueValue, falseValue, trueShape, falseShape,
                        trueStorage, falseStorage, atTrue, atFalse,
                        trueOcc, falseOcc, trueUnsigned, falseUnsigned,
                        TernaryInterfaceDestination(*compiler, outerExpected),
                        !inCallArgument_ && (outerExpected.Pointer || outerExpected.PointerDepth > 0),
                        &outerExpected, use == ResultUse::Discard ? nullptr : branchBlock);
                    saveActiveArmEnd();
                    if (!validTypes)
                    {
                        for (auto* bb : { trueEnd, falseEnd })
                        {
                            if (bb == nullptr || cflat_llvm::GetTerminatorOrNull(bb) != nullptr)
                                continue;
                            compiler->SwitchToBlock(bb);
                            compiler->CreateJump(resumeBlock);
                        }
                        compiler->SwitchToBlock(resumeBlock);
                        return {};
                    }
                }
                if (trueShape.isArrayView || falseShape.isArrayView)
                    PropagateTernaryViewElement(ctx, trueValue, trueStorage,
                        falseValue, falseStorage, nullptr, false, &trueShape, &falseShape);
            }
            // The later arm's temps sit after the earlier arm's in the owned list: flush it first.
            flushDeferredCxxArm(false);
            flushDeferredCxxArm(true);
            if (trueEnd != nullptr && cflat_llvm::GetTerminatorOrNull(trueEnd) == nullptr)
            {
                compiler->builder->SetInsertPoint(trueEnd);
                compiler->CreateJump(resumeBlock);
            }
            if (falseEnd != nullptr && cflat_llvm::GetTerminatorOrNull(falseEnd) == nullptr)
            {
                compiler->builder->SetInsertPoint(falseEnd);
                compiler->CreateJump(resumeBlock);
            }
            compiler->SwitchToBlock(resumeBlock);
            return {};
        }

        // An arm whose own lowering terminated its block never reaches the join; the ternary can
        // then only yield the other arm, so no PHI is needed (and none is legal).
        bool trueLive = trueEnd != nullptr && cflat_llvm::GetTerminatorOrNull(trueEnd) == nullptr;
        bool falseLive = falseEnd != nullptr && cflat_llvm::GetTerminatorOrNull(falseEnd) == nullptr;
        if (!trueLive || !falseLive)
        {
            if (trueLive)
            {
                compiler->builder->SetInsertPoint(trueEnd);
                trueBr = compiler->CreateJump(resumeBlock);
            }
            if (falseLive)
            {
                compiler->builder->SetInsertPoint(falseEnd);
                falseBr = compiler->CreateJump(resumeBlock);
            }
            compiler->SwitchToBlock(resumeBlock);
            if (!trueLive && !falseLive) return {};
            llvm::Value* only = trueBr != nullptr ? trueValue : falseValue;
            compiler->PromoteCastOccurrence(only, trueBr != nullptr ? trueOcc : falseOcc);
            LLVMBackend::TypedValue result{ only, trueBr != nullptr ? trueUnsigned : falseUnsigned };
            result.isAlias = trueBr != nullptr ? trueAlias : falseAlias;
            result.storage = trueBr != nullptr ? trueStorage : falseStorage;
            result.arithNarrowWidth = (trueBr != nullptr ? trueShape : falseShape).arithNarrowWidth;
            JoinTernaryPointerShape(result, trueBr != nullptr ? trueShape : falseShape,
                                    trueBr != nullptr ? trueShape : falseShape,
                                    inCallArgument_ || inCxxCallArgument_, true);
            JoinTernaryClassPointee(result, trueBr != nullptr ? trueShape : falseShape,
                                    trueBr != nullptr ? trueShape : falseShape);
            const auto& onlyShape = trueBr != nullptr ? trueShape : falseShape;
            JoinConditionalStackCharBufferBorrow(result, onlyShape, onlyShape);
            JoinConditionalViewFieldBorrow(result, onlyShape, onlyShape);
            return result;
        }

        UnifyTernaryFunctionArms(ctx, expressionTrueCtx, expressionFalseCtx, trueValue, falseValue,
                                 trueShape, falseShape);
        if (trueValue == nullptr || falseValue == nullptr)
        {
            // A valueless arm still opened its block. Close every unterminated arm block, or
            // the module passes see a malformed function and assert in getTerminator().
            for (auto* bb : { trueEnd, falseEnd, trueBlock, falseBlock })
            {
                if (bb == nullptr || cflat_llvm::GetTerminatorOrNull(bb) != nullptr) continue;
                compiler->SwitchToBlock(bb);
                compiler->CreateJump(resumeBlock);
            }
            compiler->SwitchToBlock(resumeBlock);
            return {};
        }

        // A conditional of owned unique sources (a desugared field, an owning local) must remain a
        // raw pointer join so the selected slot can be nulled by the implicit move at the destination.
        auto lowerCoreUniqueField = [&](llvm::Value*& value, llvm::Value* storage,
                                        llvm::BasicBlock* block, const std::string& nullKey,
                                        const LLVMBackend::TypedValue& shape) {
            auto* structTy = llvm::dyn_cast<llvm::StructType>(value->getType());
            if (structTy == nullptr || !structTy->hasName()
                || !compiler->IsCoreUniqueType(structTy->getName().str()) || storage == nullptr)
                return false;
            compiler->builder->SetInsertPoint(block);
            LLVMBackend::NamedVariable receiver;
            receiver.Primary = value;
            receiver.Storage = storage;
            receiver.BaseType = storage->getType();
            receiver.TypeAndValue.TypeName = structTy->getName().str();
            LLVMBackend::TypeAndValue rawType;
            rawType.TypeName = MangledGenericArgument(
                *compiler, receiver.TypeAndValue.TypeName);
            rawType.Pointer = true;
            value = compiler->CreateCoreUniqueRawPointerCall(receiver, rawType);
            if (value != nullptr)
            {
                LLVMBackend::NamedVariable source;
                source.Primary = value;
                source.Storage = storage;
                source.BaseType = value->getType();
                source.CallerName = shape.sourceCallerName;
                source.FieldName = shape.sourceFieldName;
                source.RootIsAliasBorrowLocal = shape.sourceRootIsAliasBorrowLocal;
                source.IsAliasBorrow = shape.isAlias;
                source.TypeAndValue = shape.sourceType;
                // This read was lowered from a core unique wrapper, so the wrapper still owns
                // the pointer until a move explicitly consumes this field read.
                source.IsUniqueFieldAlias = true;
                // The owning struct of a field arm, as the field-read ledger records it (consume checks need it).
                if (auto* fieldGep = llvm::dyn_cast<llvm::GetElementPtrInst>(storage);
                    fieldGep != nullptr && fieldGep->getNumIndices() == 2
                    && fieldGep->getSourceElementType()->isStructTy())
                    source.OwningStructName = fieldGep->getSourceElementType()->getStructName().str();
                source.IsBorrowed = !shape.sourceBorrowedOrigin.empty();
                source.BorrowedOrigin = shape.sourceBorrowedOrigin;
                if (uniquePointerDestination
                    && llvm::isa_and_nonnull<llvm::GlobalVariable>(storage))
                {
                    source.TypeAndValue.TypeName = rawType.TypeName;
                    source.TypeAndValue.Pointer = true;
                    source.TypeAndValue.IsUnique = true;
                }
                compiler->RegisterUniqueFieldRead(value, storage, nullKey, source);
            }
            return value != nullptr;
        };
        auto isCoreUniqueStructValue = [&](llvm::Value* value) {
            auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(
                value == nullptr ? nullptr : value->getType());
            return structTy != nullptr && structTy->hasName()
                && compiler->IsCoreUniqueType(structTy->getName().str());
        };
        // An argument of an overloaded call has no destination yet: the join keeps the type its arms have.
        const bool undecidedArgument = inCallArgument_ && !callArgDestinationUnique_;
        // Owners of different classes have one common type left: the unique<I> the overloads offer.
        LLVMBackend::TypeAndValue sharedOwner;
        if (undecidedArgument && ArmsShareOwnedInterface(ctx, trueValue, falseValue))
            sharedOwner.TypeName = ownerJoinInterface_;
        const auto& joinExpected = sharedOwner.TypeName.empty() ? outerExpected : sharedOwner;
        const bool expectedUniqueInterface = (!undecidedArgument || !sharedOwner.TypeName.empty())
            && compiler->IsCoreUniqueType(joinExpected.TypeName)
            && compiler->IsInterfaceType(
                MangledGenericArgument(*compiler, joinExpected.TypeName));
        const bool expectedInterfaceDestination = joinExpected.IsInterface || expectedUniqueInterface;
        // A move-returning interface function consumes each selected unique<T> arm. Lower the
        // wrapper through release in its own arm so the selected source is empty at scope exit;
        // the returned pointer/fat value then goes through the ordinary interface boxing path.
        auto lowerUniqueMoveReturnArm = [&](llvm::Value*& value, llvm::Value*& storage,
                                            llvm::BasicBlock*& block, bool explicitMove) {
            auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(
                value == nullptr ? nullptr : value->getType());
            // Explicit `move` expressions already detach their wrapper in ParseMoveExpression.
            // Extract those detached values without releasing them again. An implicit unique<T>
            // arm in a move-interface return needs the release below to detach the selected arm.
            bool consumeMovedWrapper = moveInterfaceReturn && !explicitMove;
            bool extractDetachedWrapper = expectedInterfaceDestination && explicitMove;
            if ((!consumeMovedWrapper && !extractDetachedWrapper)
                || structTy == nullptr || !structTy->hasName()
                || !compiler->IsCoreUniqueType(structTy->getName().str()))
                return false;
            const auto& data = compiler->GetDataStructure(structTy->getName().str());
            std::string fieldName;
            size_t fieldIndex = 0;
            LLVMBackend::TypeAndValue releasedType;
            bool interfaceField = false;
            for (size_t i = 0; i < data.StructFields.size(); ++i)
            {
                const auto& field = data.StructFields[i];
                if (field.VariableName == "_p")
                {
                    fieldName = field.VariableName;
                    fieldIndex = i;
                    releasedType = field;
                    interfaceField = field.IsInterface;
                    break;
                }
            }
            if (fieldName.empty())
            {
                return false;
            }

            compiler->builder->SetInsertPoint(block);
            if (extractDetachedWrapper)
            {
                // `move mk().p` detached nothing: the temporary still frees the object.
                if (compiler->JoinCarriesOwningTempUniqueField(value) && !compiler->IsMovedOutPtrValue(value))
                {
                    LLVMBackend::NamedVariable armSource;
                    armSource.Primary = value;
                    RejectOwningTempUniqueFieldEscape(armSource, "an interface value", ctx);
                }
                value = compiler->CreateExtractValue(value, (unsigned)fieldIndex);
            }
            else
            {
                LLVMBackend::NamedVariable receiver;
                receiver.Primary = value;
                receiver.Storage = storage;
                receiver.BaseType = structTy;
                receiver.TypeAndValue.TypeName = structTy->getName().str();
                receiver.TypeAndValue.IsMove = true;
                receiver.IsExplicitMove = true;
                receiver.IsOwning = true;
                receiver.IsBorrowed = false;
                receiver.CallerName.clear();
                releasedType.IsMove = true;
                releasedType.Pointer = !interfaceField;
                releasedType.IsInterface = interfaceField;
                releasedType.IsInterfacePointer = false;
                value = compiler->CreateCoreUniqueRawPointerCall(receiver, releasedType);
            }
            if (value == nullptr) return false;
            if (!interfaceField)
                compiler->RegisterValueElementTypeName(value, releasedType.TypeName);
            else
                compiler->RegisterFatInterfaceValueTypeName(value, releasedType.TypeName);
            compiler->RegisterMovedOutPtrValue(value);
            if (expectedInterfaceDestination)
            {
                std::string target = expectedUniqueInterface
                    ? MangledGenericArgument(*compiler, joinExpected.TypeName)
                    : joinExpected.TypeName;
                if (!interfaceField)
                {
                    std::string armFailure;
                    value = BoxTernaryThinArmToInterface(value, target, armFailure);
                    if (value == nullptr)
                        LogErrorContext(ctx, std::format(
                            "cannot convert '?:' arm to interface '{}': {}", target, armFailure));
                }
                else
                {
                    bool moved = compiler->IsMovedOutPtrValue(value);
                    value = compiler->ReboxInterfaceIfNeeded(
                        value, compiler->FindFatInterfaceValueTypeName(value), target);
                    compiler->RegisterFatInterfaceValueTypeName(value, target);
                    if (moved) compiler->RegisterMovedOutPtrValue(value);
                }
            }
            compiler->lastOwningResult = true;
            storage = nullptr;
            block = compiler->builder->GetInsertBlock();
            return true;
        };
        // An argument or a receiver has no destination to adopt a raw join: a handed-over owner, or arms of
        // two classes behind one interface, make the join a unique value.
        const bool trueOwner = ArmHandsUniqueOver(trueValue, trueExplicitMove);
        const bool falseOwner = ArmHandsUniqueOver(falseValue, falseExplicitMove);
        const auto* trueFresh = compiler->FindOwnedNewTemp(trueValue);
        const auto* falseFresh = compiler->FindOwnedNewTemp(falseValue);
        std::set<std::string> madeClasses;
        if (expectedUniqueInterface && trueFresh != nullptr && falseFresh != nullptr)
        {
            CollectMadeClasses(trueValue, madeClasses);
            CollectMadeClasses(falseValue, madeClasses);
        }
        const bool twoClasses = madeClasses.size() > 1;
        bool ownerJoin = false, testedOwners = false;
        if (trueOwner || falseOwner || twoClasses)
        {
            // An operand of `??` joins as that owner only when the whole join gives one up.
            auto* coalesce = EnclosingCoalesce(ctx);
            const bool testedJoin = IsParenGuardedReceiver(ctx) || IsConditionOperand(ctx) || IsEqualityOperand(ctx);
            if (coalesce != nullptr ? ArmGivesOwnerUp(coalesce, false, compiler)
                : testedJoin || ((inCallArgument_ || IsParenMemberReceiver(ctx)) && !TernaryIsBinaryOperand(ctx)))
            {
                const std::string target = expectedUniqueInterface
                    ? compiler->ResolveTypeAlias(joinExpected.TypeName)
                    : llvm::cast<llvm::StructType>((trueOwner ? trueValue : falseValue)->getType())->getName().str();
                if (ArmConvertsToUnique(trueValue, trueExplicitMove, target)
                    && ArmConvertsToUnique(falseValue, falseExplicitMove, target))
                {
                    auto convert = [&](llvm::Value*& value, llvm::Value*& storage, llvm::BasicBlock*& block,
                                       LLVMBackend::TypedValue& shape) {
                        compiler->builder->SetInsertPoint(block);
                        auto* owner = ConvertArmToUnique(value, target);
                        block = compiler->builder->GetInsertBlock();
                        if (owner == value) return;
                        value = owner;
                        storage = nullptr;
                        shape = LLVMBackend::TypedValue{ owner };
                    };
                    convert(trueValue, trueStorage, trueEnd, trueShape);
                    convert(falseValue, falseStorage, falseEnd, falseShape);
                    ownerJoin = true;
                    testedOwners = testedJoin;
                    // No sink is known yet: each arm's owner sits in a temporary, which a consuming
                    // parameter adopts and any other use releases after the full expression.
                    const bool consumed = !undecidedArgument && (joinExpected.IsMove || (joinExpected.IsOwningSink
                        && compiler->OwningSinkConsumesConcrete(joinExpected)));
                    if (coalesce == nullptr && !testedJoin && ternaryDepth.IsOutermost() && !movedReceiverArms && !consumed)
                    {
                        // An interface parameter borrows: the join is the interface value of the held owner.
                        auto borrow = [&](llvm::Value*& value, llvm::BasicBlock*& block, LLVMBackend::TypedValue& shape) {
                            compiler->builder->SetInsertPoint(block);
                            value = BorrowOwnerAsInterface(ctx, value, joinExpected.TypeName);
                            shape = LLVMBackend::TypedValue{ value };
                            block = compiler->builder->GetInsertBlock();
                        };
                        auto hold = [&](llvm::Value* value, llvm::BasicBlock*& block) {
                            if (llvm::isa<llvm::Constant>(value) || compiler->FindArmOwnedSlot(value) != nullptr)
                                return;
                            compiler->builder->SetInsertPoint(block);
                            const auto armMark = compiler->MarkOwnedTemps();
                            auto* slot = compiler->AllocaAtEntry(value->getType(), nullptr, "argtemp");
                            compiler->builder->CreateStore(value, slot);
                            compiler->RegisterOwnedStructTemp(slot, target);
                            compiler->NoteArmOwnedSlot(value, slot);
                            compiler->FlushOwnedTempsSince(armMark, value, branchBlock);
                            block = compiler->builder->GetInsertBlock();
                        };
                        hold(trueValue, trueEnd);
                        hold(falseValue, falseEnd);
                        if (!undecidedArgument && joinExpected.IsInterface && !joinExpected.IsInterfacePointer)
                        {
                            borrow(trueValue, trueEnd, trueShape);
                            borrow(falseValue, falseEnd, falseShape);
                        }
                    }
                    compiler->SwitchToBlock(resumeBlock);
                }
            }
        }
        if (!ownerJoin)
        {
            lowerUniqueMoveReturnArm(trueValue, trueStorage, trueEnd, trueExplicitMove);
            lowerUniqueMoveReturnArm(falseValue, falseStorage, falseEnd, falseExplicitMove);
        }
        // An owned source arm (unique field, owning unique local, global pointer) joins as a raw pointer;
        // EmitImplicitUniqueFieldMove nulls the taken slot on its path and refuses a global source.
        auto ownedSourceArm = [&](llvm::Value* value, llvm::Value* storage, bool alias,
                                  bool explicitMove) {
            // A detached `move` value (also a parenthesized one) is answered by value identity.
            if (value == nullptr || alias || explicitMove || compiler->IsMovedOutPtrValue(value))
                return false;
            if (isCoreUniqueStructValue(value))
            {
                // A unique interface arm keeps the struct join and its ownership refusal.
                const std::string uniqueName = llvm::cast<llvm::StructType>(value->getType())->getName().str();
                if (compiler->IsInterfaceType(MangledGenericArgument(*compiler, uniqueName))) return false;
                return compiler->IsUniqueFieldReadValue(value)
                    || llvm::isa_and_nonnull<llvm::AllocaInst>(storage)
                    || llvm::isa_and_nonnull<llvm::GlobalVariable>(storage);
            }
            return value->getType()->isPointerTy()
                && llvm::isa_and_nonnull<llvm::GlobalVariable>(storage);
        };
        // The other arm may be any plain pointer (null, a fresh new, a pointer local): it adds no
        // source, exactly as a '??' rhs does.
        const bool trueOwnedArm = ownedSourceArm(trueValue, trueStorage, trueAlias, trueExplicitMove);
        const bool falseOwnedArm = ownedSourceArm(falseValue, falseStorage, falseAlias, falseExplicitMove);
        // Two by-value unique<T> locals keep the struct join (a call argument takes the struct).
        const bool structJoin = isCoreUniqueStructValue(trueValue) && isCoreUniqueStructValue(falseValue);
        const bool anyFieldArm = (isCoreUniqueStructValue(trueValue) && compiler->IsUniqueFieldReadValue(trueValue))
            || (isCoreUniqueStructValue(falseValue) && compiler->IsUniqueFieldReadValue(falseValue));
        const bool lowerUniqueFieldJoin = (trueOwnedArm || falseOwnedArm)
            && (trueOwnedArm || (trueValue != nullptr && trueValue->getType()->isPointerTy()))
            && (falseOwnedArm || (falseValue != nullptr && falseValue->getType()->isPointerTy()))
            && (!structJoin || anyFieldArm);
        if (lowerUniqueFieldJoin)
        {
            auto joinOwnedArm = [&](llvm::Value*& value, llvm::Value* storage,
                                    llvm::BasicBlock*& block,
                                    const LLVMBackend::TypedValue& shape) {
                const std::string nullKey = compiler->UniqueFieldReadNullKey(value);
                if (!isCoreUniqueStructValue(value))
                {
                    compiler->builder->SetInsertPoint(block);
                    compiler->RegisterUniqueFieldRead(value, storage, nullKey);
                    return;
                }
                lowerCoreUniqueField(value, storage, block, nullKey, shape);
                // The get() call may be an invoke that splits the arm: track its new end.
                block = compiler->builder->GetInsertBlock();
            };
            if (trueOwnedArm) joinOwnedArm(trueValue, trueStorage, trueEnd, trueShape);
            if (falseOwnedArm) joinOwnedArm(falseValue, falseStorage, falseEnd, falseShape);
            compiler->SwitchToBlock(resumeBlock);
            if (trueValue == nullptr || falseValue == nullptr) return {};
        }
        // Do arm-local conversions before adding their jumps. In particular, a runtime char*
        // converted to string emits a call to operator string and cannot be inserted after a
        // terminator.
        // Arm-local calls can emit invokes; save their continuation before switching arms.
        llvm::BasicBlock** activeArmEnd = nullptr;
        auto saveActiveArmEnd = [&]() {
            if (activeArmEnd != nullptr)
                if (auto* block = compiler->builder->GetInsertBlock()) *activeArmEnd = block;
        };
        auto atTrue = [&]() {
            saveActiveArmEnd();
            compiler->builder->SetInsertPoint(trueEnd);
            activeArmEnd = &trueEnd;
        };
        auto atFalse = [&]() {
            saveActiveArmEnd();
            compiler->builder->SetInsertPoint(falseEnd);
            activeArmEnd = &falseEnd;
        };
        // A bit-field arm beside a scalar arm of another type joins promoted (C 6.3.1.1p2, clang);
        // arms of one declared type need no conversion and stay the C++ lvalue join.
        if (trueShape.sourceTypeName != falseShape.sourceTypeName)
        {
            const auto peerTrue = trueShape;
            if (trueShape.bitfieldPromotion != 0)
            {
                atTrue();
                if (PromoteBitfieldOperand(compiler, trueShape, falseValue, falseShape.sourceTypeName))
                    trueValue = trueShape.value, trueUnsigned = trueShape.isUnsigned;
            }
            if (falseShape.bitfieldPromotion != 0)
            {
                atFalse();
                if (PromoteBitfieldOperand(compiler, falseShape, peerTrue.value, peerTrue.sourceTypeName))
                    falseValue = falseShape.value, falseUnsigned = falseShape.isUnsigned;
            }
        }
        bool joinUnsigned = TernaryJoinIsUnsigned(
            trueUnsigned,  trueValue->getType()->isIntegerTy()  ? trueValue->getType()->getIntegerBitWidth()  : 0,
            falseUnsigned, falseValue->getType()->isIntegerTy() ? falseValue->getType()->getIntegerBitWidth() : 0);
        auto cxxReferenceRecordType = [&](llvm::Value* value, llvm::Value* storage, bool isAlias) {
            auto* record = llvm::dyn_cast_or_null<llvm::StructType>(
                value != nullptr ? value->getType() : nullptr);
            return isAlias && storage != nullptr && record != nullptr && record->hasName()
                && compiler->IsCxxRecord(record->getName().str());
        };
        const bool trueCxxReference = cxxReferenceRecordType(trueValue, trueStorage, trueAlias);
        const bool falseCxxReference = cxxReferenceRecordType(falseValue, falseStorage, falseAlias);
        const bool trueCxxPointer = trueValue != nullptr && trueValue->getType()->isPointerTy()
            && compiler->IsCxxRecord(InferTernaryArmType(trueValue).TypeName);
        const bool falseCxxPointer = falseValue != nullptr && falseValue->getType()->isPointerTy()
            && compiler->IsCxxRecord(InferTernaryArmType(falseValue).TypeName);
        // Every arm must be addressable (a reference result or a pointer): a by-value arm keeps
        // the value join and its existing diagnostic.
        std::string referenceJoinClass;
        if ((trueCxxReference || falseCxxReference)
            && (trueCxxReference || (trueValue != nullptr && trueValue->getType()->isPointerTy()))
            && (falseCxxReference || (falseValue != nullptr && falseValue->getType()->isPointerTy())))
        {
            // In a call argument the join keeps its arms' class, as the pointer join above does.
            LLVMBackend::TypeAndValue pointerJoinDest = outerExpected;
            if (!pointerJoinDest.Pointer || !compiler->IsCxxRecord(pointerJoinDest.TypeName)
                || inCallArgument_)
            {
                pointerJoinDest = {};
                if (trueCxxPointer) pointerJoinDest = InferTernaryArmType(trueValue);
                else if (falseCxxPointer) pointerJoinDest = InferTernaryArmType(falseValue);
                // A base-class reference arm is the composite class (`c ? refB() : pd` is a B*).
                for (const auto& [isReference, value] : { std::pair{ trueCxxReference, trueValue },
                                                          std::pair{ falseCxxReference, falseValue } })
                {
                    if (!isReference || !pointerJoinDest.Pointer) continue;
                    const LLVMBackend::TypeAndValue reference{ .TypeName = llvm::cast<llvm::StructType>(
                        value->getType())->getName().str(), .Pointer = true, .PointerDepth = 1 };
                    if (compiler->IsCxxDerivedToBasePointer(pointerJoinDest, reference))
                        pointerJoinDest = reference;
                }
                if (inCallArgument_) referenceJoinClass = pointerJoinDest.TypeName;
            }
            const bool wantPointerJoin = pointerJoinDest.Pointer
                && compiler->IsCxxRecord(pointerJoinDest.TypeName);
            if (wantPointerJoin)
            {
                auto addressFor = [&](llvm::Value* value, llvm::Value* storage) {
                    auto source = InferTernaryArmType(value);
                    if (source.Pointer)
                        return compiler->AdjustCxxPointerForStore(
                            pointerJoinDest, source, value, "conditional expression");
                    source.Pointer = true;
                    llvm::Value* address = compiler->AdjustCxxPointerForStore(
                        pointerJoinDest, source, storage, "conditional expression");
                    // The arm is now a `pointerJoinDest` pointer: the call converts the join by it.
                    compiler->RegisterValueElementTypeName(address, pointerJoinDest.TypeName);
                    return address;
                };
                if (trueCxxReference)
                {
                    atTrue();
                    trueValue = addressFor(trueValue, trueStorage);
                    trueStorage = nullptr;
                    trueAlias = false;
                }
                if (falseCxxReference)
                {
                    atFalse();
                    falseValue = addressFor(falseValue, falseStorage);
                    falseStorage = nullptr;
                    falseAlias = false;
                }
                // In a call argument a derived pointer arm moves to the base reference arm's class
                // too (elsewhere the destination's per-arm conversion below does it).
                if (inCallArgument_ && !trueCxxReference && trueCxxPointer)
                {
                    atTrue();
                    trueValue = addressFor(trueValue, trueStorage);
                }
                if (inCallArgument_ && !falseCxxReference && falseCxxPointer)
                {
                    atFalse();
                    falseValue = addressFor(falseValue, falseStorage);
                }
            }
        }
        // `&(c ? a : b)` needs two lvalue arms (clang). A literal, call or postfix ++/-- arm is a prvalue;
        // arms of different types join through a conversion, also a prvalue (a cast arm was converted by its type).
        const bool addressOperand = TernaryIsAddressOperand(ctx);
        const bool memberReceiver = TernaryIsMemberReceiver(ctx);
        const bool assignmentTarget = TernaryIsAssignmentTarget(ctx);
        // A right operand of a C++ operator (`c op= (b ? k : j)`, `c * (...)`, `x = (...)`): a cast arm
        // makes the whole join a prvalue (clang). One verdict here; the operator paths read isRvalue.
        const bool compoundOperand = !assignmentTarget && IsOperatorRightOperand(ctx);
        const bool trueArmIsRvalue = trueShape.isRvalue
            || ((addressOperand || memberReceiver || compoundOperand) && isExplicitValueCastArm(expressionTrueCtx));
        const bool falseArmIsRvalue = falseShape.isRvalue
            || ((addressOperand || memberReceiver || compoundOperand) && isExplicitValueCastArm(expressionFalseCtx));
        auto armSourceType = [](llvm::Value* arm) -> llvm::Type* {
            if (auto* cast = llvm::dyn_cast<llvm::CastInst>(arm)) return cast->getSrcTy();
            return arm->getType();
        };
        /*
         * `long` is its own type at the target's width: int/long (LLP64) or long/i64 (LP64) arms share
         * an LLVM type yet differ in C++, so a join feeding C++ is converted. Named arms only.
         */
        auto armPrimitiveName = [&](const LLVMBackend::TypedValue& shape, llvm::Value* storage) -> std::string {
            if (storage != nullptr)
                if (const auto* source = compiler->FindVariableByStorage(storage);
                    source != nullptr && source->TypeAndValue.PointerDepth == 0 && !source->TypeAndValue.Pointer)
                    return CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(source->TypeAndValue.TypeName));
            if (shape.hasSourceType && shape.sourceType.get().PointerDepth == 0 && !shape.sourceType.get().Pointer)
                return CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(shape.sourceType.get().TypeName));
            return {};
        };
        // The joined C++ type of same-width arms whose names differ through `long`, else "".
        auto longArmJoinName = [&]() -> std::string {
            if (trueValue == nullptr || falseValue == nullptr || !trueValue->getType()->isIntegerTy()
                || armSourceType(trueValue) != armSourceType(falseValue))
                return {};
            const std::string trueName = armPrimitiveName(trueShape, trueStorage);
            const std::string falseName = armPrimitiveName(falseShape, falseStorage);
            auto rank = [](const std::string& n) {
                return (n == "i64" || n == "u64") ? 2 : (n == "long" || n == "ulong") ? 1 : 0;
            };
            if (trueName.empty() || falseName.empty() || trueName == falseName
                || (rank(trueName) != 1 && rank(falseName) != 1)
                || !compiler->IsPrimitiveTypeName(trueName) || !compiler->IsPrimitiveTypeName(falseName))
                return {};
            if (rank(trueName) != rank(falseName))
                return rank(trueName) > rank(falseName) ? trueName : falseName;
            return "ulong";
        };
        // The C++ identity of the join; only a C++ binding sees it as mixed types - a native '?:'
        // lvalue join (and '&') stays width-based. A `+=` operand parses before its C++ operator is known,
        // so the identity itself is kept for overload selection either way.
        const std::string longJoinName = longArmJoinName();
        // Scalar arms of different types (width or signedness) join through a conversion: a prvalue (clang).
        const bool scalarArmTypesDiffer = trueValue != nullptr && falseValue != nullptr
            && (armSourceType(trueValue) != armSourceType(falseValue) || trueUnsigned != falseUnsigned
                || (inCxxCallArgument_ && !longJoinName.empty()));
        if (addressOperand && trueValue != nullptr && falseValue != nullptr
            && !trueValue->getType()->isPointerTy() && !falseValue->getType()->isPointerTy())
        {
            // C++ class arms are categorized by the C++ prvalue path ('&' names the C++ temporary); the
            // MSVC sret temp is an owned temp here, Itanium's register return is not.
            auto isCxxRecordArm = [&](llvm::Value* arm) {
                auto* st = llvm::dyn_cast<llvm::StructType>(arm->getType());
                return st != nullptr && st->hasName() && compiler->IsCxxRecord(st->getName().str());
            };
            const bool cxxRecordArms = isCxxRecordArm(trueValue) && isCxxRecordArm(falseValue);
            if (!cxxRecordArms
                && (!isAddressableLvalue(trueValue, trueStorage) || !isAddressableLvalue(falseValue, falseStorage)
                    || trueArmIsRvalue || falseArmIsRvalue))
                LogErrorContext(ctx, "cannot take the address of a '?:' unless both arms are lvalues; "
                    "a postfix ++/-- arm, a literal or a call result is a prvalue");
            else if (armSourceType(trueValue) != armSourceType(falseValue) || trueUnsigned != falseUnsigned)
                LogErrorContext(ctx, "cannot take the address of a '?:' whose arms have different types; "
                    "the converted result is a prvalue");
        }
        if (memberReceiver && collapseLvalueSink
            && TernaryMemberReceiverIsAssignmentTarget(
                compiler, ctx, trueValue != nullptr ? trueValue->getType() : nullptr)
            && trueValue != nullptr && falseValue != nullptr
            && trueValue->getType() == falseValue->getType()
            && trueValue->getType()->isStructTy()
            && !compiler->IsCxxRecord(llvm::cast<llvm::StructType>(trueValue->getType())->getName().str())
            && (trueArmIsRvalue || falseArmIsRvalue))
            LogErrorContext(ctx, "cannot assign to a member of a '?:' unless both arms are lvalues");
        const bool liftedArm = LiftTernaryFunctionArmToClosure(ctx, trueValue, falseValue, trueShape,
                                        falseShape, trueStorage, falseStorage, atTrue, atFalse);
        if (!UnifyTernaryArmTypes(ctx, trueValue, falseValue, trueShape, falseShape,
                trueStorage, falseStorage, atTrue, atFalse, trueOcc, falseOcc,
                trueUnsigned, falseUnsigned, TernaryInterfaceDestination(*compiler, outerExpected),
                !inCallArgument_ && (outerExpected.Pointer || outerExpected.PointerDepth > 0),
                        &outerExpected, use == ResultUse::Discard ? nullptr : branchBlock))
        {
            atTrue(); compiler->CreateJump(resumeBlock);
            atFalse(); compiler->CreateJump(resumeBlock);
            compiler->SwitchToBlock(resumeBlock);
            return {};
        }
        /*
         * C++ composite pointer type: arms pointing at a C++ class and at a public base of it join
         * as the base ([expr.cond]/7); one class (or one class beside null) joins as itself. The
         * derived arm is converted on its own path before the PHI (a base at a non-zero offset
         * moves the address; null stays null), then both to a pointer destination's base.
         */
        LLVMBackend::TypeAndValue compositeCxxPointee;
        if (trueValue != nullptr && falseValue != nullptr
            && trueValue->getType()->isPointerTy() && falseValue->getType()->isPointerTy())
        {
            auto armPointer = [&](const LLVMBackend::TypedValue& shape, llvm::Value* value) {
                auto type = InferTernaryArmType(shape);
                if (!type.Pointer || type.ElemPointer || type.ValuePointerDepth() != 1
                    || type.IsInterface || type.IsInterfacePointer || type.IsFunctionPointer
                    || type.IsArrayView || shape.isArrayView)
                    return LLVMBackend::TypeAndValue{};
                // The value's ledger pointee wins, as adjustCxxPointerArm reads it: a CFlat pointer
                // cast `(B*)d` keeps d's address, so the arm still points at the derived class.
                const auto ledger = InferTernaryArmType(value);
                if (ledger.Pointer && compiler->IsCxxRecord(compiler->ResolveTypeAlias(ledger.TypeName)))
                    type.TypeName = ledger.TypeName;
                type.TypeName = compiler->ResolveTypeAlias(type.TypeName);
                return compiler->IsCxxRecord(type.TypeName) ? type : LLVMBackend::TypeAndValue{};
            };
            const auto trueType = armPointer(trueShape, trueValue);
            const auto falseType = armPointer(falseShape, falseValue);
            const bool trueToBase = trueType.Pointer && falseType.Pointer
                && compiler->IsCxxDerivedToBasePointer(trueType, falseType);
            const bool falseToBase = trueType.Pointer && falseType.Pointer && !trueToBase
                && compiler->IsCxxDerivedToBasePointer(falseType, trueType);
            const bool sameClass = trueType.Pointer && falseType.Pointer
                && trueType.TypeName == falseType.TypeName;
            auto armNull = [](const LLVMBackend::TypedValue& shape, llvm::Value* value) {
                return llvm::isa<llvm::ConstantPointerNull>(value)
                    || (shape.hasSourceType && shape.sourceType.get().IsCxxNullptrT);
            };
            const bool trueNull = armNull(trueShape, trueValue);
            const bool falseNull = armNull(falseShape, falseValue);
            const bool nullBeside = (trueNull && falseType.Pointer && !falseNull)
                || (falseNull && trueType.Pointer && !trueNull);
            if (trueToBase || falseToBase || sameClass || nullBeside)
            {
                compositeCxxPointee = LLVMBackend::TypeAndValue{
                    .TypeName = (trueToBase || trueNull ? falseType : trueType).TypeName,
                    .Pointer = true, .PointerDepth = 1 };
                // A destination the composite reaches converts both arms from it; any other
                // destination sees the composite (a derived-pointer store is still accepted: p3 issue).
                if (!pointerJoinDest.Pointer
                    || (pointerJoinDest.TypeName != compositeCxxPointee.TypeName
                        && !compiler->IsCxxDerivedToBasePointer(compositeCxxPointee, pointerJoinDest)))
                    pointerJoinDest = compositeCxxPointee;
                atTrue();
                if (trueToBase)
                    trueValue = compiler->AdjustCxxPointerForStore(
                        compositeCxxPointee, trueType, trueValue, "conditional expression");
                if (!trueNull) adjustCxxPointerArm(trueValue, &compositeCxxPointee);
                atFalse();
                if (falseToBase)
                    falseValue = compiler->AdjustCxxPointerForStore(
                        compositeCxxPointee, falseType, falseValue, "conditional expression");
                if (!falseNull) adjustCxxPointerArm(falseValue, &compositeCxxPointee);
            }
        }
        if (!compositeCxxPointee.Pointer)
        {
            // A fixed array arm (or a row `arr[1]`) converts as the pointer it decays to
            // (`c ? derivedArr : basePtr`).
            auto decayedArm = [&](const LLVMBackend::TypedValue& shape) {
                const auto type = InferTernaryArmType(shape);
                return type.ConstArraySize > 0 || !type.Rare.get().ConstInnerDimensions.empty()
                    ? LLVMBackend::ArrayDecayedPointer(type) : LLVMBackend::TypeAndValue{};
            };
            const auto trueArray = decayedArm(trueShape);
            const auto falseArray = decayedArm(falseShape);
            atTrue();
            adjustCxxPointerArm(trueValue, trueArray.Pointer ? &trueArray : nullptr);
            atFalse();
            adjustCxxPointerArm(falseValue, falseArray.Pointer ? &falseArray : nullptr);
        }
        // The fat interface LLVM type is shared by every interface. Rebox each moved arm against
        // the declared return interface after unification, using the per-value source-interface
        // ledger; this also handles parent/derived arms whose LLVM types are identical.
        if ((joinExpected.IsInterface || expectedUniqueInterface)
            && trueValue->getType() == compiler->GetFatPtrType()
            && falseValue->getType() == compiler->GetFatPtrType())
        {
            std::string target = joinExpected.TypeName;
            if (compiler->IsCoreUniqueType(target))
                target = MangledGenericArgument(*compiler, target);
            atTrue();
            trueValue = compiler->ReboxInterfaceIfNeeded(
                trueValue, compiler->FindFatInterfaceValueTypeName(trueValue), target);
            atFalse();
            falseValue = compiler->ReboxInterfaceIfNeeded(
                falseValue, compiler->FindFatInterfaceValueTypeName(falseValue), target);
        }
        if (trueValue->getType()->isVoidTy())
        {
            atTrue(); compiler->CreateJump(resumeBlock);
            atFalse(); compiler->CreateJump(resumeBlock);
            compiler->SwitchToBlock(resumeBlock);
            if (std::find(discardedNestedArms_.begin(), discardedNestedArms_.end(), ctx)
                == discardedNestedArms_.end())
                LogErrorContext(ctx, "ternary branches must produce a value; 'void' is not allowed");
            return {};
        }

        // An arm that only BECAME a string in unification is a wrapped char* literal, borrowing
        // nothing the flush could free, so copying after it is safe (see FinishTernaryArm).
        auto* strTy = llvm::StructType::getTypeByName(*compiler->context, "string");
        bool ownedString = false;
        if (strTy != nullptr && trueValue->getType() == strTy)
        {
            // A moved arm's buffer has no other owner (its source is zeroed): the join takes it.
            if (trueExplicitMove) trueOwnedString = true;
            if (falseExplicitMove) falseOwnedString = true;
            if (!braceCharPtrJoin_)
            {
                if (!trueOwnedString)  { atTrue();  trueValue  = AdoptTernaryStringArm(compiler, trueValue,  trueOwnedString); }
                if (!falseOwnedString) { atFalse(); falseValue = AdoptTernaryStringArm(compiler, falseValue, falseOwnedString); }
            }
            // In a call argument the arms carry their own owned bit (FinishTernaryArm).
            ownedString = (trueOwnedString && falseOwnedString)
                || (braceCharPtrJoin_ && inCallArgument_);
        }
        std::unique_ptr<TernaryArrayJoinState> rawJoinData;
        rawJoinData = PrepareTernaryArrayJoinState(
            trueValue, falseValue, trueStorage, falseStorage, trueShape, falseShape,
            atTrue, atFalse);
        const bool rawArrayJoin = rawJoinData != nullptr;
        // A named function arm becomes its thin pointer BEFORE the join: after the PHI the Function
        // (and so its signature) is gone. The function's own signature is the arm's type here.
        atTrue();
        trueValue = compiler->BareFunctionToThinValue(trueValue, nullptr);
        atFalse();
        falseValue = compiler->BareFunctionToThinValue(falseValue, nullptr);
        llvm::AllocaInst* trueAliasTemp = nullptr;
        llvm::AllocaInst* falseAliasTemp = nullptr;
        if (compiler->currentFunctionReturnTV.IsAlias || trueAlias || falseAlias)
        {
            if (trueStorage == nullptr)
                trueAliasTemp = compiler->AllocaAtEntry(trueValue->getType(), nullptr, "alias_join_true");
            if (falseStorage == nullptr)
                falseAliasTemp = compiler->AllocaAtEntry(falseValue->getType(), nullptr, "alias_join_false");
            // A mixed join has no one source slot on the owning arm. Keep that arm in a
            // temporary slot so the alias-return path can preserve the old permissive shape;
            // the borrowed arm still returns its real storage when selected.
            if (trueAliasTemp != nullptr)
            {
                atTrue();
                compiler->builder->CreateStore(trueValue, trueAliasTemp);
            }
            if (falseAliasTemp != nullptr)
            {
                atFalse();
                compiler->builder->CreateStore(falseValue, falseAliasTemp);
            }
        }
        // T197: a closure join with an owned temp arm (call result or lambda literal) MOVES that
        // temp into the join - no copy, no extra retain. The arm that is not selected never runs,
        // so its temp never exists and needs no drop. A borrowed closure arm is copied in its own
        // block, so the join owns exactly one closure on every path and the join registers it.
        const bool closureJoinOwnsArms = trueValue != nullptr && falseValue != nullptr
            && trueValue->getType() == compiler->GetClosureFatPtrType()
            && falseValue->getType() == compiler->GetClosureFatPtrType()
            && (compiler->IsOwnedClosureTemp(trueValue) || compiler->IsOwnedClosureTemp(falseValue));
        if (closureJoinOwnsArms)
        {
            auto ownClosureArm = [&](llvm::Value*& arm) {
                if (compiler->IsOwnedClosureTemp(arm))
                {
                    compiler->UnregisterOwnedClosureTemp(arm);
                    compiler->UnregisterOwnedStructTempsHolding(arm);
                    return;
                }
                llvm::Value* owned = CloneTernaryClosureValue(arm, ctx);
                if (owned != arm) compiler->UnregisterOwnedClosureTemp(owned);
                arm = owned;
            };
            atTrue();
            ownClosureArm(trueValue);
            atFalse();
            ownClosureArm(falseValue);
        }
        // Lowered CFlat struct join: one shared temp; move arms move fields in, copy arms copy,
        // fresh call arms build in place (clang prvalue conditional, no zeroed bitwise join).
        // A plain `=` or named brace field of a struct join decides per ARM: a named non-move arm is
        // copied inside its own block, a move or temporary arm transfers. One copy after the join
        // would run on a moved-out source (leak) or copy the wrong bits for a mixed join.
        auto decidedPerLeaf = [&](antlr4::tree::ParseTree* arm) {
            auto* nested = SoleTernaryExpression(arm);
            return nested != nullptr && std::find(perLeafOwnedJoins_.begin(), perLeafOwnedJoins_.end(),
                static_cast<antlr4::ParserRuleContext*>(nested)) != perLeafOwnedJoins_.end();
        };
        auto isSameTypeJoinCast = [&](CFlatParser::CastExpressionContext* cast) {
            if (cast == nullptr || cast->castTypeName() == nullptr) return false;
            bool ownsLocalMemberOrBrace = false;
            for (auto* parent = cast->parent; parent != nullptr; parent = parent->parent)
            {
                if (parent == ctorFieldArgument_ || RuleAs<CFlatParser::FieldInitContext>(parent) != nullptr)
                {
                    ownsLocalMemberOrBrace = true;
                    break;
                }
                if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(parent);
                    assignment != nullptr && assignment->assignmentOperator() != nullptr)
                {
                    auto* postfix = assignment->unaryExpression() != nullptr
                        ? assignment->unaryExpression()->postfixExpression() : nullptr;
                    auto* primary = postfix != nullptr ? postfix->primaryExpression() : nullptr;
                    auto* identifier = primary != nullptr && primary->genericIdentifier() != nullptr
                        ? primary->genericIdentifier()->Identifier() : nullptr;
                    if (postfix != nullptr && postfix->children.size() > 1
                        && identifier != nullptr)
                    {
                        auto storage = compiler->FindVariableStorage(identifier->getText());
                        ownsLocalMemberOrBrace = storage.Storage != nullptr
                            && llvm::isa<llvm::AllocaInst>(storage.Storage)
                            && !compiler->IsFunctionParameterStorage(storage.Storage);
                    }
                    break;
                }
            }
            if (!ownsLocalMemberOrBrace) return false;
            const auto castType = ParseCastTypeName(cast->castTypeName(), false, cast);
            const auto armType = InferTernaryArmType(trueShape);
            return !castType.Pointer && !castType.ElemPointer && !castType.IsArrayView
                && compiler->ResolveTypeAlias(castType.TypeName)
                    == compiler->ResolveTypeAlias(armType.TypeName);
        };
        const auto ownedSourceKind = OwnedJoinSourceKind(OutermostArmJoin(ctx), isSameTypeJoinCast,
            ctorFieldArgument_);
        const bool trueOwnedNested = decidedPerLeaf(expressionTrueCtx);
        const bool falseOwnedNested = decidedPerLeaf(expressionFalseCtx);
        // A re-walked nested join records itself afresh below; the outermost ends the nest.
        if (OutermostArmJoin(ctx) == ctx) { perLeafOwnedJoins_.clear(); perArmOwnedTopJoins_.erase(ctx); }
        else std::erase(perLeafOwnedJoins_, static_cast<antlr4::ParserRuleContext*>(ctx));
        const int joinKind = trueValue != nullptr && falseValue != nullptr && !trueAlias && !falseAlias
            && !closureJoinOwnsArms && use == ResultUse::Value
            && trueValue->getType() == falseValue->getType() && trueValue->getType()->isStructTy()
            // An owning arm beside a borrow (no explicit move) is the mixed-ownership diagnostic's case.
            // A nested join arm that decided its own leaves is a fresh owned value.
            && (trueExplicitMove || falseExplicitMove || trueOwnedNested || falseOwnedNested
                || compiler->TernaryArmJoinsOwning(trueValue) == compiler->TernaryArmJoinsOwning(falseValue))
            // Every join of a nest decides per leaf, keyed on where the outermost join lands.
            ? ownedSourceKind : 0;
        // A parameter arm keeps master's join (the plain store's rules), except a `move T` parameter
        // into a brace field, which master double-frees: 0 = no parameter, 1 = by-value, 2 = move.
        auto paramArmKind = [&](llvm::Value* storage) {
            if (!compiler->IsFunctionParameterStorage(storage)) return 0;
            const auto* param = compiler->FindVariableByStorage(storage);
            return param != nullptr && param->TypeAndValue.IsMove ? 2 : 1;
        };
        const int trueParamArm = joinKind != 0 ? paramArmKind(trueStorage) : 0;
        const int falseParamArm = joinKind != 0 ? paramArmKind(falseStorage) : 0;
        const bool masterParamJoin = joinKind == 3 ? (trueParamArm == 1 || falseParamArm == 1)
            : (trueParamArm != 0 || falseParamArm != 0);
        const int ownedKind = masterParamJoin ? 0 : joinKind;
        const std::string armType = ownedKind != 0 ? InferTernaryArmType(trueShape).TypeName : std::string();
        // A whole core-unique variable arm into a brace field is refused like `{ u = x }`;
        // a field arm keeps its implicit move.
        if (ownedKind == 3 && compiler->IsCoreUniqueType(armType)
            && armType == InferTernaryArmType(falseShape).TypeName)
        {
            auto refuseSlotArm = [&](llvm::Value* arm, llvm::Value* storage, bool explicitMove, bool rvalue,
                                     const LLVMBackend::TypeAndValue& armTv) {
                if (explicitMove || rvalue || !(llvm::isa_and_nonnull<llvm::AllocaInst>(storage)
                        || llvm::isa_and_nonnull<llvm::GlobalVariable>(storage)))
                    return false;
                LLVMBackend::NamedVariable armNV;
                armNV.TypeAndValue = armTv;
                armNV.Storage = storage;
                armNV.CallerName = armType;
                bool outCopied = false;
                return RejectOwningValueCopyIntoField(armNV, arm, false, outCopied, ctx);
            };
            if (!refuseSlotArm(trueValue, trueStorage, trueExplicitMove, trueShape.isRvalue,
                    InferTernaryArmType(trueShape)))
                refuseSlotArm(falseValue, falseStorage, falseExplicitMove, falseShape.isRvalue,
                    InferTernaryArmType(falseShape));
        }
        if (ownedKind != 0 && !armType.empty() && armType != "string"
            && armType == InferTernaryArmType(falseShape).TypeName
            && !compiler->IsCxxRecord(armType) && compiler->IsOwningValueType(armType)
            && !compiler->HasForeignNontrivialCxxField(armType)
            // A non-copyable named arm is refused only at a member or brace field, where a copy
            // would alias; a core unique field keeps its implicit move (as `x.u = y.u` does).
            && (compiler->IsCopyableType(armType)
                || (ownedKind >= 2 && !compiler->IsCoreUniqueType(armType))))
        {
            const bool copyable = compiler->IsCopyableType(armType);
            // Only a named non-move arm copies or is refused; a move, call or tuple-literal arm owns its value.
            // Either way the join is a fresh owned value, so it takes no storage.
            auto ownArm = [&](llvm::Value*& arm, llvm::Value*& storage, bool explicitMove,
                              bool rvalue, antlr4::tree::ParseTree* armCtx,
                              const LLVMBackend::TypeAndValue& armTv) {
                if (storage != nullptr && !explicitMove && !rvalue && !IsTupleLiteralArmTree(armCtx)
                    && !(armCtx == expressionTrueCtx ? trueOwnedNested : falseOwnedNested))
                {
                    if (!copyable)
                    {
                        LLVMBackend::NamedVariable armNV;
                        armNV.TypeAndValue = armTv;
                        armNV.Storage = storage;
                        armNV.CallerName = armType;
                        bool outCopied = false;
                        RejectOwningValueCopyIntoField(armNV, arm, false, outCopied, ctx);
                    }
                    else
                    {
                        AssignSourceKind kind;
                        llvm::Value* owned = ClassifyOwningAssignSource(arm, armType, false, ctx, kind);
                        if (kind == AssignSourceKind::Copy) arm = owned;
                    }
                }
                storage = nullptr;
            };
            atTrue();
            ownArm(trueValue, trueStorage, trueExplicitMove, trueShape.isRvalue, expressionTrueCtx,
                InferTernaryArmType(trueShape));
            atFalse();
            ownArm(falseValue, falseStorage, falseExplicitMove, falseShape.isRvalue, expressionFalseCtx,
                InferTernaryArmType(falseShape));
            if (OutermostArmJoin(ctx) != ctx) perLeafOwnedJoins_.push_back(ctx);
            else perArmOwnedTopJoins_.insert(ctx);
        }
        const std::string loweredJoinName = trueValue != nullptr && falseValue != nullptr
            && trueValue->getType() == falseValue->getType()
            && trueValue->getType()->isStructTy()
            ? (llvm::cast<llvm::StructType>(trueValue->getType())->hasName()
                ? llvm::cast<llvm::StructType>(trueValue->getType())->getName().str() : std::string())
            : std::string();
        const bool truePrvalueSubobject = trueShape.isRvalue && trueStorage != nullptr
            && compiler->IsFieldOfOwnedStructTemp(trueStorage, trueValue);
        const bool falsePrvalueSubobject = falseShape.isRvalue && falseStorage != nullptr
            && compiler->IsFieldOfOwnedStructTemp(falseStorage, falseValue);
        // An incomplete (never-completed) C++ class has no first-class value: a PHI or alloca of it fails the
        // verifier. Its join is the poison value; the selected object is named by the storage join.
        const bool opaqueRecordJoin = trueValue != nullptr && falseValue != nullptr
            && trueValue->getType() == falseValue->getType()
            && compiler->IsNeverCompletedImportedRecord(trueValue->getType());
        const bool loweredJoinArms = !cxxTernaryDecl && use != ResultUse::Discard && !opaqueRecordJoin
            && !closureJoinOwnsArms && !trueAlias && !falseAlias
            && (trueExplicitMove || falseExplicitMove || trueJoinSlot != nullptr
                || falseJoinSlot != nullptr || trueLoweredRetTemp != nullptr
                || falseLoweredRetTemp != nullptr || truePrvalueSubobject
                || falsePrvalueSubobject
                // A brace field is copy-constructed (C++ `W{ k ? a : b }`): two lvalue arms copy into the temp.
                || (use == ResultUse::Value && ownedSourceKind == 3)) && !loweredJoinName.empty()
            && compiler->NeedsCxxLoweringType(loweredJoinName)
            && (trueExplicitMove ? trueStorage != nullptr
                : trueJoinSlot != nullptr || trueLoweredRetTemp != nullptr || trueStorage != nullptr)
            && (falseExplicitMove ? falseStorage != nullptr
                : falseJoinSlot != nullptr || falseLoweredRetTemp != nullptr || falseStorage != nullptr);
        llvm::AllocaInst* loweredJoinTemp = nullptr;
        // `z = k ? move a : move b` is an xvalue join: clang move-assigns z from the selected source
        // with no temp, so each arm restores and re-arms its source and the join names its storage.
        // A nested all-move arm of such an assignment, or of a discarded all-move join, is an xvalue
        // join too: the outermost join names the selected leaf's storage, no inner temp.
        auto* xvalueTop = OutermostArmJoin(ctx);
        const bool loweredXvalueAssign = loweredJoinArms && keepBothMoved
            && use == ResultUse::Value
            && (xvalueTop == ctx || (armAllMoves(xvalueTop->expression())
                && armAllMoves(xvalueTop->conditionalExpression())))
            && (IsPlainAssignmentSource(xvalueTop)
                || std::find(discardedNestedArms_.begin(), discardedNestedArms_.end(), ctx)
                    != discardedNestedArms_.end());
        if (loweredXvalueAssign)
        {
            // A nested xvalue join arm already restored and re-armed its own sources.
            if (!llvm::isa<llvm::PHINode>(trueStorage))
            {
                atTrue();
                compiler->builder->CreateStore(trueValue, trueStorage);
                compiler->MarkStorageNotExplicitlyMovedNull(trueStorage);
            }
            if (!llvm::isa<llvm::PHINode>(falseStorage))
            {
                atFalse();
                compiler->builder->CreateStore(falseValue, falseStorage);
                compiler->MarkStorageNotExplicitlyMovedNull(falseStorage);
            }
        }
        else if (loweredJoinArms)
        {
            llvm::Type* loweredType = trueValue->getType();
            auto* joinTemp = compiler->CreateAlloca(loweredType);
            LLVMBackend::MarkJoinTempSlot(joinTemp);
            auto buildLoweredArm = [&](llvm::Value* value, llvm::Value* storage, bool explicitMove,
                                       bool prvalueSubobject, llvm::AllocaInst* freshTemp) {
                if (freshTemp != nullptr)
                {
                    compiler->UnregisterOwnedStructTemp(freshTemp);
                    freshTemp->replaceAllUsesWith(joinTemp);
                    return;
                }
                if (explicitMove || prvalueSubobject)
                {
                    if (explicitMove) compiler->builder->CreateStore(value, storage);
                    // A const lvalue arm makes the composite const: the moved arm is copied.
                    if (lvalueJoinConst())
                        compiler->EmitLoweredMemberwiseCopy(loweredJoinName, loweredType, joinTemp,
                            storage, "into a conditional expression");
                    else
                        compiler->EmitLoweredMemberwiseMove(loweredJoinName, loweredType, joinTemp,
                            storage, "into a conditional expression");
                    // The source is left a live moved-from object, so its scope exit destroys it.
                    if (explicitMove) compiler->MarkStorageNotExplicitlyMovedNull(storage);
                    return;
                }
                compiler->EmitLoweredMemberwiseCopy(loweredJoinName, loweredType, joinTemp,
                    storage, "into a conditional expression");
            };
            // A constructed arm (`LU(5)`) is the load of its own arm-owned temp: built in place too.
            auto freshArmTemp = [&](llvm::Value* value, llvm::Value* storage, bool explicitMove,
                                    llvm::AllocaInst* known,
                                    const LLVMBackend::OwnedTempMark& armMark) -> llvm::AllocaInst* {
                if (known != nullptr || explicitMove) return known;
                auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
                auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(storage);
                if (load == nullptr || slot == nullptr || load->getPointerOperand() != slot
                    || slot->getAllocatedType() != loweredType
                    || compiler->FindVariableByStorage(slot) != nullptr
                    || !compiler->IsOwnedStructTempSince(armMark, slot))
                    return nullptr;
                return slot;
            };
            // A throwing member copy emits an invoke that splits the arm block: track its new end.
            atTrue();
            buildLoweredArm(trueValue, trueStorage, trueExplicitMove, truePrvalueSubobject,
                freshArmTemp(trueValue, trueStorage, trueExplicitMove,
                    trueJoinSlot != nullptr ? trueJoinSlot : trueLoweredRetTemp, trueMark));
            trueEnd = compiler->builder->GetInsertBlock();
            atFalse();
            buildLoweredArm(falseValue, falseStorage, falseExplicitMove, falsePrvalueSubobject,
                freshArmTemp(falseValue, falseStorage, falseExplicitMove,
                    falseJoinSlot != nullptr ? falseJoinSlot : falseLoweredRetTemp, falseMark));
            falseEnd = compiler->builder->GetInsertBlock();
            loweredJoinTemp = joinTemp;
            // The join temp owns the selected arm; a per-arm owner (argtemp) would destroy it again.
            compiler->UnregisterOwnedStructTempsHolding(trueValue);
            compiler->UnregisterOwnedStructTempsHolding(falseValue);
        }
        atTrue();
        trueBr = compiler->CreateJump(resumeBlock);
        atFalse();
        falseBr = compiler->CreateJump(resumeBlock);
        compiler->SwitchToBlock(resumeBlock);
        llvm::Value* phi = nullptr;
        if (opaqueRecordJoin)
            phi = llvm::PoisonValue::get(trueValue->getType());
        else
        {
            auto* valuePhi = compiler->builder->CreatePHI(trueValue->getType(), 2, "ternary");
            valuePhi->addIncoming(trueValue,  trueEnd);
            valuePhi->addIncoming(falseValue, falseEnd);
            phi = valuePhi;
        }
        if (testedOwners) testedOwnerJoin_ = phi;
        compiler->RegisterJoinArmCastOccurrence(phi, 0, trueOcc);
        compiler->RegisterJoinArmCastOccurrence(phi, 1, falseOcc);
        compiler->PropagateProducedTempValue(trueValue, phi);
        compiler->PropagateProducedTempValue(falseValue, phi);
        // A pointer join with a storage-less arm (`x + 1`, a call, a literal) is a pointer prvalue:
        // a non-const `T*&` argument refuses it, as clang does (LowerAliasByPointerArg reads this mark).
        if (trueValue != nullptr && falseValue != nullptr && trueValue->getType()->isPointerTy()
            && falseValue->getType()->isPointerTy() && (trueStorage == nullptr || falseStorage == nullptr))
            llvm::cast<llvm::PHINode>(phi)->setMetadata("cflat.ptr.prvalue.join",
                llvm::MDNode::get(compiler->builder->getContext(), {}));
        llvm::Value* storageJoin = nullptr;
        // Both arms are addressable values: join their STORAGE as well, so the result names the
        // SELECTED object instead of becoming a detached copy of the joined value.
        llvm::Value* cxxLvalueStorageJoin = nullptr;
        bool cxxRecordJoin = false;
        if (trueValue != nullptr && trueValue->getType()->isStructTy())
        {
            auto* structTy = llvm::cast<llvm::StructType>(trueValue->getType());
            cxxRecordJoin = structTy->hasName() && compiler->IsCxxRecord(structTy->getName().str());
        }
        const bool mixedCxxRecordCategories = cxxRecordJoin
            && (trueShape.isRvalue != falseShape.isRvalue);
        // Two addressable arms join their STORAGE, record or plain scalar: `c ? a : b` selects
        // an OBJECT, so a C++ `T&` parameter must bind the selected one, not a copy. POINTER
        // joins are excluded - their ownership analysis reads the value, not a joined slot.
        const bool scalarLvalueJoin = !cxxRecordJoin && trueValue != nullptr
            && (trueValue->getType()->isIntegerTy() || trueValue->getType()->isFloatingPointTy())
            && (trueShape.isExplicitMove || !trueSlotRewritten)
            && (falseShape.isExplicitMove || !falseSlotRewritten)
            && !scalarArmTypesDiffer;
        const bool collapseSinkJoin = collapseLvalueSink && isOwningRecordValue(trueValue)
            && isOwningRecordValue(falseValue)
            && isAddressableLvalue(trueValue, trueStorage)
            && isAddressableLvalue(falseValue, falseStorage)
            && !trueTempField && !falseTempField;
        // `&(c ? a : b)` names the SELECTED lvalue in every context (call argument, return, assignment):
        // without this join the address is taken of a copy of the joined value.
        // Pointer arms keep their own slot join (pointerSlotJoin), so only record and scalar arms here.
        const bool addressLvalueJoin = addressOperand
            && trueValue != nullptr && falseValue != nullptr
            && !trueValue->getType()->isPointerTy() && !falseValue->getType()->isPointerTy()
            && isAddressableLvalue(trueValue, trueStorage)
            && isAddressableLvalue(falseValue, falseStorage)
            && !trueTempField && !falseTempField;
        // `(c ? a : b).f` names the selected record too, so `.f = v` writes it (clang); owning arms keep the value join.
        const bool memberReceiverJoin = memberReceiver && trueValue != nullptr
            && falseValue != nullptr && trueValue->getType()->isStructTy()
            && falseValue->getType()->isStructTy() && !isOwningRecordValue(trueValue)
            && !isOwningRecordValue(falseValue)
            && !trueArmIsRvalue && !falseArmIsRvalue
            && isAddressableLvalue(trueValue, trueStorage) && isAddressableLvalue(falseValue, falseStorage)
            && !trueTempField && !falseTempField;
        // `c op= (b ? k : j)`: a scalar selected slot binds the C++ `T&` operand, as a call argument does.
        const bool compoundScalarOperandJoin = compoundOperand && scalarLvalueJoin
            && !trueArmIsRvalue && !falseArmIsRvalue;
        // `(c ? a : b) += v` on native records: the operator writes the SELECTED object (clang), never a joined copy.
        auto nativeRecordArm = [&](llvm::Value* value) {
            auto* st = llvm::dyn_cast_or_null<llvm::StructType>(value != nullptr ? value->getType() : nullptr);
            return st != nullptr && st->hasName() && !compiler->IsCxxRecord(st->getName().str());
        };
        // Plain `=` on owning records keeps the sink join (already writes the selected object).
        bool assignCompound = false;
        const bool assignmentLhs = TernaryIsAssignmentTargetLhs(ctx, &assignCompound);
        const bool ownedPlainArms = !assignCompound
            && (isOwningRecordValue(trueValue) || isOwningRecordValue(falseValue));
        const bool assignTargetRecord = assignmentLhs && !ownedPlainArms
            && nativeRecordArm(trueValue) && nativeRecordArm(falseValue);
        const bool assignTargetJoin = assignTargetRecord
            && trueValue->getType() == falseValue->getType()
            && !trueArmIsRvalue && !falseArmIsRvalue
            && isAddressableLvalue(trueValue, trueStorage) && isAddressableLvalue(falseValue, falseStorage)
            && !trueTempField && !falseTempField;
        if (assignTargetRecord && !assignTargetJoin)
        {
            if (assignCompound)
                LogErrorContext(ctx, "the conditional left operand of a compound assignment must select an "
                    "addressable object in both arms: an arm here is a temporary or converted value");
            else
                LogErrorContext(ctx, "the conditional left operand of an assignment must select an "
                    "addressable object in both arms: an arm here is a temporary or converted value");
            return {};
        }
        // `(c ? a : b) - 1` on native records: an operator runs on the SELECTED object, owning arms too.
        // An owning rvalue arm's registered temp is its object: the join selects those slots.
        llvm::Value* trueArmSlot = compiler->FindOperandHomeInBlock(trueValue, trueBr);
        llvm::Value* falseArmSlot = compiler->FindOperandHomeInBlock(falseValue, falseBr);
        // A temporary's part against a named object: a copyable type joins by value (C++), writing neither.
        const bool mixedCopyJoin = compiler->IsTemporaryHome(trueArmSlot) != compiler->IsTemporaryHome(falseArmSlot)
            && nativeRecordArm(trueValue)
            && !compiler->BitCopySharesOwner(trueValue->getType()->getStructName().str());
        if (mixedCopyJoin) trueArmSlot = falseArmSlot = nullptr;
        const bool operatorReceiverJoin = TernaryIsOperatorReceiver(ctx)
            && nativeRecordArm(trueValue) && nativeRecordArm(falseValue)
            && trueValue->getType() == falseValue->getType()
            && (trueArmSlot != nullptr || !trueArmIsRvalue)
            && (falseArmSlot != nullptr || !falseArmIsRvalue)
            && !isExplicitValueCastArm(expressionTrueCtx) && !isExplicitValueCastArm(expressionFalseCtx)
            && !trueShape.isExplicitMove && !falseShape.isExplicitMove
            && (trueArmSlot != nullptr || isAddressableLvalue(trueValue, trueStorage))
            && (falseArmSlot != nullptr || isAddressableLvalue(falseValue, falseStorage))
            && (!trueTempField || trueArmSlot != nullptr) && (!falseTempField || falseArmSlot != nullptr);
        /*
         * A record `?:` with an owned home in one arm, or two named objects: the joined value lives in
         * the SELECTED object, so a receiver or `alias` operand binds it instead of a copy of the value.
         */
        if (auto* valuePhi = llvm::dyn_cast_or_null<llvm::PHINode>(phi);
            valuePhi != nullptr && valuePhi->getType()->isStructTy() && valuePhi->getNumIncomingValues() == 2
            && loweredJoinTemp == nullptr && !mixedCopyJoin)   // a C++-field struct's join is its own object
        {
            auto namedArmSlot = [&](llvm::Value* value, llvm::Value* storage, bool cast, bool moved,
                                    bool tempField) -> llvm::Value* {
                if (cast || moved || tempField || !nativeRecordArm(value)
                    || !isAddressableLvalue(value, storage)) return nullptr;
                return storage;
            };
            llvm::Value* trueSlot = trueArmSlot != nullptr ? trueArmSlot
                : namedArmSlot(trueValue, trueStorage, isExplicitValueCastArm(expressionTrueCtx),
                               trueShape.isExplicitMove, trueTempField);
            llvm::Value* falseSlot = falseArmSlot != nullptr ? falseArmSlot
                : namedArmSlot(falseValue, falseStorage, isExplicitValueCastArm(expressionFalseCtx),
                               falseShape.isExplicitMove, falseTempField);
            if (trueSlot != nullptr && falseSlot != nullptr)
            {
                const auto savedIP = compiler->builder->saveIP();
                compiler->builder->SetInsertPoint(valuePhi->getParent(), std::next(valuePhi->getIterator()));
                auto* slotPhi = compiler->builder->CreatePHI(compiler->builder->getPtrTy(), 2, "ternary.slot");
                slotPhi->addIncoming(trueSlot, trueEnd);
                slotPhi->addIncoming(falseSlot, falseEnd);
                compiler->builder->restoreIP(savedIP);
                compiler->NoteArmOwnedSlot(valuePhi, slotPhi);
            }
        }
        if (operatorReceiverJoin)
        {
            if (trueArmSlot != nullptr) trueStorage = trueArmSlot;
            if (falseArmSlot != nullptr) falseStorage = falseArmSlot;
        }
        const bool collapseStorageJoin = collapseLvalueArms || collapseSinkJoin || addressLvalueJoin
            || memberReceiverJoin || compoundScalarOperandJoin || assignTargetJoin || operatorReceiverJoin;
        // A scalar arm rewritten after its load (`i++`, `i--`) names no lvalue slot; records keep their join.
        const bool scalarSlotRewritten = trueValue != nullptr && falseValue != nullptr
            && (((trueValue->getType()->isIntegerTy() || trueValue->getType()->isFloatingPointTy())
                    && trueSlotRewritten && !trueShape.isExplicitMove)
                || ((falseValue->getType()->isIntegerTy() || falseValue->getType()->isFloatingPointTy())
                    && falseSlotRewritten && !falseShape.isExplicitMove));
        const bool valueLvalueJoin = collapseStorageJoin && trueValue != nullptr && falseValue != nullptr
            && trueValue->getType() == falseValue->getType()
            && !trueValue->getType()->isPointerTy()
            && trueStorage != nullptr && falseStorage != nullptr
            && !scalarSlotRewritten
            && !isBorrowedTernaryArm(trueStorage) && !isBorrowedTernaryArm(falseStorage);
        // C++ `T*&` / `T* const&` args bind the SELECTED pointer slot, as record and scalar joins do.
        // Call arguments only; owning, borrowed, moved or mixed-type arms keep the value join.
        auto pointerSlotArm = [&](llvm::Value* storage) {
            const auto* source = compiler->FindVariableByStorage(storage);
            return source == nullptr || !source->IsOwning;
        };
        const LLVMBackend::TypeAndValue truePointerArmType = trueShape.hasSourceType
            ? trueShape.sourceType.get() : InferTernaryArmType(trueValue);
        const LLVMBackend::TypeAndValue falsePointerArmType = falseShape.hasSourceType
            ? falseShape.sourceType.get() : InferTernaryArmType(falseValue);
        // `&(c ? p : q)` names the selected pointer slot too; owning arms still keep the value join.
        // Array views stay out: `T[]` arithmetic is banned, so a view LHS keeps its refusal.
        const bool viewArms = truePointerArmType.IsArrayView || falsePointerArmType.IsArrayView;
        // Arms differing in pointee const are a value (clang: not assignable), never one slot.
        auto pointerArmConstMask = [](const LLVMBackend::TypedValue& shape, const LLVMBackend::TypeAndValue& type) {
            return shape.cxxPointeeConstMask | type.PointeeConstMask() | (shape.cxxPointeeConst ? 1u : 0u);
        };
        const bool samePointeeConst = pointerArmConstMask(trueShape, truePointerArmType)
            == pointerArmConstMask(falseShape, falsePointerArmType);
        const bool pointerSlotJoin = (inCallArgument_ || addressOperand || (assignmentTarget && !viewArms))
            && trueValue != nullptr && falseValue != nullptr
            && trueValue->getType()->isPointerTy() && falseValue->getType()->isPointerTy()
            && trueStorage != nullptr && falseStorage != nullptr
            && !trueShape.isExplicitMove && !falseShape.isExplicitMove
            && !trueAlias && !falseAlias && !trueTempField && !falseTempField
            && !isBorrowedTernaryArm(trueStorage) && !isBorrowedTernaryArm(falseStorage)
            && pointerSlotArm(trueStorage) && pointerSlotArm(falseStorage)
            && !trueSlotRewritten && !falseSlotRewritten
            && truePointerArmType.TypeName == falsePointerArmType.TypeName
            && truePointerArmType.PointerDepth == falsePointerArmType.PointerDepth
            && samePointeeConst;
        // `c op= (g ? p : q)` with same-type pointer lvalue arms: the C++ `T*&` operand binds the selected
        // slot (clang). Prvalue arms (nullptr, `p + 1`, a cast) and owning arms keep their refusal / join.
        const bool compoundPointerOperandJoin = compoundOperand && trueValue != nullptr && falseValue != nullptr
            && trueValue->getType()->isPointerTy() && falseValue->getType()->isPointerTy()
            && trueStorage != nullptr && falseStorage != nullptr
            && !trueArmIsRvalue && !falseArmIsRvalue
            && !trueShape.isExplicitMove && !falseShape.isExplicitMove
            && !trueAlias && !falseAlias && !trueTempField && !falseTempField
            && !isBorrowedTernaryArm(trueStorage) && !isBorrowedTernaryArm(falseStorage)
            && pointerSlotArm(trueStorage) && pointerSlotArm(falseStorage)
            && !trueSlotRewritten && !falseSlotRewritten
            && truePointerArmType.TypeName == falsePointerArmType.TypeName
            && truePointerArmType.PointerDepth == falsePointerArmType.PointerDepth
            && samePointeeConst;
        // A moved arm of a record (CFlat or C++) zeroes its source here; a consumer reading the
        // storage join (construct, or a conversion operator) restores the selected source first.
        const bool zeroedMoveArms = cxxRecordJoin && !cxxTernaryDecl && loweredJoinTemp == nullptr
            && (trueExplicitMove || falseExplicitMove) && trueBr != nullptr && falseBr != nullptr;
        if (zeroedMoveArms)
        {
            const auto savedIP = compiler->builder->saveIP();
            if (trueExplicitMove && trueStorage != nullptr)
            {
                compiler->builder->SetInsertPoint(trueBr);
                compiler->MarkStorageNotExplicitlyMovedNull(trueStorage);
            }
            if (falseExplicitMove && falseStorage != nullptr)
            {
                compiler->builder->SetInsertPoint(falseBr);
                compiler->MarkStorageNotExplicitlyMovedNull(falseStorage);
            }
            compiler->builder->restoreIP(savedIP);
        }
        // FOLDMIX: the other arm must be the folded object's own C++ type (not a same-width unsigned or a
        // promoted short): a converted arm value over its narrower slot must not join the object.
        auto sameFoldedArmType = [&](llvm::GlobalVariable* folded, const LLVMBackend::TypeAndValue& arm) {
            const LLVMBackend::TypeAndValue* object = compiler->GlobalTypeOf(folded);
            return object != nullptr && !object->Pointer && !arm.Pointer && object->PointerDepth == arm.PointerDepth
                && compiler->ResolveTypeAlias(object->TypeName) == compiler->ResolveTypeAlias(arm.TypeName);
        };
        // FOLDID: two folded C++ const globals of one type are lvalues: the join names the selected object.
        // An arm that is itself such a join (nested `?:`) already carries the joined objects as storage.
        llvm::GlobalVariable* trueFolded = trueStorage == nullptr ? trueShape.cxxFoldedConstObject
            : compiler->CxxFoldedJoinShadow(trueStorage);
        llvm::GlobalVariable* falseFolded = falseStorage == nullptr ? falseShape.cxxFoldedConstObject
            : compiler->CxxFoldedJoinShadow(falseStorage);
        const bool trueAddressable = trueStorage != nullptr || trueFolded != nullptr;
        const bool falseAddressable = falseStorage != nullptr || falseFolded != nullptr;
        if (scalarLvalueJoin && trueAddressable && falseAddressable
            && !trueShape.isExplicitMove && !falseShape.isExplicitMove)
        {
            // FOLDMIX (r2): a folded arm keeps its object only beside an arm of the object's exact type.
            auto otherArmIsFoldedType = [&](llvm::GlobalVariable* folded, llvm::GlobalVariable* otherFolded,
                const LLVMBackend::TypeAndValue& otherArm, llvm::Value* otherValue) {
                return otherFolded != nullptr ? compiler->SameCxxFoldedObjectType(folded, otherFolded)
                    : otherValue->getType() == folded->getValueType() && sameFoldedArmType(folded, otherArm);
            };
            if (trueStorage == nullptr && trueFolded != nullptr
                && trueFolded->getValueType() == trueValue->getType()
                && otherArmIsFoldedType(trueFolded, falseFolded, falsePointerArmType, falseValue))
                trueStorage = compiler->CxxFoldedObjectStorage(trueFolded);
            if (falseStorage == nullptr && falseFolded != nullptr
                && falseFolded->getValueType() == falseValue->getType()
                && otherArmIsFoldedType(falseFolded, trueFolded, truePointerArmType, trueValue))
                falseStorage = compiler->CxxFoldedObjectStorage(falseFolded);
        }
        // FOLDMIX: a folded arm beside an addressable non-folded arm of its type binds its own object too.
        else if (scalarLvalueJoin && !trueShape.isExplicitMove && !falseShape.isExplicitMove
            && (trueStorage == nullptr && trueFolded != nullptr && falseStorage != nullptr && falseFolded == nullptr
                && !falseTempField && isAddressableLvalue(falseValue, falseStorage)
                && !isBorrowedTernaryArm(falseStorage)
                && trueFolded->getValueType() == falseValue->getType() && sameFoldedArmType(trueFolded, falsePointerArmType)))
            trueStorage = compiler->CxxFoldedObjectStorage(trueFolded);
        else if (scalarLvalueJoin && !trueShape.isExplicitMove && !falseShape.isExplicitMove
            && (falseStorage == nullptr && falseFolded != nullptr && trueStorage != nullptr && trueFolded == nullptr
                && !trueTempField && isAddressableLvalue(trueValue, trueStorage)
                && !isBorrowedTernaryArm(trueStorage)
                && falseFolded->getValueType() == trueValue->getType() && sameFoldedArmType(falseFolded, truePointerArmType)))
            falseStorage = compiler->CxxFoldedObjectStorage(falseFolded);
        if (sharedCxxRetTemp != nullptr && trueStorage == sharedCxxRetTemp
            && falseStorage == sharedCxxRetTemp)
            cxxLvalueStorageJoin = sharedCxxRetTemp;
        // T197: an owned closure join is a fresh value, not an lvalue; a storage PHI here made
        // a nested callee load through an untyped pointer (null-callee ICE).
        else if (!closureJoinOwnsArms
            && (cxxRecordJoin || scalarLvalueJoin || valueLvalueJoin || pointerSlotJoin
                || compoundPointerOperandJoin || operatorReceiverJoin)
            && trueStorage != nullptr && falseStorage != nullptr)
        {
            auto* cxxStoragePhi = compiler->builder->CreatePHI(
                compiler->builder->getPtrTy(), 2, "cxx_lvalue_storage_join");
            cxxStoragePhi->addIncoming(trueStorage, trueEnd);
            cxxStoragePhi->addIncoming(falseStorage, falseEnd);
            cxxLvalueStorageJoin = cxxStoragePhi;
            if (zeroedMoveArms) compiler->MarkZeroedMoveStorageJoin(cxxStoragePhi);
            if (operatorReceiverJoin) MarkOperatorReceiverJoin(cxxStoragePhi);
        }
        if (loweredXvalueAssign && cxxLvalueStorageJoin == nullptr)
        {
            auto* xvalueStorage = compiler->builder->CreatePHI(
                compiler->builder->getPtrTy(), 2, "lowered_xvalue_join");
            xvalueStorage->addIncoming(trueStorage, trueEnd);
            xvalueStorage->addIncoming(falseStorage, falseEnd);
            cxxLvalueStorageJoin = xvalueStorage;
        }
        if (cxxRecordJoin && HasDefaultOnlyTernaryArm(ctx)
            && llvm::isa_and_nonnull<llvm::PHINode>(cxxLvalueStorageJoin))
            compiler->RegisterCxxDefaultTernaryStorageJoin(cxxLvalueStorageJoin);
        const bool collapsedLvalueJoin = collapseStorageJoin && cxxLvalueStorageJoin != nullptr;
        // The shared temporary holds the selected arm: the join is its loaded value. Like a lowered
        // call result it is a produced value the consumer owns, not a registered temporary.
        // The load is emitted after every PHI of the join.
        llvm::Value* loweredJoined = nullptr;
        if (loweredJoinTemp != nullptr)
        {
            cxxLvalueStorageJoin = nullptr;
            loweredJoined = compiler->builder->CreateLoad(loweredJoinTemp->getAllocatedType(),
                loweredJoinTemp);
            if (auto* joinLoad = llvm::dyn_cast<llvm::LoadInst>(loweredJoined))
                joinLoad->setMetadata("cflat.lowered.join",
                    llvm::MDNode::get(compiler->builder->getContext(), {}));
            // Produced like a lowered call result: a parenthesized read registers its spill.
            compiler->nullConditionalTempResults_.push_back(loweredJoined);
            sharedLoweredRetTemp = loweredJoinTemp;
            // A by-value argument join is owned by the statement until the call adopts it, so a
            // throwing later sibling unwinds it; the adopting call disarms it (no double destroy).
            if (inCallArgument_ && (IsDirectCallArgument(ctx) || IsCallArgumentThroughParens(ctx)))
                compiler->RegisterOwnedStructTemp(loweredJoinTemp, loweredJoinName);
        }
        auto isOwnedCxxTempArm = [&](llvm::Value* value, llvm::Value* storage) {
            if (value == nullptr || storage == nullptr || !value->getType()->isStructTy())
                return false;
            auto* structType = llvm::cast<llvm::StructType>(value->getType());
            if (!structType->hasName()
                || !compiler->IsForeignNontrivialCxxClass(structType->getName().str()))
                return false;
            LLVMBackend::NamedVariable arm;
            arm.Primary = value;
            arm.Storage = storage;
            arm.TypeAndValue.TypeName = structType->getName().str();
            return compiler->IsOwnedTempValue(arm);
        };
        const bool bothOwnedCxxTempArms = isOwnedCxxTempArm(trueValue, trueStorage)
            && isOwnedCxxTempArm(falseValue, falseStorage);
        if (compiler->currentFunctionReturnTV.IsAlias || trueAlias || falseAlias)
        {
            auto* storagePhi = compiler->builder->CreatePHI(
                compiler->builder->getPtrTy(), 2, "alias_storage_join");
            storagePhi->addIncoming(trueStorage != nullptr
                    ? trueStorage : static_cast<llvm::Value*>(trueAliasTemp), trueEnd);
            storagePhi->addIncoming(falseStorage != nullptr
                    ? falseStorage : static_cast<llvm::Value*>(falseAliasTemp), falseEnd);
            storageJoin = storagePhi;
            // Alias arms name the same two slots, and `result.storage` is this join.
            if (operatorReceiverJoin) MarkOperatorReceiverJoin(storagePhi);
        }

        if (rawArrayJoin)
        {
            auto* countPhi = compiler->builder->CreatePHI(
                compiler->builder->getInt64Ty(), 2, "raw_array_count_join");
            countPhi->addIncoming(rawJoinData->TrueCount.Count, trueEnd);
            countPhi->addIncoming(rawJoinData->FalseCount.Count, falseEnd);
            auto allocAlignOf = [&](llvm::Value* value) {
                if (const auto* raw = compiler->FindRawArrayResult(value))
                    return raw->AllocAlign;
                if (const auto* scalar = compiler->FindOwnedNewTemp(value))
                    return scalar->AllocAlign;
                return uint64_t{0};
            };
            auto isNull = [](llvm::Value* value) {
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
                return constant != nullptr && constant->isNullValue();
            };
            uint64_t trueAlign = allocAlignOf(trueValue);
            uint64_t falseAlign = allocAlignOf(falseValue);
            if (rawJoinData->IsView ? (rawJoinData->ViewAlwaysOwns && !isNull(trueValue)
                    && !isNull(falseValue) && trueAlign != falseAlign)
                : (!isNull(trueValue) && !isNull(falseValue) && trueAlign != falseAlign))
                LogErrorContext(ctx, "cannot join owning pointer allocations with different "
                    "alignment; use the same 'alignas' on every allocating arm");
            uint64_t commonAlign = rawJoinData->IsView
                ? (rawJoinData->TrueViewMayOwn ? trueAlign : falseAlign)
                : (isNull(trueValue) ? falseAlign : trueAlign);
            if (rawJoinData->IsView)
            {
                if (rawJoinData->ViewMayOwn)
                {
                    auto* ownsPhi = compiler->builder->CreatePHI(
                        compiler->builder->getInt1Ty(), 2, "view_ternary_owns");
                    ownsPhi->addIncoming(rawJoinData->TrueViewOwns, trueEnd);
                    ownsPhi->addIncoming(rawJoinData->FalseViewOwns, falseEnd);
                    compiler->RegisterRawArrayResult(
                        phi, countPhi, commonAlign, rawJoinData->ViewAlwaysOwns, ownsPhi, true,
                        rawJoinData->TrueCount.Known && rawJoinData->FalseCount.Known,
                        rawJoinData->TrueCount.SourceParams);
                }
                else
                    compiler->RegisterRawArrayResult(phi, countPhi, commonAlign, false,
                        nullptr, true, rawJoinData->TrueCount.Known
                            && rawJoinData->FalseCount.Known, rawJoinData->TrueCount.SourceParams);
            }
            else if (rawJoinData->IsFixed)
            {
                compiler->RegisterRawArrayResult(phi, countPhi, 0, false, nullptr, false,
                    rawJoinData->TrueCount.Known && rawJoinData->FalseCount.Known,
                    rawJoinData->TrueCount.SourceParams);
                compiler->MarkRawArrayResultFixedJoin(phi);
            }
            else
                compiler->RegisterRawArrayResult(phi, countPhi, commonAlign);
        }

        // One C++ reference arm joined with a plain pointer is a borrowed pointer, not an alias join.
        const bool cxxRefBorrowJoin = (compiler->IsCxxReferenceAliasArm(trueValue)
                && !compiler->IsAliasValue(falseValue))
            || (compiler->IsCxxReferenceAliasArm(falseValue) && !compiler->IsAliasValue(trueValue));
        if (ownedString)
        {
            compiler->RegisterOwnedStringTemp(phi);
            if (trueTempField || falseTempField) compiler->RegisterTempFieldValue(phi);
            compiler->lastCallReturnsOwned = true;
            LLVMBackend::TypedValue result{ phi, true };
            // Arm copies into owned storage do not carry the source stack borrow through the join.
            if (trueOwnedString && !trueExplicitMove) trueShape.stackCharBufferBorrow = false;
            if (falseOwnedString && !falseExplicitMove) falseShape.stackCharBufferBorrow = false;
            JoinConditionalStackCharBufferBorrow(result, trueShape, falseShape);
            result.isAlias = (trueAlias || falseAlias) && !cxxRefBorrowJoin;
            result.storage = storageJoin != nullptr ? storageJoin : cxxLvalueStorageJoin;
            result.receiverStorage = cxxLvalueStorageJoin;
            result.isCxxPrvalueConditional = mixedCxxRecordCategories;
            // No storage join means at least one arm was a temporary, so the join is one too:
            // say so, or a `T&` parameter would silently bind a copy.
            result.isRvalue = cxxRecordJoin && cxxLvalueStorageJoin == nullptr;
            return result;
        }

        // A ternary is a transparent wrapper: ownership rides out on the joined value.
        // Mixed owning/borrow POINTER joins are handled in PropagateTernaryOwnership.
        // A mixed join owns NOTHING the receiver may free, so the sticky per-expression ownership
        // side-channels must be cleared too: they carry no value identity, so a declaration would
        // otherwise adopt the phi whichever arm ran and double-free the borrow arm's live pointee.
        // A nested lowered join arm is a prvalue the outer join owns: it is not a mixed borrow.
        const bool nestedLoweredJoin = loweredJoinTemp != nullptr
            && (trueJoinSlot != nullptr || falseJoinSlot != nullptr);
        if (!collapsedLvalueJoin && !nestedLoweredJoin
            && compiler->PropagateTernaryOwnership(
                trueValue, falseValue, phi, uniquePointerDestination))
        {
            compiler->ClearOwnedResultChannels();
            RejectMixedOwnershipTernaryJoin(trueValue, falseValue, phi,
                expressionTrueCtx, expressionFalseCtx, ctx);
            RejectMixedOwnershipPointerTernaryJoin(trueValue, falseValue, phi,
                trueStorage, falseStorage, expressionTrueCtx, expressionFalseCtx, ctx,
                inCallArgument_ && IsDirectCallArgument(ctx)
                    ? &deferredPointerJoinDiagnostic : nullptr);
        }
        /*
         * T391: a `default` arm joined by STORAGE into a C++ call argument is an unowned class
         * temporary nothing destroys. Own it on the ledger behind a live flag set in that arm only,
         * so the statement end destroys it exactly when the arm ran (the lvalue arm is untouched).
         */
        if (inCallArgument_ && inCxxCallArgument_ && !cxxCallArgumentJoin && trueDefault != falseDefault
            && cxxRecordJoin && trueValue != nullptr && falseValue != nullptr
            && trueValue->getType() == falseValue->getType() && branchBlock != nullptr)
            if (auto* storagePhi = llvm::dyn_cast_or_null<llvm::PHINode>(cxxLvalueStorageJoin))
            {
                llvm::BasicBlock* defaultEnd = trueDefault ? trueEnd : falseEnd;
                auto* recordType = llvm::cast<llvm::StructType>(trueValue->getType());
                const std::string typeName = recordType->getName().str();
                const int incoming = defaultEnd != nullptr ? storagePhi->getBasicBlockIndex(defaultEnd) : -1;
                auto* temp = incoming < 0 ? nullptr
                    : llvm::dyn_cast<llvm::AllocaInst>(storagePhi->getIncomingValue(incoming));
                LLVMBackend::NamedVariable tempArm;
                tempArm.Storage = temp;
                tempArm.TypeAndValue.TypeName = typeName;
                if (temp != nullptr && (outerExpected.TypeName.empty() || outerExpected.TypeName == typeName)
                    && compiler->IsForeignNontrivialCxxClass(typeName)
                    && temp->getAllocatedType() == recordType
                    && temp->getParent() == &temp->getFunction()->getEntryBlock()
                    && compiler->FindVariableByStorage(temp) == nullptr
                    && !compiler->IsOwnedTempValue(tempArm)
                    && cflat_llvm::GetTerminatorOrNull(branchBlock) != nullptr
                    && cflat_llvm::GetTerminatorOrNull(defaultEnd) != nullptr)
                {
                    auto* liveFlag = compiler->AllocaAtEntry(compiler->builder->getInt1Ty(), nullptr,
                        "ternary.default.live");
                    auto savedIP = compiler->builder->saveIP();
                    compiler->builder->SetInsertPoint(cflat_llvm::GetTerminatorOrNull(branchBlock));
                    compiler->builder->CreateStore(compiler->builder->getInt1(false), liveFlag);
                    compiler->builder->SetInsertPoint(cflat_llvm::GetTerminatorOrNull(defaultEnd));
                    compiler->builder->CreateStore(compiler->builder->getInt1(true), liveFlag);
                    compiler->builder->restoreIP(savedIP);
                    compiler->pendingOwnedStructTemps.push_back({ temp, typeName, branchBlock, liveFlag });
                }
            }
        if (!cxxRefBorrowJoin) compiler->PropagateAliasValue(trueValue, falseValue, phi);
        compiler->PropagateBondedValue(trueValue, falseValue, phi);
        if ((trueAlias || falseAlias) && !cxxRefBorrowJoin) compiler->RegisterAliasValue(phi);
        if (trueTempField || falseTempField) compiler->RegisterTempFieldValue(phi);
        // A `move` arm is explicit by parse shape: flag its read before the join copies it.
        if (ArmIsExplicitMove(expressionTrueCtx))
            compiler->MarkUniqueFieldReadExplicitMove(trueValue, nullptr, nullptr);
        if (ArmIsExplicitMove(expressionFalseCtx))
            compiler->MarkUniqueFieldReadExplicitMove(falseValue, nullptr, nullptr);
        trackGlobalUniquePointerArm(trueValue, trueStorage, trueShape);
        trackGlobalUniquePointerArm(falseValue, falseStorage, falseShape);
        compiler->PropagateUniqueFieldRead(trueValue, falseValue, phi);
        compiler->PropagateFatInterfaceJoin(trueValue, falseValue, phi);
        PropagateTernaryViewElement(ctx, trueValue, trueStorage, falseValue, falseStorage, phi);
        if (phi->getType()->isPointerTy() && pointerJoinDest.Pointer)
            compiler->RegisterValueElementTypeName(phi, pointerJoinDest.TypeName);
        if (inCxxCallArgument_ && phi->getType()->isPointerTy())
        {
            const bool trueNullptr = (trueShape.hasSourceType
                    && trueShape.sourceType.get().IsCxxNullptrT)
                || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(trueValue);
            const bool falseNullptr = (falseShape.hasSourceType
                    && falseShape.sourceType.get().IsCxxNullptrT)
                || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(falseValue);
            auto pointerArm = trueNullptr
                ? InferTernaryArmType(falseShape) : InferTernaryArmType(trueShape);
            if ((trueNullptr || falseNullptr) && pointerArm.Pointer)
                compiler->RegisterValueElementTypeName(phi, pointerArm.TypeName);
        }
        // An owned join is the phi itself (its arms were moved or copied in place); a plain join copies it.
        llvm::Value* resultValue = loweredJoined != nullptr ? loweredJoined
            : closureJoinOwnsArms ? phi : CloneTernaryClosureValue(phi, ctx);
        if (closureJoinOwnsArms) compiler->RegisterOwnedClosureTemp(phi);
        LLVMBackend::TypedValue result{ resultValue, joinUnsigned };
        // A join reading a container-owned element borrows it, whichever arm is the fresh one: the
        // `new` arm does not make the join owning, so the element arm's fact is carried through.
        JoinElementBorrow(compiler, result, trueShape, falseShape);
        JoinConditionalStackCharBufferBorrow(result, trueShape, falseShape);
        JoinConditionalViewFieldBorrow(result, trueShape, falseShape);
        result.isAlias = (trueAlias || falseAlias) && !cxxRefBorrowJoin;
        result.isCxxFunctionReferenceValue = trueShape.isCxxFunctionReferenceValue
            && falseShape.isCxxFunctionReferenceValue;
        result.cxxFunctionReferenceStorageIsCode = result.isCxxFunctionReferenceValue
            && trueShape.cxxFunctionReferenceStorageIsCode
            && falseShape.cxxFunctionReferenceStorageIsCode;
        // A join is an explicit move only when every arm is one: `cond ? move a : b` stays a borrow.
        result.isExplicitMove = trueShape.isExplicitMove && falseShape.isExplicitMove;
        // Lvalue arms of one type, either a bit-field: the join is a bit-field lvalue (clang), not a prvalue.
        // Arms of one DECLARED type and signedness (`short:5` vs `int:4` differ): a widened value would not tell.
        const std::string trueDeclared = CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(trueShape.sourceTypeName));
        const std::string falseDeclared = CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(falseShape.sourceTypeName));
        const bool bitfieldArmsAlike = !trueDeclared.empty() && trueDeclared == falseDeclared
            && trueUnsigned == falseUnsigned;
        result.isBitfieldLvalue = (trueShape.isBitfieldLvalue || falseShape.isBitfieldLvalue)
            && !trueArmIsRvalue && !falseArmIsRvalue && bitfieldArmsAlike;
        // Either arm a data-pointer null cast makes the join one (refused at a function slot).
        result.isDataNullCast = trueShape.isDataNullCast || falseShape.isDataNullCast;
        result.storage = storageJoin != nullptr ? storageJoin : cxxLvalueStorageJoin;
        result.receiverStorage = cxxLvalueStorageJoin;
        result.isCxxPrvalueConditional = mixedCxxRecordCategories;
        // Both arms fresh (call results, sret temps) make the join fresh even when no record join is
        // visible here: C++ immovable operands are refused by place, so a prvalue join must stay one.
        // A lifted function arm is a fresh closure value, so the join is not assignable (T188).
        result.isRvalue = liftedArm || loweredJoined != nullptr || (cxxRecordJoin
            && (cxxLvalueStorageJoin == nullptr || bothOwnedCxxTempArms))
            || (trueShape.isRvalue && falseShape.isRvalue
                && !trueShape.isExplicitMove && !falseShape.isExplicitMove)
            || (compoundOperand && (isExplicitValueCastArm(expressionTrueCtx)
                || isExplicitValueCastArm(expressionFalseCtx)));
        // A scalar join with a prvalue arm, a cast arm or differing arm types is a prvalue ([expr.cond]):
        // only `c ? a : b` over two same-type lvalues names a slot. C++ operator operands keep their verdict above.
        if (!compoundOperand && !assignmentTarget && resultValue != nullptr && !resultValue->getType()->isPointerTy()
            && (resultValue->getType()->isIntegerTy() || resultValue->getType()->isFloatingPointTy())
            && (trueArmIsRvalue || falseArmIsRvalue || scalarArmTypesDiffer
                || isExplicitValueCastArm(expressionTrueCtx) || isExplicitValueCastArm(expressionFalseCtx)))
            result.isRvalue = true;
        // A pointer join with a prvalue arm is a prvalue too ([expr.cond]): `c ? (z ?? new T) : o` (clang).
        if (!compoundOperand && !assignmentTarget && resultValue != nullptr && resultValue->getType()->isPointerTy()
            && (trueArmIsRvalue || falseArmIsRvalue || isExplicitValueCastArm(expressionTrueCtx)
                || isExplicitValueCastArm(expressionFalseCtx))
            && !trueShape.isExplicitMove && !falseShape.isExplicitMove)
            result.isRvalue = true;
        // An int/long (LLP64) or long/i64 (LP64) join feeding C++ is named by its C type, not its width.
        if (!longJoinName.empty() && result.cxxArithIdentity.empty())
        {
            result.cxxArithIdentity = longJoinName;
            result.cxxLongJoin = true;
        }
        // A join of `auto` literal locals (or one and an int literal) stays the C++ int they are.
        const auto narrowIntArm = [&](const LLVMBackend::TypedValue& shape) {
            return shape.value != nullptr && shape.cxxArithIdentity == "int"
                && shape.value->getType()->isIntegerTy() && !shape.value->getType()->isIntegerTy(1)
                && shape.value->getType()->getIntegerBitWidth() < 32;
        };
        const auto intArm = [&](const LLVMBackend::TypedValue& shape, antlr4::ParserRuleContext* arm) {
            return narrowIntArm(shape) || ConditionalArithmeticLiteralIdentity(arm) == "int";
        };
        if (result.cxxArithIdentity.empty() && (narrowIntArm(trueShape) || narrowIntArm(falseShape))
            && intArm(trueShape, expressionTrueCtx) && intArm(falseShape, expressionFalseCtx))
        {
            result.cxxArithIdentity = "int";
            result.cxxLongJoin = true;
        }
        // r3: a `?:` of narrow int arms keeps the wider arm mark (both arms narrow, one runtime).
        result.arithNarrowWidth = LLVMBackend::ArithResultNarrowWidth(trueShape, falseShape);
        JoinTernaryPointerShape(result, trueShape, falseShape,
                                inCallArgument_ || inCxxCallArgument_, true);
        JoinTernaryClassPointee(result, trueShape, falseShape);
        if (!referenceJoinClass.empty() && result.value != nullptr
            && result.value->getType()->isPointerTy())
        {
            result.joinClassPointee = referenceJoinClass;
            result.joinClassPointeeDepth = 1;
        }
        if (compositeCxxPointee.Pointer && result.value != nullptr
            && result.value->getType()->isPointerTy())
        {
            result.joinClassPointee = pointerJoinDest.TypeName;
            result.joinClassPointeeDepth = 1;
        }
        auto moveArmIsConst = [&](const LLVMBackend::TypedValue& shape,
                                  antlr4::tree::ParseTree* arm) {
            if (shape.hasSourceType && CxxTernaryArmConst(shape.sourceType)) return true;
            return MoveOperandConst(TopLevelMoveExpression(arm));
        };
        // Same-class C++ arms: the joined object is const when either arm's object is const.
        if (cxxRecordJoin && trueShape.hasSourceType && falseShape.hasSourceType
            && !trueShape.sourceType.get().Pointer && !falseShape.sourceType.get().Pointer
            && trueShape.sourceType.get().TypeName == falseShape.sourceType.get().TypeName
            && (moveArmIsConst(trueShape, expressionTrueCtx)
                || moveArmIsConst(falseShape, expressionFalseCtx)))
        {
            result.sourceType = LLVMBackend::TypeAndValue{ .TypeName = trueShape.sourceType.get().TypeName };
            result.sourceType.mut().ConstMask = 1u;
            result.sourceTypeName = result.sourceType.get().TypeName;
            result.hasSourceType = true;
        }
        else if (!constPrvalueJoinType.empty())
        {
            result.sourceType = LLVMBackend::TypeAndValue{ .TypeName = constPrvalueJoinType };
            result.sourceType.mut().ConstMask = 1u;
            result.sourceTypeName = result.sourceType.get().TypeName;
            result.hasSourceType = true;
        }
        auto trueType = trueShape.hasSourceType ? trueShape.sourceType.get() : InferTernaryArmType(trueValue);
        auto falseType = falseShape.hasSourceType ? falseShape.sourceType.get() : InferTernaryArmType(falseValue);
        auto recoverFunctionNameType = [&](const LLVMBackend::TypedValue& shape,
                                           llvm::Value* value,
                                           LLVMBackend::TypeAndValue& type) {
            if (shape.hasSourceType && shape.sourceType.get().Pointer
                && !shape.sourceType.get().IsThinFnPtr()) return;
            auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value);
            const auto* symbol = fn == nullptr ? nullptr : compiler->FindSymbolForFunction(fn);
            if (symbol == nullptr) return;
            auto overloadSet = compiler->functionTable.find(symbol->SourceName);
            if (overloadSet == compiler->functionTable.end() || overloadSet->second.size() != 1)
                return;
            type = {};
            type.TypeName = "__c_fn_ptr";
            type.IsFunctionPointer = true;
            if (!symbol->ReturnType.TypeName.empty() || type.Rare.engaged())
                type.Rare.mut().FuncPtrReturnTypeName = symbol->ReturnType.TypeName;
            type.FuncPtrReturnPointer = symbol->ReturnType.Pointer;
            type.FuncPtrVariadic = symbol->Variadic;
            type.FuncPtrReturnPointerDepth = symbol->ReturnType.PointerDepth;
            for (const auto& parameter : symbol->Parameters)
            {
                LLVMBackend::TypeAndValue::FuncPtrParam fp;
                fp.TypeName = parameter.TypeName;
                fp.Pointer = parameter.Pointer;
                fp.IsArrayView = parameter.IsArrayView;
                fp.PointerDepth = parameter.ValuePointerDepth();
                fp.IsMove = parameter.IsMove;
                fp.IsRvalueRef = parameter.IsRvalueRef;
                fp.ConstMask = parameter.FunctionParamConstMask();
                fp.IsCxxRefToPointer = parameter.IsCxxRefToPointer;
                if (fp.IsCxxRefToPointer && parameter.CxxConstRef())
                    fp.ConstMask |= static_cast<int64_t>(LLVMBackend::TypeAndValue::ConstBitAt(fp.PointerDepth));
                fp.IsPointeeConst = (fp.ConstMask & 1) != 0;
                fp.IsAlias = compiler->ParameterIsAliasByPointer(parameter);
                if (symbol->IsCxx) fp.SetCxxReferentFromParameter(parameter);
                type.Rare.mut().FuncPtrParams.push_back(std::move(fp));
            }
        };
        recoverFunctionNameType(trueShape, trueValue, trueType);
        recoverFunctionNameType(falseShape, falseValue, falseType);
        std::string trueSpelling;
        std::string falseSpelling;
        if (compiler->CxxThinFunctionPointerSpelling(trueType, trueSpelling)
            && compiler->CxxThinFunctionPointerSpelling(falseType, falseSpelling)
            && trueSpelling == falseSpelling)
        {
            result.sourceType = std::move(trueType);
            result.sourceTypeName = result.sourceType.get().TypeName;
            result.hasSourceType = true;
        }
        else
        {
            // A nullptr arm takes its thin function-pointer partner's type (C++ composite pointer type).
            auto nullArm = [](const LLVMBackend::TypedValue& shape, llvm::Value* value) {
                return llvm::isa_and_nonnull<llvm::ConstantPointerNull>(value)
                    || (shape.hasSourceType && shape.sourceType.get().IsCxxNullptrT);
            };
            const bool trueNull = nullArm(trueShape, trueValue);
            const bool falseNull = nullArm(falseShape, falseValue);
            std::string spelling;
            if (trueNull != falseNull
                && compiler->CxxThinFunctionPointerSpelling(trueNull ? falseType : trueType, spelling))
            {
                result.sourceType = trueNull ? std::move(falseType) : std::move(trueType);
                result.sourceTypeName = result.sourceType.get().TypeName;
                result.hasSourceType = true;
            }
        }
        CarryCommonFunctionSignature(compiler, result, trueShape, falseShape);
        if (resultValue != nullptr
            && (resultValue->getType()->isIntegerTy()
                || resultValue->getType()->isFloatingPointTy()))
        {
            auto sourceType = [&](const LLVMBackend::TypedValue& shape, llvm::Value* value,
                                  antlr4::ParserRuleContext* arm) {
                if (inCxxCallArgument_)
                {
                    const std::string literal = ConditionalArithmeticLiteralIdentity(arm);
                    if (!literal.empty())
                    {
                        LLVMBackend::TypeAndValue type;
                        type.TypeName = literal;
                        return type;
                    }
                    // C++ arithmetic identity can differ from the CFlat operand type of a literal.
                    if (!shape.cxxArithIdentity.empty())
                    {
                        LLVMBackend::TypeAndValue type;
                        type.TypeName = shape.cxxArithIdentity;
                        return type;
                    }
                }
                if (shape.hasSourceType && !shape.sourceType.get().TypeName.empty()) return shape.sourceType.get();
                if (!shape.sourceTypeName.empty())
                {
                    LLVMBackend::TypeAndValue type;
                    type.TypeName = shape.sourceTypeName;
                    return type;
                }
                return InferTernaryArmType(value);
            };
            auto left = sourceType(trueShape, trueValue, expressionTrueCtx);
            auto right = sourceType(falseShape, falseValue, expressionFalseCtx);
            if (!inCxxCallArgument_)
            {
                ApplyNativeIntegerArmType(compiler, left, trueShape, trueValue, expressionTrueCtx,
                                          falseShape, expressionFalseCtx);
                ApplyNativeIntegerArmType(compiler, right, falseShape, falseValue, expressionFalseCtx,
                                          trueShape, expressionTrueCtx);
            }
            LLVMBackend::TypeAndValue common = ConditionalArmCommonType(left, right);
            // `(c ? a : b) = v` / `&(c ? a : b)` name the selected slot: its own type, never the promoted one,
            // or the store writes past an i8 / char slot.
            if ((assignmentTarget || addressOperand) && !common.TypeName.empty()
                && compiler->GetType(common) != resultValue->getType())
            {
                if (compiler->GetType(left) == resultValue->getType()) common = left;
                else common.TypeName.clear();
            }
            if (!common.TypeName.empty())
            {
                llvm::Type* commonLlvmType = compiler->GetType(common);
                if (commonLlvmType != nullptr && commonLlvmType != resultValue->getType())
                {
                    auto* oldPhi = llvm::dyn_cast<llvm::PHINode>(resultValue);
                    const int trueIndex = oldPhi != nullptr ? oldPhi->getBasicBlockIndex(trueEnd) : -1;
                    const int falseIndex = oldPhi != nullptr ? oldPhi->getBasicBlockIndex(falseEnd) : -1;
                    const bool canCastIntegerArms = commonLlvmType->isIntegerTy()
                        && resultValue->getType()->isIntegerTy()
                        && trueValue != nullptr && trueValue->getType()->isIntegerTy()
                        && falseValue != nullptr && falseValue->getType()->isIntegerTy()
                        && trueIndex >= 0 && falseIndex >= 0
                        && oldPhi->getIncomingValue(trueIndex) == trueValue
                        && oldPhi->getIncomingValue(falseIndex) == falseValue
                        && trueEnd != nullptr && trueEnd->getTerminator() != nullptr
                        && falseEnd != nullptr && falseEnd->getTerminator() != nullptr;
                    if (canCastIntegerArms)
                    {
                        auto castArm = [&](llvm::Value* value, llvm::BasicBlock* end,
                                           const LLVMBackend::TypeAndValue& source) {
                            auto savedIP = compiler->builder->saveIP();
                            compiler->builder->SetInsertPoint(end->getTerminator());
                            auto* converted = compiler->CreateCast(value, commonLlvmType,
                                source.IsUnsignedInteger() == -1,
                                common.IsUnsignedInteger() != -1);
                            compiler->builder->restoreIP(savedIP);
                            return converted;
                        };
                        auto* trueConverted = castArm(trueValue, trueEnd, left);
                        auto* falseConverted = castArm(falseValue, falseEnd, right);
                        auto* nativePhi = llvm::PHINode::Create(commonLlvmType, 2,
                            "ternary.native.join", oldPhi);
                        nativePhi->addIncoming(trueConverted, trueEnd);
                        nativePhi->addIncoming(falseConverted, falseEnd);
                        resultValue = nativePhi;
                    }
                    else
                        resultValue = compiler->CreateCast(resultValue, commonLlvmType, !result.isUnsigned);
                    // A converted join passed to a call or operator is a new value ([expr.cond] prvalue):
                    // the arms' slots hold another type.
                    if (inCallArgument_ || inCxxCallArgument_ || compoundOperand)
                    {
                        result.storage = nullptr;
                        result.receiverStorage = nullptr;
                        result.isRvalue = true;
                    }
                }
                result.value = resultValue;
                result.isUnsigned = common.IsUnsignedInteger() != -1;
                result.sourceType = common;
                result.sourceTypeName = common.TypeName;
                result.hasSourceType = true;
            }
        }
        auto collectConditionalMoveSources = [&](const LLVMBackend::TypedValue& shape,
                                                 llvm::Value* value, llvm::Value* storage,
                                                 llvm::BasicBlock* armBlock,
                                                 antlr4::ParserRuleContext* armCtx) {
            auto markThisSources = [&](size_t first) {
                if (!shape.sourceRootIsBorrowedThisField || shape.isExplicitMove) return;
                // Only an owning arm (unique / owning value) is a this-field consume (T447).
                const auto& armType = shape.sourceType.get();
                if (!shape.hasSourceType || !(armType.IsUnique || compiler->IsCoreUniqueType(armType.TypeName)
                        || (!armType.Pointer && compiler->IsOwningValueType(armType.TypeName))))
                    return;
                for (size_t i = first; i < result.conditionalMoveSources.size(); ++i)
                {
                    result.conditionalMoveSources[i].RootIsBorrowedThisField = true;
                    result.conditionalMoveSources[i].ThisFieldPath = shape.sourceThisFieldPath;
                }
            };
            if (storage == nullptr) storage = shape.receiverStorage;
            if (!shape.conditionalMoveSources.empty())
            {
                auto& sources = result.conditionalMoveSources.mut();
                sources.insert(sources.end(),
                    shape.conditionalMoveSources.begin(), shape.conditionalMoveSources.end());
                return;
            }
            std::string sourceName = shape.sourceCallerName.get();
            if (sourceName.empty() && storage != nullptr)
                sourceName = compiler->FindVariableNameByStorage(storage);
            if (sourceName.empty() || storage == nullptr || value == nullptr)
                return;
            std::string typeName = shape.sourceTypeName.get();
            if (typeName.empty())
                if (auto* st = llvm::dyn_cast<llvm::StructType>(value->getType());
                    st != nullptr && st->hasName()) typeName = st->getName().str();
            if (CollectRangeElementArm(shape, value, storage, armBlock, result.conditionalMoveSources.mut()))
                return;
            size_t firstThisSource = result.conditionalMoveSources.size();
            if (CollectBorrowedPointerArm(shape, value, storage, armBlock,
                    result.conditionalMoveSources.mut()))
            {
                markThisSources(firstThisSource);
                return;
            }
            firstThisSource = result.conditionalMoveSources.size();
            if (CollectOwningLocalPointerArm(shape, value, storage, armBlock, armCtx,
                    result.conditionalMoveSources.mut()))
            {
                markThisSources(firstThisSource);
                return;
            }
            if (inCallArgument_ && value->getType()->isPointerTy()
                && (!shape.sourceMovePathKey.empty()
                    || (!shape.sourceFieldName.empty() && !shape.sourceIsElementAccess)))
            {
                auto* fieldAddr = llvm::dyn_cast<llvm::GetElementPtrInst>(storage);
                if (fieldAddr != nullptr && compiler->IsOwningFieldAddress(fieldAddr))
                {
                    result.conditionalMoveSources.push_back({ storage, value->getType(), armBlock,
                        sourceName, shape.sourceFieldName, false });
                    result.conditionalMoveSources.back().MovePathKey = shape.sourceMovePathKey;
                    result.conditionalMoveSources.back().MovePathHasDynamicIndex =
                        shape.sourceMovePathHasDynamicIndex;
                    result.conditionalMoveSources.back().PointeeMove = shape.sourceIsPointeeMove;
                    result.conditionalMoveSources.back().MoveParamSinkArgument = true;
                    result.conditionalMoveSources.back().IsExplicitMove = shape.isExplicitMove;
                    markThisSources(result.conditionalMoveSources.size() - 1);
                    return;
                }
            }
            const bool coreUniqueSource = compiler->IsCoreUniqueType(typeName);
            if (typeName.empty() || (!compiler->IsOwningValueType(typeName)
                    && !coreUniqueSource && !shape.isExplicitMove)
                || (!coreUniqueSource && compiler->IsCopyableType(typeName)
                    && !shape.isExplicitMove)) return;
            result.conditionalMoveSources.push_back({ storage, value->getType(), armBlock,
                sourceName, shape.sourceFieldName, shape.sourceIsElementAccess });
            result.conditionalMoveSources.back().MovePathKey = shape.sourceMovePathKey;
            result.conditionalMoveSources.back().MovePathHasDynamicIndex =
                shape.sourceMovePathHasDynamicIndex;
            result.conditionalMoveSources.back().PointeeMove = shape.sourceIsPointeeMove;
            result.conditionalMoveSources.back().MoveParamSinkArgument = inCallArgument_;
            result.conditionalMoveSources.back().IsExplicitMove = shape.isExplicitMove;
            markThisSources(result.conditionalMoveSources.size() - 1);
        };
        collectConditionalMoveSources(trueShape, trueValue, trueStorage, trueEnd,
                                      expressionTrueCtx);
        collectConditionalMoveSources(falseShape, falseValue, falseStorage, falseEnd,
                                      expressionFalseCtx);
        if (deferredConditionalCallMoveSlot_ != nullptr)
            for (auto& source : result.conditionalMoveSources)
                if (source.MoveParamSinkArgument && !source.BorrowedPointer)
                    source.DeferredSourceSlot = deferredConditionalCallMoveSlot_;
        if (!deferredPointerJoinDiagnostic.empty())
        {
            auto borrowed = std::find_if(result.conditionalMoveSources.begin(),
                result.conditionalMoveSources.end(), [](const auto& source) {
                    return source.BorrowedPointer;
                });
            if (borrowed != result.conditionalMoveSources.end())
                borrowed->DeferredDiagnostic = deferredPointerJoinDiagnostic;
            else
            {
                result.conditionalMoveSources.push_back({});
                result.conditionalMoveSources.back().MoveParamSinkArgument = true;
                result.conditionalMoveSources.back().BorrowedPointer = true;
                result.conditionalMoveSources.back().DeferredDiagnostic =
                    deferredPointerJoinDiagnostic;
            }
        }
        if (sharedCxxRetTemp != nullptr && cxxLvalueStorageJoin == sharedCxxRetTemp)
        {
            compiler->lastCxxRetTemp_ = sharedCxxRetTemp;
            compiler->lastCxxRetValue_ = resultValue;
        }
        if (sharedLoweredRetTemp != nullptr && resultValue != nullptr && result.storage == nullptr)
        {
            compiler->lastLoweredRetTemp_ = sharedLoweredRetTemp;
            compiler->lastLoweredRetValue_ = resultValue;
            compiler->nullConditionalTempResults_.push_back(resultValue);
        }
        compiler->lastCallIsBonded = trueBonded || falseBonded;
        compiler->lastCallBondedSources = std::move(ternaryBondedSources);
        consumeNewCxxTernaryElision(result);
        return result;
    }

LLVM_ATTRIBUTE_NOINLINE static bool LowerCxxReferenceJoinArmToPointer(
        LLVMBackend* compiler, llvm::Value*& value, llvm::Value*& storage,
        LLVMBackend::TypedValue& shape, const LLVMBackend::TypeAndValue& destination,
        const char* destinationDescription) {
        if (compiler == nullptr || value == nullptr || storage == nullptr || !destination.Pointer
            || destination.PointerDepth > 1 || destination.ElemPointer || destination.IsArrayView
            || !compiler->IsCxxRecord(destination.TypeName))
            return false;
        auto* record = llvm::dyn_cast<llvm::StructType>(value->getType());
        if (record == nullptr || !record->hasName()
            || !compiler->IsCxxRecord(record->getName().str()))
            return false;

        LLVMBackend::NamedVariable source;
        source.TypeAndValue = shape.sourceType;
        source.Primary = value;
        source.BaseType = value->getType();
        source.Storage = storage;
        auto* address = compiler->CxxReferenceResultAsPointer(destination, source,
                                                               destinationDescription);
        if (address == nullptr) return false;
        const bool sourcePointeeConst = shape.sourceType.get().CxxConstRef();
        value = address;
        storage = nullptr;
        shape.value = value;
        shape.storage = nullptr;
        shape.receiverStorage = nullptr;
        shape.sourceType = destination;
        shape.hasSourceType = true;
        shape.sourceTypeName = destination.TypeName;
        shape.pointerDepth = destination.PointerDepth;
        shape.elemPointer = destination.ElemPointer;
        shape.isAlias = false;
        shape.isRvalue = true;
        shape.cxxRefValueType = nullptr;
        shape.cxxPointeeConst = sourcePointeeConst;
        return true;
}

/*
 * TERNARY2 / TERNARY3: `join` (nested joins included) is a class prvalue by its leaves' categories,
 * typed unevaluated: every leaf is a by-value class prvalue (a call returning by value) or an lvalue
 * of the same class (a reference result, a place), and at least one is a prvalue - clang copies an
 * lvalue leaf into the prvalue. All-lvalue (an lvalue join), unknown or mixed-class leaves answer false.
 */
bool MainListener::CallLeafJoinIsPrvalue(CFlatParser::ConditionalExpressionContext* join)
{
        std::string joinClass;
        bool sawPrvalue = false;
        return JoinLeavesArePrvalueOrLvalue(join, joinClass, sawPrvalue) && sawPrvalue;
}

bool MainListener::JoinLeavesArePrvalueOrLvalue(CFlatParser::ConditionalExpressionContext* join,
    std::string& joinClass, bool& sawPrvalue, int* leafKinds)
{
        if (join == nullptr || join->expression() == nullptr || join->conditionalExpression() == nullptr)
            return false;
        for (antlr4::tree::ParseTree* arm : { static_cast<antlr4::tree::ParseTree*>(join->expression()),
                 static_cast<antlr4::tree::ParseTree*>(join->conditionalExpression()) })
        {
            if (auto* nested = ArmTernaryThroughParens(arm))
            {
                if (!JoinLeavesArePrvalueOrLvalue(nested, joinClass, sawPrvalue, leafKinds))
                    return false;
                continue;
            }
            UnevaluatedOperandType operand;
            if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(arm);
                expression != nullptr && expression->assignmentExpression() != nullptr)
                operand = EvaluateOperandTypeOnly([&]() {
                    return ParseAssignmentExpressionNamed(expression->assignmentExpression());
                });
            else if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(arm))
                operand = EvaluateOperandTypeOnly([&]() {
                    auto value = ParseConditionalExpression(conditional, ResultUse::Value);
                    LLVMBackend::NamedVariable named;
                    named.Primary = value.value;
                    named.Storage = value.storage;
                    named.TypeAndValue = value.hasSourceType ? value.sourceType.get()
                        : InferTernaryArmType(value.value);
                    named.IsRvalue = value.isRvalue;
                    return named;
                });
            else
                return false;
            // TERNARY4: a `T&&` result (`rrefH()`) is an xvalue leaf the join moves from; a `const T&&`
            // referent cannot be moved from, so that leaf stays unclassified (master behaviour).
            const bool rvalueReferenceShape = operand.HasValue && operand.Type.IsRvalueRef && operand.Type.Pointer
                && (operand.Type.PointerDepth == 1 || operand.Type.IsCxxRef())
                && operand.Type.CxxReferentLevel() == 0 && !operand.Type.ElemPointer && !operand.Type.IsAlias;
            const bool constReferent = ((operand.Type.ConstMask >> operand.Type.CxxReferentLevel()) & 1u) != 0;
            const bool rvalueReference = rvalueReferenceShape && !constReferent;
            if (leafKinds != nullptr)
                *leafKinds |= rvalueReference ? kJoinLeafRvalueRef
                    : rvalueReferenceShape ? kJoinLeafConstRvalueRef : kJoinLeafOther;
            if (!operand.HasValue || ((operand.Type.Pointer || operand.Type.IsRvalueRef
                || operand.Type.PointerDepth != 0) && !rvalueReference))
                return false;
            const bool reference = operand.Type.IsAlias || operand.Type.IsCxxRef() || rvalueReference;
            if (reference && (operand.Type.CxxReferentLevel() != 0 || operand.Type.ElemPointer))
                return false;
            const std::string leafClass = Compiler()->ResolveTypeAlias(operand.Type.TypeName);
            if (leafClass.empty() || (!joinClass.empty() && leafClass != joinClass))
                return false;
            joinClass = leafClass;
            sawPrvalue = sawPrvalue || (operand.IsRvalue && !reference);
        }
        return true;
}

/*
 * TERNARY4: `node` is `(join).m...` (through parentheses) and the owned-temp member move does not apply:
 * every leaf of `join` is a non-const `T&&` (clang's join is an xvalue naming the referent, no temp),
 * or a leaf is a `const T&&` (clang's composite is const, its member is copied). The master path stays.
 */
bool MainListener::MemberOfRvalueReferenceJoin(antlr4::tree::ParseTree* node)
{
        while (auto* ctx = TreeAs<antlr4::ParserRuleContext>(node))
        {
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(ctx);
                postfix != nullptr && postfix->children.size() != 1)
            {
                // Only a `.m` chain of any length (`(join).h.a`): no call, index, `->`, `?.` or generic suffix.
                const size_t suffixes = postfix->children.size() - 1;
                if (postfix->primaryExpression() == nullptr || suffixes % 2 != 0
                    || postfix->memberNameToken().size() != suffixes / 2)
                    return false;
                for (size_t i = 1; i < postfix->children.size(); i += 2)
                {
                    auto* op = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
                    if (op == nullptr || op->getSymbol()->getType() != CFlatParser::Dot
                        || RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i + 1]) == nullptr)
                        return false;
                }
                auto* join = ArmTernaryThroughParens(postfix->primaryExpression());
                if (join == nullptr) return false;
                std::string joinClass;
                bool sawPrvalue = false;
                int leafKinds = 0;
                const bool classified = JoinLeavesArePrvalueOrLvalue(join, joinClass, sawPrvalue, &leafKinds);
                return (leafKinds & kJoinLeafConstRvalueRef) != 0
                    || (classified && leafKinds == kJoinLeafRvalueRef);
            }
            auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(ctx);
            if (primary != nullptr && primary->expression() != nullptr && primary->children.size() == 3)
            {
                node = primary->expression();
                continue;
            }
            if (ctx->children.size() != 1) return false;
            node = ctx->children[0];
        }
        return false;
}

// HOLDJOIN: a `?:` leaf typed without a target (a bare move, a name or call chain): only these are
// parsed before the consumer's target is known; `default`, literals and lambdas are not.
bool MainListener::HolderJoinLeafTyped(antlr4::tree::ParseTree* node)
{
    if (auto* nested = ArmTernaryThroughParens(node))
        return nested->expression() != nullptr && nested->conditionalExpression() != nullptr
            && HolderJoinLeafTyped(nested->expression()) && HolderJoinLeafTyped(nested->conditionalExpression());
    if (TopLevelMoveExpression(node) != nullptr) return true;
    auto* rule = TreeAs<antlr4::RuleContext>(node);
    auto* postfix = rule != nullptr ? tryGetPostfixExpression(rule) : nullptr;
    auto* primary = postfix != nullptr ? postfix->primaryExpression() : nullptr;
    if (primary == nullptr) return false;
    if (primary->genericIdentifier() != nullptr) return true;
    return primary->expression() != nullptr && primary->children.size() == 3
        && postfix->children.size() == 1 && HolderJoinLeafTyped(primary->expression());
}

// The C++ class of a mixed-class `?:` (nested joins included) typed from its leaves unevaluated,
// when every level joins to that one class prvalue; empty otherwise (same class, pointer, ill).
// With sameClassCategory: the class of a join whose leaves are all that one class, any category.
std::string MainListener::UnevaluatedMixedCxxJoinClass(CFlatParser::ConditionalExpressionContext* ctx,
        LLVMBackend::CxxArmCategory* sameClassCategory)
{
        auto* compiler = Compiler(ctx);
        using Category = LLVMBackend::CxxArmCategory;
        struct Arm { LLVMBackend::TypeAndValue type; Category category = Category::Prvalue; };
        bool mixed = false;
        // Every nested join must build the claimed class: an inner `A : A` join stays legacy.
        std::vector<std::string> levelResults;
        std::function<std::optional<Arm>(antlr4::tree::ParseTree*)> armOf;
        auto joinOf = [&](CFlatParser::ConditionalExpressionContext* join)
            -> std::optional<Arm> {
            if (join->expression() == nullptr || join->conditionalExpression() == nullptr)
                return std::nullopt;
            auto trueArm = armOf(join->expression());
            if (!trueArm) return std::nullopt;
            auto falseArm = armOf(join->conditionalExpression());
            if (!falseArm) return std::nullopt;
            if (trueArm->type.TypeName != falseArm->type.TypeName) mixed = true;
            const auto verdict = compiler->ClassifyCxxTernary(trueArm->type,
                trueArm->category, falseArm->type, falseArm->category);
            using Kind = LLVMBackend::CxxTernaryVerdict::Kind;
            if (verdict.kind == Kind::Ill || verdict.kind == Kind::Ambiguous)
                return std::nullopt;
            Arm result = verdict.resultIsTrue ? *trueArm : *falseArm;
            result.category = verdict.kind == Kind::LvalueRef ? Category::Lvalue
                : verdict.kind == Kind::XvalueRef ? Category::Xvalue : Category::Prvalue;
            levelResults.push_back(result.type.TypeName);
            return result;
        };
        armOf = [&](antlr4::tree::ParseTree* node) -> std::optional<Arm> {
            if (auto* nested = ArmTernaryThroughParens(node)) return joinOf(nested);
            UnevaluatedOperandType operand;
            if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(node);
                expression != nullptr && expression->assignmentExpression() != nullptr)
                operand = EvaluateOperandTypeOnly([&]() {
                    return ParseAssignmentExpressionNamed(expression->assignmentExpression());
                });
            else if (auto* conditional =
                         RuleAs<CFlatParser::ConditionalExpressionContext>(node))
                operand = EvaluateOperandTypeOnly([&]() {
                    auto value = ParseConditionalExpression(conditional, ResultUse::Value);
                    LLVMBackend::NamedVariable named;
                    named.Primary = value.value;
                    named.Storage = value.storage;
                    named.TypeAndValue = value.hasSourceType ? value.sourceType.get()
                        : InferTernaryArmType(value.value);
                    named.IsRvalue = value.isRvalue;
                    named.IsExplicitMove = value.isExplicitMove;
                    return named;
                });
            else
                return std::nullopt;
            Arm arm{ operand.Type };
            arm.type.TypeName = compiler->ResolveTypeAlias(arm.type.TypeName);
            if (!operand.HasValue || arm.type.Pointer || arm.type.PointerDepth != 0
                || !compiler->IsCxxRecord(arm.type.TypeName))
                return std::nullopt;
            arm.category = TopLevelMoveExpression(node) != nullptr
                    || (operand.IsRvalue && arm.type.IsRvalueRef) ? Category::Xvalue
                : operand.IsRvalue ? Category::Prvalue : Category::Lvalue;
            return arm;
        };
        const auto joined = joinOf(ctx);
        if (sameClassCategory != nullptr)
        {
            if (!joined || mixed || !compiler->IsCxxRecord(joined->type.TypeName))
                return std::string();
            *sameClassCategory = joined->category;
            return joined->type.TypeName;
        }
        if (!joined || !mixed || joined->category != Category::Prvalue
            || !compiler->IsForeignNontrivialCxxClass(joined->type.TypeName))
            return std::string();
        for (const auto& level : levelResults)
            if (level != joined->type.TypeName) return std::string();
        return joined->type.TypeName;
}

// False only when the source text of `ctx` cannot hold an unsuffixed floating literal: one needs
// a '.', or an exponent 'e'/'p' after a (hex) digit (ParseNumberConstant's looksFloat).
static bool MayHoldFloatingLiteral(antlr4::ParserRuleContext* ctx)
{
    if (ctx == nullptr || ctx->start == nullptr || ctx->stop == nullptr) return true;
    auto* source = dynamic_cast<SourceInputStream*>(ctx->start->getInputStream());
    if (source == nullptr || source != ctx->stop->getInputStream()) return true;
    const size_t first = ctx->start->getStartIndex();
    const size_t last = ctx->stop->getStopIndex();
    if (last < first || last == static_cast<size_t>(-1)) return true;
    return source->WithCharacters([&](auto text) {
        const size_t end = std::min(last + 1, text.size());
        for (size_t i = std::min(first, end); i < end; ++i)
        {
            const char32_t c = text[i];
            if (c == '.') return true;
            if ((c == 'e' || c == 'E' || c == 'p' || c == 'P') && i > first)
            {
                const char32_t p = text[i - 1];
                if ((p >= '0' && p <= '9') || (p >= 'a' && p <= 'f') || (p >= 'A' && p <= 'F')) return true;
            }
        }
        return false;
    });
}

LLVMBackend::TypedValue MainListener::ParseConditionalExpression(
        CFlatParser::ConditionalExpressionContext* ctx, ResultUse use) {
        auto* compiler = Compiler(ctx);
        auto narrowFoldedResult = [&](LLVMBackend::TypedValue result) {
            if (result.value != nullptr)
                if (auto* constant = llvm::dyn_cast<llvm::ConstantFP>(result.value);
                    constant != nullptr && constant->getType()->isDoubleTy())
                {
                    const double value = constant->getValueAPF().convertToDouble();
                    const float narrowed = static_cast<float>(value);
                    if (std::isfinite(value) && static_cast<double>(narrowed) == value)
                    {
                        result.value = llvm::ConstantFP::get(compiler->builder->getFloatTy(), narrowed);
                        result.sourceType.mut().TypeName = "float";
                        result.sourceTypeName = "float";
                        result.hasSourceType = true;
                    }
                }
            return result;
        };
        if (floatLiteralContextSuppressed_.count(ctx) != 0)
        {
            auto result = ParseConditionalExpressionCore(ctx, use);
            return floatLiteralContextFoldRoots_.count(ctx) != 0
                ? narrowFoldedResult(std::move(result)) : result;
        }
        // The analysis below marks unsuffixed floating literals only; without one it changes nothing.
        if (!MayHoldFloatingLiteral(ctx)) return ParseConditionalExpressionCore(ctx, use);

        auto parseLiteral = [&](const std::string& raw, bool& unsuffixedFloat) {
            const bool savedBits = lastNumberLiteralIsBitPattern;
            const uint64_t savedValue = lastNumberLiteralBits;
            const unsigned savedWidth = lastNumberLiteralWidth;
            auto value = ParseNumberConstant(raw, false, &unsuffixedFloat);
            lastNumberLiteralIsBitPattern = savedBits;
            lastNumberLiteralBits = savedValue;
            lastNumberLiteralWidth = savedWidth;
            return value;
        };
        auto numericValue = [](const LLVMBackend::ConstantVariant& value) -> std::optional<double> {
            return std::visit([](const auto& item) -> std::optional<double> {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, LLVMBackend::WideIntegerConstant>)
                    return item.Value.roundToDouble(!item.IsUnsigned);
                else
                    return static_cast<double>(item);
            }, value);
        };
        auto isNumericName = [&](const std::string& sourceName) {
            if (sourceName.empty()) return false;
            const std::string name = compiler->ResolveTypeAlias(sourceName);
            static const std::unordered_set<std::string> numericNames = {
                "bool", "char", "uchar", "short", "ushort", "int", "uint", "long", "ulong",
                "i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64", "i128", "u128",
                "float", "double", "wchar_t", "char8_t", "char16_t", "char32_t"
            };
            return numericNames.count(name) != 0;
        };
        struct LiteralInfo {
            bool all = false;
            bool hasFloat = false;
            bool hasArithmetic = false;
            bool hasContextualLiteral = false;
            bool isNumeric = false;
            bool isDouble = false;
            bool needsDoubleContext = false;
            bool hasValue = false;
            double value = 0.0;
            bool pointer = false;
            std::string typeName;
        };
        auto typeInfo = [&](const LLVMBackend::TypeAndValue& type, llvm::Type* baseType = nullptr) {
            LiteralInfo out;
            out.typeName = type.TypeName;
            out.pointer = type.Pointer;
            const std::string resolved = type.TypeName.empty()
                ? std::string() : compiler->ResolveTypeAlias(type.TypeName);
            out.isDouble = !type.Pointer && resolved == "double";
            out.isNumeric = !type.Pointer && isNumericName(type.TypeName);
            if (!type.Pointer && baseType != nullptr && !baseType->isPointerTy())
            {
                out.isDouble = out.isDouble || baseType->isDoubleTy();
                out.isNumeric = out.isNumeric || baseType->isFloatingPointTy()
                    || (baseType->isIntegerTy() && !baseType->isIntegerTy(1));
            }
            return out;
        };
        auto namedVariableInfo = [&](const std::string& name, bool globalOnly) {
            if (!globalOnly)
                for (auto frame = compiler->stackNamedVariable.rbegin();
                     frame != compiler->stackNamedVariable.rend(); ++frame)
                {
                    if (auto* found = frame->FindVisibleLocal(name))
                        return typeInfo(found->TypeAndValue, found->BaseType);
                    if (auto* found = frame->FindVisibleArgument(name))
                        return typeInfo(found->TypeAndValue, found->BaseType);
                }
            if (auto it = compiler->globalVariableTypes.find(name);
                it != compiler->globalVariableTypes.end())
            {
                llvm::Type* baseType = nullptr;
                if (auto value = compiler->globalNamedVariable.find(name);
                    value != compiler->globalNamedVariable.end() && value->second != nullptr)
                    baseType = value->second->getValueType();
                return typeInfo(it->second, baseType);
            }
            if (auto it = compiler->globalNamedVariable.find(name);
                it != compiler->globalNamedVariable.end() && it->second != nullptr)
            {
                LLVMBackend::TypeAndValue type;
                type.TypeName = LLVMTypeToTypeName(it->second->getValueType());
                return typeInfo(type, it->second->getValueType());
            }
            return LiteralInfo{};
        };
        std::unordered_map<antlr4::tree::ParseTree*, LiteralInfo> infoCache;
        std::vector<CFlatParser::PrimaryExpressionContext*> addedDouble;
        std::vector<CFlatParser::PrimaryExpressionContext*> addedFold;
        std::vector<CFlatParser::ConditionalExpressionContext*> addedSuppressed;
        std::vector<CFlatParser::ConditionalExpressionContext*> addedFoldRoots;
        auto cleanup = llvm::make_scope_exit([&] {
            for (auto* primary : addedDouble) doubleContextFloatLiterals_.erase(primary);
            for (auto* primary : addedFold) foldContextFloatLiterals_.erase(primary);
            for (auto* nested : addedSuppressed) floatLiteralContextSuppressed_.erase(nested);
            for (auto* nested : addedFoldRoots) floatLiteralContextFoldRoots_.erase(nested);
        });
        std::function<LiteralInfo(antlr4::tree::ParseTree*)> literalInfo;
        literalInfo = [&](antlr4::tree::ParseTree* node) -> LiteralInfo {
            if (node == nullptr) return {};
            if (auto it = infoCache.find(node); it != infoCache.end()) return it->second;
            auto finish = [&](LiteralInfo out) {
                infoCache.emplace(node, out);
                if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
                    conditional != nullptr && conditional != ctx
                    && floatLiteralContextSuppressed_.insert(conditional).second)
                    addedSuppressed.push_back(conditional);
                return out;
            };
            auto combine = [](const std::vector<LiteralInfo>& parts, bool arithmetic = false) {
                LiteralInfo out;
                out.all = !parts.empty();
                out.isNumeric = !parts.empty();
                out.hasArithmetic = arithmetic;
                bool anyDouble = false;
                for (const auto& part : parts)
                {
                    out.all = out.all && part.all;
                    out.isNumeric = out.isNumeric && part.isNumeric;
                    out.hasFloat = out.hasFloat || part.hasFloat;
                    out.hasArithmetic = out.hasArithmetic || part.hasArithmetic;
                    out.hasContextualLiteral = out.hasContextualLiteral || part.hasContextualLiteral;
                    anyDouble = anyDouble || part.isDouble;
                }
                out.isDouble = out.isNumeric && anyDouble;
                return out;
            };
            auto foldArithmetic = [&](LiteralInfo out, const std::vector<LiteralInfo>& parts,
                                      antlr4::ParserRuleContext* expression, bool additive) {
                out.needsDoubleContext = out.hasFloat
                    && std::ranges::any_of(parts, [](const auto& part) { return part.isDouble; });
                if (parts.size() < 2 || !std::ranges::all_of(parts,
                        [](const auto& part) { return part.hasValue; }))
                    return out;
                double value = parts.front().value;
                for (size_t i = 1; i < parts.size(); ++i)
                {
                    auto* op = TreeAs<antlr4::tree::TerminalNode>(expression->children[2 * i - 1]);
                    if (op == nullptr) return out;
                    const auto token = op->getSymbol()->getType();
                    if (additive && token == CFlatParser::Plus) value += parts[i].value;
                    else if (additive && token == CFlatParser::Minus) value -= parts[i].value;
                    else if (!additive && token == CFlatParser::Star) value *= parts[i].value;
                    else if (!additive && token == CFlatParser::Div) value /= parts[i].value;
                    else return out;
                }
                out.value = value;
                out.hasValue = true;
                if (out.all && out.hasFloat && out.hasArithmetic && !out.hasContextualLiteral)
                {
                    const float narrowed = static_cast<float>(value);
                    out.isDouble = !std::isfinite(value) || static_cast<double>(narrowed) != value;
                    out.needsDoubleContext = false;
                }
                return out;
            };
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
            {
                if (primary->Constant() != nullptr)
                {
                    bool unsuffixedFloat = false;
                    const auto value = parseLiteral(primary->Constant()->getText(), unsuffixedFloat);
                    const bool floating = std::holds_alternative<float>(value)
                        || std::holds_alternative<double>(value);
                    const bool numeric = floating || std::holds_alternative<bool>(value)
                        || std::holds_alternative<char>(value) || std::holds_alternative<unsigned char>(value)
                        || std::holds_alternative<short>(value) || std::holds_alternative<unsigned short>(value)
                        || std::holds_alternative<int>(value) || std::holds_alternative<unsigned int>(value)
                        || std::holds_alternative<int64_t>(value) || std::holds_alternative<uint64_t>(value)
                        || std::holds_alternative<LLVMBackend::WideIntegerConstant>(value);
                    if (!numeric) return finish({});
                    LiteralInfo out;
                    out.all = !floating || unsuffixedFloat;
                    out.hasFloat = floating && unsuffixedFloat;
                    out.isNumeric = true;
                    out.isDouble = std::holds_alternative<double>(value);
                    out.hasContextualLiteral = doubleContextFloatLiterals_.count(primary) != 0;
                    if (out.hasContextualLiteral) out.isDouble = true;
                    if (auto numeric = numericValue(value))
                    {
                        out.value = *numeric;
                        out.hasValue = true;
                    }
                    return finish(out);
                }
                if (primary->expression() != nullptr && primary->LeftParen() != nullptr)
                    return finish(literalInfo(primary->expression()));
                if (primary->genericIdentifier() != nullptr
                    && primary->genericIdentifier()->Identifier() != nullptr)
                    return finish(namedVariableInfo(primary->genericIdentifier()->Identifier()->getText(),
                        primary->DoubleColon() != nullptr));
                return finish({});
            }
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
            {
                if (postfix->children.size() == 1 && postfix->primaryExpression() != nullptr)
                    return finish(literalInfo(postfix->primaryExpression()));
                LiteralInfo result = postfix->primaryExpression() != nullptr
                    ? literalInfo(postfix->primaryExpression()) : LiteralInfo{};
                bool hasCall = false;
                std::string memberName;
                for (auto* child : postfix->children)
                {
                    if (auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(child))
                    {
                        memberName = member->getText();
                        auto structIt = compiler->dataStructures.find(
                            compiler->ResolveTypeAlias(result.typeName));
                        if (structIt != compiler->dataStructures.end())
                            for (const auto& field : structIt->second.StructFields)
                                if (field.VariableName == memberName)
                                {
                                    result = typeInfo(field);
                                    break;
                                }
                    }
                    else if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(child))
                    {
                        const auto token = terminal->getSymbol()->getType();
                        hasCall = hasCall || token == CFlatParser::LeftParen;
                        if (token == CFlatParser::LeftBracket)
                        {
                            result.pointer = false;
                            result.isDouble = compiler->ResolveTypeAlias(result.typeName) == "double";
                            result.isNumeric = result.isDouble || isNumericName(result.typeName);
                        }
                    }
                    else if (RuleAs<CFlatParser::ArgumentExpressionListContext>(child) != nullptr)
                        hasCall = true;
                }
                if (hasCall)
                {
                    std::string functionName = memberName;
                    if (functionName.empty() && postfix->primaryExpression() != nullptr
                        && postfix->primaryExpression()->genericIdentifier() != nullptr
                        && postfix->primaryExpression()->genericIdentifier()->Identifier() != nullptr)
                        functionName = postfix->primaryExpression()->genericIdentifier()->Identifier()->getText();
                    auto candidates = compiler->functionTable.find(functionName);
                    bool found = false;
                    bool allDouble = candidates != compiler->functionTable.end();
                    if (allDouble)
                        for (const auto& candidate : candidates->second)
                        {
                            if (memberName.empty() == candidate.IsMethod) continue;
                            found = true;
                            allDouble = allDouble && !candidate.ReturnType.Pointer
                                && compiler->ResolveTypeAlias(candidate.ReturnType.TypeName) == "double";
                        }
                    if (found && allDouble)
                    {
                        LLVMBackend::TypeAndValue returnType;
                        returnType.TypeName = "double";
                        result = typeInfo(returnType);
                    }
                    else result = {};
                }
                return finish(result);
            }
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
            {
                if (!unary->Sizeof().empty()) return finish({});
                if (unary->unaryOperator() != nullptr && unary->castExpression() != nullptr
                    && (unary->unaryOperator()->getStart()->getType() == CFlatParser::Plus
                        || unary->unaryOperator()->getStart()->getType() == CFlatParser::Minus))
                {
                    auto out = literalInfo(unary->castExpression());
                    if (out.hasValue && unary->unaryOperator()->getStart()->getType() == CFlatParser::Minus)
                        out.value = -out.value;
                    return finish(out);
                }
                return finish(unary->postfixExpression() != nullptr
                    ? literalInfo(unary->postfixExpression()) : LiteralInfo{});
            }
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node))
            {
                if (cast->castTypeName() == nullptr && cast->unaryExpression() != nullptr)
                    return finish(literalInfo(cast->unaryExpression()));
                if (cast->castTypeName() != nullptr && cast->castTypeName()->abstractDeclarator() == nullptr
                    && cast->castTypeName()->typeSpecifier().size() == 1)
                {
                    auto* specifier = cast->castTypeName()->typeSpecifier(0);
                    LLVMBackend::TypeAndValue castType;
                    if (specifier->Double() != nullptr)
                        castType.TypeName = "double";
                    else if (specifier->genericIdentifier() != nullptr
                        && specifier->genericIdentifier()->genericTypeParameters() == nullptr
                        && specifier->genericIdentifier()->Identifier() != nullptr)
                        castType.TypeName = specifier->genericIdentifier()->Identifier()->getText();
                    if (!castType.TypeName.empty()) return finish(typeInfo(castType));
                }
                return finish({});
            }
            const bool additive = RuleAs<CFlatParser::AdditiveExpressionContext>(node) != nullptr;
            if (additive || RuleAs<CFlatParser::MultiplicativeExpressionContext>(node) != nullptr)
            {
                std::vector<LiteralInfo> parts;
                for (auto* operand : operatorlevel::Operands(node)) parts.push_back(literalInfo(operand));
                if (parts.size() == 1) return finish(parts.front());
                return finish(foldArithmetic(combine(parts, true), parts,
                    static_cast<antlr4::ParserRuleContext*>(node), additive));
            }
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
            {
                if (conditional->Question() != nullptr && conditional->expression() != nullptr
                    && conditional->conditionalExpression() != nullptr)
                {
                    auto whenTrue = literalInfo(conditional->expression());
                    auto whenFalse = literalInfo(conditional->conditionalExpression());
                    auto out = combine({ whenTrue, whenFalse });
                    out.all = false;
                    out.isNumeric = whenTrue.isNumeric && whenFalse.isNumeric;
                    out.isDouble = out.isNumeric && (whenTrue.isDouble || whenFalse.isDouble);
                    out.needsDoubleContext = (whenTrue.hasFloat || whenFalse.hasFloat)
                        && (whenTrue.isDouble || whenFalse.isDouble);
                    return finish(out);
                }
                if (conditional->Question() == nullptr && conditional->QuestionQuestion() == nullptr
                    && operatorlevel::FirstOperand(conditional) != nullptr)
                    return finish(literalInfo(operatorlevel::FirstOperand(conditional)));
                return finish({});
            }
            if (operatorlevel::RankOf(node) > 1)
            {
                auto* operand = node->children.size() == 1 ? operatorlevel::FirstOperand(node) : nullptr;
                return finish(operand != nullptr ? literalInfo(operand) : LiteralInfo{});
            }
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
                return finish(assignment->conditionalExpression() != nullptr
                    ? literalInfo(assignment->conditionalExpression()) : LiteralInfo{});
            if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(node))
                return finish(expression->assignmentExpression() != nullptr
                    ? literalInfo(expression->assignmentExpression()) : LiteralInfo{});
            return finish({});
        };
        std::unordered_set<antlr4::tree::ParseTree*> doubleContextRoots;
        std::vector<CFlatParser::ConditionalExpressionContext*> analyzedConditionals{ ctx };
        std::function<void(antlr4::tree::ParseTree*)> inspectSiblingContexts;
        inspectSiblingContexts = [&](antlr4::tree::ParseTree* node) {
            auto check = [&](const auto& operands) {
                bool hasFloatingLiteral = false;
                bool hasDoubleOperand = false;
                for (auto* operand : operands)
                {
                    const auto info = literalInfo(operand);
                    hasFloatingLiteral = hasFloatingLiteral || info.hasFloat;
                    hasDoubleOperand = hasDoubleOperand || info.isDouble;
                }
                if (hasFloatingLiteral && hasDoubleOperand)
                    for (auto* operand : operands) doubleContextRoots.insert(operand);
            };
            if (operatorlevel::RankOf(node) > 1)
            {
                const auto operands = operatorlevel::Operands(node);
                if (operands.size() > 1)
                {
                    if (RuleAs<CFlatParser::ShiftExpressionContext>(node) != nullptr) return;
                    if (RuleAs<CFlatParser::AdditiveExpressionContext>(node) != nullptr
                        || RuleAs<CFlatParser::MultiplicativeExpressionContext>(node) != nullptr
                        || RuleAs<CFlatParser::EqualityExpressionContext>(node) != nullptr
                        || RuleAs<CFlatParser::RelationalExpressionContext>(node) != nullptr)
                        check(operands);
                }
                for (auto* operand : operands) inspectSiblingContexts(operand);
                return;
            }
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
            {
                if (conditional != ctx) analyzedConditionals.push_back(conditional);
                if (conditional->Question() != nullptr && conditional->expression() != nullptr
                    && conditional->conditionalExpression() != nullptr)
                {
                    auto* trueArm = conditional->expression();
                    auto* falseArm = conditional->conditionalExpression();
                    const auto trueInfo = literalInfo(trueArm);
                    const auto falseInfo = literalInfo(falseArm);
                    if ((trueInfo.hasFloat || falseInfo.hasFloat)
                        && (trueInfo.isDouble || falseInfo.isDouble))
                    {
                        doubleContextRoots.insert(trueArm);
                        doubleContextRoots.insert(falseArm);
                    }
                    inspectSiblingContexts(trueArm);
                    inspectSiblingContexts(falseArm);
                }
                else if (conditional->QuestionQuestion() == nullptr
                    && operatorlevel::FirstOperand(conditional) != nullptr)
                    inspectSiblingContexts(operatorlevel::FirstOperand(conditional));
                return;
            }
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
            {
                if (primary->expression() != nullptr && primary->LeftParen() != nullptr)
                    inspectSiblingContexts(primary->expression());
                return;
            }
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
            {
                if (postfix->children.size() == 1 && postfix->primaryExpression() != nullptr)
                    inspectSiblingContexts(postfix->primaryExpression());
                return;
            }
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
            {
                if (!unary->Sizeof().empty()) return;
                if (unary->unaryOperator() != nullptr)
                {
                    const auto token = unary->unaryOperator()->getStart()->getType();
                    if ((token == CFlatParser::Plus || token == CFlatParser::Minus)
                        && unary->castExpression() != nullptr)
                        inspectSiblingContexts(unary->castExpression());
                }
                else if (unary->postfixExpression() != nullptr)
                    inspectSiblingContexts(unary->postfixExpression());
                return;
            }
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node))
            {
                if (cast->castTypeName() == nullptr && cast->unaryExpression() != nullptr)
                    inspectSiblingContexts(cast->unaryExpression());
                return;
            }
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
            { if (assignment->conditionalExpression() != nullptr) inspectSiblingContexts(assignment->conditionalExpression()); return; }
            if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(node))
            { if (expression->assignmentExpression() != nullptr) inspectSiblingContexts(expression->assignmentExpression()); return; }
        };

        auto expectedIsDouble = !suppressExpectedFloatLiteralContext_ && !declExpectedType.Pointer
            && !declExpectedType.TypeName.empty()
            && compiler->ResolveTypeAlias(declExpectedType.TypeName) == "double";
        auto expectedIsFloat = !suppressExpectedFloatLiteralContext_ && !declExpectedType.Pointer
            && !declExpectedType.TypeName.empty()
            && compiler->ResolveTypeAlias(declExpectedType.TypeName) == "float";
        auto* compoundAssignment = [&]() -> CFlatParser::AssignmentExpressionContext* {
            antlr4::tree::ParseTree* child = ctx;
            for (auto* node = ctx->parent; node != nullptr; child = node, node = node->parent)
            {
                if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
                    assignment != nullptr && assignment->assignmentExpression() == child
                    && assignment->assignmentOperator() != nullptr
                    && assignment->assignmentOperator()->getStart()->getType() != CFlatParser::Assign)
                    return assignment;
                auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
                if (rule == nullptr) return nullptr;
                if (rule->children.size() == 1) continue;
                if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(rule);
                    primary != nullptr && primary->children.size() == 3
                    && primary->expression() == child)
                    continue;
                return nullptr;
            }
            return nullptr;
        }();
        const bool compoundTargetIsDouble = compoundAssignment != nullptr
            && compoundAssignment->unaryExpression() != nullptr
            && literalInfo(compoundAssignment->unaryExpression()).isDouble;
        const bool inheritedDouble = literalInfo(ctx).hasContextualLiteral;
        if (expectedIsDouble || compoundTargetIsDouble)
            doubleContextRoots.insert(ctx);
        inspectSiblingContexts(ctx);

        auto foldCandidate = [&](CFlatParser::ConditionalExpressionContext* conditional) {
            const auto info = literalInfo(conditional);
            return !expectedIsFloat && info.all && info.hasFloat && info.hasArithmetic
                && !info.hasContextualLiteral;
        };
        for (auto* conditional : analyzedConditionals)
        {
            if (!foldCandidate(conditional)) continue;
            bool coveredByFoldAncestor = false;
            bool coveredByDoubleContext = expectedIsDouble || compoundTargetIsDouble;
            for (auto* parent = conditional->parent; parent != nullptr; parent = parent->parent)
            {
                if (auto* ancestor = RuleAs<CFlatParser::ConditionalExpressionContext>(parent);
                    ancestor != nullptr && foldCandidate(ancestor))
                    coveredByFoldAncestor = true;
                if (doubleContextRoots.count(parent) != 0) coveredByDoubleContext = true;
                if (parent == ctx) break;
            }
            if (doubleContextRoots.count(conditional) != 0) coveredByDoubleContext = true;
            if (coveredByFoldAncestor || coveredByDoubleContext) continue;
            if (floatLiteralContextFoldRoots_.insert(conditional).second)
                addedFoldRoots.push_back(conditional);
        }
        const bool foldLiteralExpression = floatLiteralContextFoldRoots_.count(ctx) != 0;
        std::function<void(antlr4::tree::ParseTree*, bool, bool)> markContexts;
        markContexts = [&](antlr4::tree::ParseTree* node, bool inheritedDouble, bool inheritedFold) {
            if (node == nullptr) return;
            const bool forceDouble = inheritedDouble || doubleContextRoots.count(node) != 0;
            bool forceFold = inheritedFold;
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
                forceFold = forceFold || floatLiteralContextFoldRoots_.count(conditional) != 0;
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
            {
                if (primary->Constant() != nullptr)
                {
                    bool unsuffixedFloat = false;
                    const auto value = parseLiteral(primary->Constant()->getText(), unsuffixedFloat);
                    const bool floating = std::holds_alternative<float>(value)
                        || std::holds_alternative<double>(value);
                    if (floating && unsuffixedFloat)
                    {
                        auto& set = forceDouble ? doubleContextFloatLiterals_ : foldContextFloatLiterals_;
                        if ((forceDouble || forceFold) && set.insert(primary).second)
                            (forceDouble ? addedDouble : addedFold).push_back(primary);
                    }
                }
                else if (primary->expression() != nullptr && primary->LeftParen() != nullptr)
                    markContexts(primary->expression(), forceDouble, forceFold);
                return;
            }
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
            {
                if (postfix->children.size() == 1 && postfix->primaryExpression() != nullptr)
                    markContexts(postfix->primaryExpression(), forceDouble, forceFold);
                return;
            }
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
            {
                if (!unary->Sizeof().empty()) return;
                if (unary->unaryOperator() != nullptr)
                {
                    const auto token = unary->unaryOperator()->getStart()->getType();
                    if ((token == CFlatParser::Plus || token == CFlatParser::Minus)
                        && unary->castExpression() != nullptr)
                        markContexts(unary->castExpression(), forceDouble, forceFold);
                }
                else if (unary->postfixExpression() != nullptr)
                    markContexts(unary->postfixExpression(), forceDouble, forceFold);
                return;
            }
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node))
            {
                if (cast->castTypeName() == nullptr && cast->unaryExpression() != nullptr)
                    markContexts(cast->unaryExpression(), forceDouble, forceFold);
                return;
            }
            if (operatorlevel::RankOf(node) > 1)
            {
                const auto operands = operatorlevel::Operands(node);
                if (operands.size() > 1 && RuleAs<CFlatParser::ShiftExpressionContext>(node) != nullptr) return;
                for (auto* operand : operands) markContexts(operand, forceDouble, forceFold);
                return;
            }
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
            {
                if (conditional->Question() != nullptr && conditional->expression() != nullptr
                    && conditional->conditionalExpression() != nullptr)
                {
                    markContexts(conditional->expression(), forceDouble, forceFold);
                    markContexts(conditional->conditionalExpression(), forceDouble, forceFold);
                }
                else if (conditional->Question() == nullptr && conditional->QuestionQuestion() == nullptr
                    && operatorlevel::FirstOperand(conditional) != nullptr)
                    markContexts(operatorlevel::FirstOperand(conditional), forceDouble, forceFold);
                return;
            }
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
            { if (assignment->conditionalExpression() != nullptr) markContexts(assignment->conditionalExpression(), forceDouble, forceFold); return; }
            if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(node))
            { if (expression->assignmentExpression() != nullptr) markContexts(expression->assignmentExpression(), forceDouble, forceFold); return; }
        };
        markContexts(ctx, expectedIsDouble || compoundTargetIsDouble, false);
        auto result = ParseConditionalExpressionCore(ctx, use);
        return foldLiteralExpression ? narrowFoldedResult(std::move(result)) : result;
}

/*
 * STRCOAL: parse `c != nullptr ? *c : c` at the `??` expression's line, then give it the real rhs as
 * its false arm. `c` is the lhs identifier, or a hidden name bound to any other lhs.
 */
MainListener::CoalesceTernary* MainListener::BuildCoalesceTernary(
        CFlatParser::ConditionalExpressionContext* ctx) {
        const std::string text = ctx->getText();
        auto& slot = coalesceTernaries_[ctx];
        if (slot != nullptr && slot->text == text) return slot.get();
        auto entry = std::make_unique<CoalesceTernary>();
        auto* bare = BareIdentifierInExpression(ctx->logicalOrExpression());
        if (bare == nullptr) entry->hidden = std::format("__coalesce{}", coalesceTernaries_.size());
        const std::string name = bare != nullptr ? bare->getText() : entry->hidden;
        const size_t line = ctx->getStart()->getLine();
        const std::string source = std::string(line > 0 ? line - 1 : 0, '\n')
            + std::string(ctx->getStart()->getCharPositionInLine(), ' ')
            + name + " != nullptr ? *" + name + " : " + name;
        entry->input = std::make_unique<SourceInputStream>(source);
        entry->lexer = std::make_unique<SourceLexer>(entry->input.get());
        entry->tokens = std::make_unique<antlr4::CommonTokenStream>(entry->lexer.get());
        entry->parser = std::make_unique<CFlatParser>(entry->tokens.get());
        MemoizedParserATNSimulator::Install(*entry->parser);
        entry->lexer->removeErrorListeners();
        entry->parser->removeErrorListeners();
        entry->root = entry->parser->conditionalExpression();
        NormalizeForInitTree(*entry->parser, entry->root);
        if (entry->root == nullptr || entry->root->expression() == nullptr
            || entry->root->conditionalExpression() == nullptr
            || entry->parser->getNumberOfSyntaxErrors() != 0)
            return nullptr;
        // Analyses keyed on the token index (last use) see the lhs position.
        for (auto* token : entry->tokens->getTokens())
            if (auto* common = dynamic_cast<antlr4::CommonToken*>(token))
                common->setTokenIndex(ctx->logicalOrExpression()->getStop()->getTokenIndex());
        entry->text = text;
        slot = std::move(entry);
        return slot.get();
}

MainListener::CoalesceShape MainListener::CoalesceLeafShape(CFlatParser::ConditionalExpressionContext* leaf) {
        auto* compiler = Compiler(leaf);
        CoalesceShape shape;
        if (IsDefaultOnlyExpression(leaf))
        {
            shape.valid = shape.isDefault = shape.temporary = true;
            return shape;
        }
        if (IsSoleLambdaArm(leaf))
        {
            shape.valid = shape.pointerLike = true;
            return shape;
        }
        const std::pair<llvm::Function*, const antlr4::ParserRuleContext*> key{ compiler->currentFunction, leaf };
        if (auto found = coalesceShapes_.find(key); found != coalesceShapes_.end()) return found->second;
        auto* move = TopLevelMoveExpression(leaf);
        // The peek must not claim the declaration's in-place slot; a `?:` in it also clears the claim.
        const auto operand = [&]() {
            llvm::SaveAndRestore<llvm::Value*> noTernaryDest(compiler->pendingCxxTernaryDeclDest_, nullptr);
            llvm::SaveAndRestore<std::string> noTernaryType(compiler->pendingCxxTernaryDeclTypeName_, {});
            llvm::SaveAndRestore<bool> noTernaryDone(compiler->pendingCxxTernaryDeclConsumed_, false);
            llvm::SaveAndRestore<bool> noTernaryFail(compiler->pendingCxxTernaryDeclFailed_, false);
            llvm::SaveAndRestore<llvm::Value*> noSretDest(compiler->pendingCxxSretDest_, nullptr);
            return EvaluateOperandTypeOnly([&]() {
                auto value = move != nullptr ? ParseTernaryMoveArm(move, leaf)
                                             : ParseConditionalExpression(leaf, ResultUse::Value);
                LLVMBackend::NamedVariable named;
                named.Primary = value.value;
                named.Storage = value.storage;
                named.TypeAndValue = value.hasSourceType ? value.sourceType.get()
                    : InferTernaryArmType(value.value);
                named.IsRvalue = value.isRvalue;
                return named;
            });
        }();
        shape.valid = operand.HasValue;
        shape.typeName = operand.Type.TypeName;
        shape.pointerLike = operand.Type.Pointer || operand.Type.IsArrayView || operand.Type.ConstArraySize != 0
            || operand.Type.IsFunctionPointer;
        shape.stringLiteral = operand.IsStringLiteral;
        shape.temporary = operand.IsRvalue || move != nullptr;
        shape.zeroLiteral = leaf->getText() == "0";
        shape.scalar = !operand.Type.Pointer && operand.ValueType != nullptr
            && (operand.ValueType->isIntegerTy() || operand.ValueType->isFloatingPointTy());
        shape.nullLiteral = IsNullptrLiteralExpressionTree(leaf);
        shape.pointerLike |= shape.nullLiteral || shape.stringLiteral;
        coalesceShapes_[key] = shape;
        return shape;
}

MainListener::CoalesceShape MainListener::CoalesceOperandShape(
        antlr4::ParserRuleContext* node, const std::string& valueName) {
        // Through parentheses and single-child rules down to a nested join or the leaf.
        CFlatParser::ConditionalExpressionContext* leaf = nullptr;
        for (antlr4::tree::ParseTree* child = node; child != nullptr;)
        {
            auto* ctx = TreeAs<antlr4::ParserRuleContext>(child);
            if (ctx == nullptr) break;
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(ctx))
            {
                // A `??` yields what its right side yields: the value, or the pointer join.
                if (conditional->QuestionQuestion() != nullptr)
                    return CoalesceOperandShape(conditional->conditionalExpression(), valueName);
                if (conditional->Question() != nullptr)
                {
                    const auto first = CoalesceOperandShape(conditional->expression(), valueName);
                    const auto second = CoalesceOperandShape(conditional->conditionalExpression(), valueName);
                    auto* compiler = Compiler(conditional);
                    auto isValue = [&](const CoalesceShape& s) {
                        return s.valid && !s.isDefault && !s.pointerLike
                            && compiler->ResolveTypeAlias(s.typeName) == valueName;
                    };
                    CoalesceShape joined = isValue(first) ? first
                        : isValue(second) || first.isDefault || !first.valid ? second : first;
                    joined.temporary = first.temporary || second.temporary;
                    joined.nullLiteral = first.nullLiteral || second.nullLiteral;
                    return joined;
                }
                leaf = conditional;
            }
            if (ctx->children.size() == 1) { child = ctx->children[0]; continue; }
            auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(ctx);
            if (primary == nullptr || primary->expression() == nullptr || primary->children.size() != 3) break;
            child = primary->expression();
        }
        if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node)) leaf = conditional;
        else if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(node))
        {
            if (expression->assignmentExpression() != nullptr)
                leaf = expression->assignmentExpression()->conditionalExpression();
        }
        return leaf != nullptr ? CoalesceLeafShape(leaf) : CoalesceShape{};
}

bool MainListener::IsCoalesceValueConsumed(antlr4::ParserRuleContext* ctx) {
        for (antlr4::tree::ParseTree* node = ctx; node->parent != nullptr; node = node->parent)
        {
            auto* parent = TreeAs<antlr4::ParserRuleContext>(node->parent);
            if (parent == nullptr) return false;
            if (IsCallArgumentNode(parent)
                || RuleAs<CFlatParser::LambdaBodyContext>(parent))
                return true;
            if (RuleAs<CFlatParser::JumpStatementContext>(parent))
                return parent->children[0]->getText() == "return";
            if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(parent))
            {
                if (conditional->Question() != nullptr
                    && node == static_cast<antlr4::tree::ParseTree*>(conditional->logicalOrExpression()))
                    return false;
                continue;
            }
            if (parent->children.size() == 1) continue;
            auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(parent);
            if (primary == nullptr || primary->expression() == nullptr || primary->children.size() != 3)
                return false;
        }
        return false;
}

/*
 * STRCOAL: `p != nullptr ? copy of *p : X` for a copyable owning T, where the `?:` refuses a temporary
 * X beside the borrowed `*p`. The result is one owned temporary the consumer adopts.
 */
LLVMBackend::TypedValue MainListener::ParseCoalesceOwnedCopies(
        CFlatParser::ConditionalExpressionContext* ctx, llvm::Value* lhs, const std::string& valueName) {
        auto* compiler = Compiler(ctx);
        auto* rhsCtx = ctx->conditionalExpression();
        auto* type = compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = valueName });
        auto* slot = compiler->AllocaAtEntry(type, nullptr, "coalesce.value");
        auto copyOf = [&](llvm::Value* value) {
            AssignSourceKind kind;
            llvm::Value* owned = ClassifyOwningAssignSource(value, valueName, false, ctx, kind);
            return kind == AssignSourceKind::Copy ? owned : value;
        };
        auto* nullBlock = compiler->CreateBasicBlock("nullcoal_null");
        auto* notNullBlock = compiler->CreateBasicBlock("nullcoal_notnull");
        auto* resumeBlock = compiler->CreateBasicBlock("nullcoal_resume");
        compiler->CreateConditionJump(compiler->builder->CreateIsNotNull(lhs), notNullBlock, nullBlock);
        auto* branchBlock = notNullBlock->getSinglePredecessor();
        compiler->builder->CreateStore(copyOf(compiler->CreateLoad(type, lhs)), slot);
        compiler->CreateJump(resumeBlock);
        compiler->SwitchToBlock(nullBlock);
        {
            OwnershipControlScope armControlScope(compiler);
            BranchPostfixScope rhsPostfix(this);  // the RHS runs only when the LHS is null
            auto mark = compiler->MarkOwnedTemps();
            auto* move = TopLevelMoveExpression(rhsCtx);
            std::optional<DeclExpectedTypeScope> expected;  // a bare `default` is T's default
            if (IsDefaultOnlyExpression(rhsCtx))
                expected.emplace(&declExpectedType, LLVMBackend::TypeAndValue{ .TypeName = valueName });
            auto rhs = move != nullptr ? ParseTernaryMoveArm(move, rhsCtx)
                                       : ParseConditionalExpression(rhsCtx, ResultUse::Value);
            llvm::Value* value = rhs.value;
            if (!rhs.isRvalue && !rhs.isExplicitMove
                && (rhs.storage != nullptr || rhs.receiverStorage != nullptr))
                value = copyOf(value);
            bool deepCopied = false;
            FinishTernaryArm(compiler, value, mark, deepCopied, branchBlock, false);
            compiler->builder->CreateStore(value, slot);
            rhsPostfix.Flush();
            compiler->CreateJump(resumeBlock);
        }
        compiler->SwitchToBlock(resumeBlock);
        // A produced owned value: a call argument registers the slot so the adopting call takes it.
        llvm::Value* joined = compiler->CreateLoad(type, slot);
        compiler->nullConditionalTempResults_.push_back(joined);
        compiler->lastLoweredRetTemp_ = slot;
        compiler->lastLoweredRetValue_ = joined;
        LLVMBackend::TypedValue result{ joined, false };
        result.isRvalue = true;
        result.sourceType.mut().TypeName = valueName;
        result.hasSourceType = true;
        return result;
}

// A '??' arm of an imported nontrivial C++ class is copy- or move-constructed into the join slot.
// A bitwise store would alias the owner, so the join and the arm's own object both release it.
static bool StoreCxxClassJoinArm(LLVMBackend* compiler, llvm::IRBuilder<>& irb, llvm::Value* arm,
                                 llvm::Value* storage, const LLVMBackend::TypedValue& shape,
                                 llvm::Value* dest)
{
    auto* st = llvm::dyn_cast_or_null<llvm::StructType>(arm == nullptr ? nullptr : arm->getType());
    if (st == nullptr || !st->hasName() || !compiler->IsForeignNontrivialCxxClass(st->getName().str()))
        return false;
    const std::string typeName = st->getName().str();
    if (storage == nullptr)
    {
        storage = compiler->AllocaAtEntry(st, nullptr, "coalesce.arm");
        irb.CreateStore(arm, storage);
    }
    // An rvalue or explicit-move arm hands its object over; a named object is copied.
    const bool useMove = shape.isRvalue || shape.isExplicitMove;
    compiler->EmitCxxCopyOrMoveConstruct(typeName, dest, storage, useMove, "into a '??' join");
    return true;
}

// Whether the operand is one numeric or character constant, through parentheses: the tree shape,
// not its text. A constant converted to a pointer by its expected type still reads as one here.
static bool IsSingleConstantOperand(antlr4::tree::ParseTree* node, bool& sawConstant)
{
    if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
    {
        const size_t tokenType = terminal->getSymbol()->getType();
        if (tokenType == CFlatParser::Constant && !sawConstant)
        {
            sawConstant = true;
            return true;
        }
        return tokenType == CFlatParser::LeftParen || tokenType == CFlatParser::RightParen;
    }
    for (auto* child : node->children)
        if (!IsSingleConstantOperand(child, sawConstant)) return false;
    return true;
}

// Whether a '??' right operand holds a '?:' join, possibly in parentheses. A discarded one is parsed
// as a value, so its join is type checked (a discard would otherwise hide the arm types).
static bool HoldsConditionalJoin(antlr4::tree::ParseTree* node)
{
    if (auto* cond = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
        cond != nullptr && cond->Question() != nullptr)
        return true;
    for (auto* child : node->children)
        if (HoldsConditionalJoin(child)) return true;
    return false;
}

/*
 * STRCOAL: `T? p ?? X` with a T value X (a char* literal converts to string) is the value
 * `p != nullptr ? *p : X`, so the `?:` owns every copy / move / refusal rule. Empty = pointer join.
 */
std::optional<LLVMBackend::TypedValue> MainListener::TryParseCoalesceAsTernary(
        CFlatParser::ConditionalExpressionContext* ctx, const LLVMBackend::TypedValue& lhsTv,
        const LLVMBackend::TypeAndValue& outerExpected, ResultUse use, bool autoDeclTernary) {
        auto* compiler = Compiler(ctx);
        auto* rhsCtx = ctx->conditionalExpression();
        llvm::Value* lhs = lhsTv.value;
        // A C++ `T&` / `const T&` parameter takes a value; T*& stays a pointer join.
        const bool cxxReference = outerExpected.IsCxxRef() && !outerExpected.IsCxxRefToPointer;
        const bool pointerDestination = outerExpected.Pointer && !cxxReference;
        if (pointerDestination || outerExpected.IsInterface || IsSoleLambdaArm(rhsCtx))
            return std::nullopt;
        auto lhsType = InferTernaryArmType(lhsTv);
        // A `unique T*` left side is read as its raw pointer: the value join only borrows `*p`.
        bool uniqueLeft = false;
        llvm::Value* ownerResult = nullptr;   // a call result nothing else destroys
        std::string ownerType;
        if (auto* wrapper = llvm::dyn_cast<llvm::StructType>(lhs->getType());
            wrapper != nullptr && compiler->IsCoreUniqueType(lhsType.TypeName))
        {
            auto found = compiler->dataStructures.find(lhsType.TypeName);
            if (found == compiler->dataStructures.end() || wrapper->getNumElements() != 1
                || found->second.StructFields.empty() || !found->second.StructFields[0].Pointer)
                return std::nullopt;
            if (lhsTv.storage == nullptr && llvm::isa<llvm::CallBase>(lhs))
            {
                ownerResult = lhs;
                ownerType = lhsType.TypeName;
            }
            lhsType = found->second.StructFields[0];
            lhs = compiler->builder->CreateExtractValue(lhs, 0);
            uniqueLeft = true;
        }
        if (!lhs->getType()->isPointerTy() || compiler->IsOwnedNewTemp(lhs))
            return std::nullopt;
        const std::string valueName = lhsType.TypeName;
        // A pointer join stored into a string would read a non-char pointee as characters.
        LLVMBackend::TypeAndValue stringType;
        stringType.TypeName = "string";
        if (!inCallArgument_ && !outerExpected.TypeName.empty()
            && compiler->ResolveTypeAlias(outerExpected.TypeName) == "string"
            && compiler->ResolveTypeAlias(valueName) != "string"
            && compiler->IsNonCharPointerIntoString(lhsType, stringType)
            && !(lhsType.ValuePointerDepth() == 1 && compiler->IsTextElementName(valueName)))
        {
            const auto operand = CoalesceOperandShape(rhsCtx, valueName);
            if (operand.valid && (operand.pointerLike || operand.nullLiteral))
                LogErrorContext(ctx, compiler->NonCharPointerIntoStringText(lhsType));
        }
        if (!lhsType.Pointer || lhsType.PointerDepth > 1 || lhsType.ElemPointer || lhsType.IsArrayView
            || lhsType.IsInterface || valueName.empty()
            || compiler->IsCoreUniqueType(valueName) || compiler->IsInterfaceType(valueName)
            || compiler->dataStructures.find(valueName) == compiler->dataStructures.end())
            return std::nullopt;
        const auto operand = CoalesceOperandShape(rhsCtx, valueName);
        if (!operand.valid || (operand.isDefault && coalescePointerDestination_)) return std::nullopt;
        const bool charArm = valueName == "string"
            && (operand.stringLiteral || (operand.pointerLike && operand.typeName == "char"));
        const bool valueArm = operand.isDefault || (!operand.pointerLike
            && compiler->ResolveTypeAlias(operand.typeName) == valueName);
        // An overloaded call guesses its expected type, so only other destinations are trusted.
        const bool wantsValue = !inCallArgument_ && !outerExpected.TypeName.empty()
            && compiler->ResolveTypeAlias(outerExpected.TypeName) == valueName;
        // A unique left side joins only values; any other right side keeps the pointer join.
        if (uniqueLeft && (!(valueArm || charArm) || (operand.isDefault && !wantsValue && !inCallArgument_)))
            return std::nullopt;
        // A string* join converted to string reads the string object as chars.
        if (wantsValue && valueName == "string")
        {
            if (operand.nullLiteral)
                LogErrorContext(ctx, std::format("cannot initialize string '{}' from nullptr",
                                                 outerExpected.VariableName));
            else if (operand.pointerLike && !charArm)
                LogErrorContext(ctx, compiler->NonCharPointerIntoStringText(
                    LLVMBackend::TypeAndValue{ .TypeName = operand.typeName, .Pointer = true }));
        }
        // A number (or another C++ class) is not a pointer join: the `?:` refuses or converts it.
        if (!charArm && !valueArm
            && !(operand.scalar && (!operand.zeroLiteral || wantsValue))
            && !(!operand.pointerLike && compiler->IsCxxRecord(valueName)
                 && compiler->IsCxxRecord(operand.typeName)))
            return std::nullopt;
        if (ownerResult != nullptr)
        {
            // The owner lives to the end of the full expression; an alias would outlive it.
            if (outerExpected.IsAlias) return std::nullopt;
            auto* slot = compiler->AllocaAtEntry(ownerResult->getType(), nullptr, "coalesce.owner");
            compiler->builder->CreateStore(ownerResult, slot);
            compiler->RegisterOwnedStructTemp(slot, ownerType);
        }

        // A copyable owning struct: a temporary X, or a consumed result, joins two owned values.
        // Otherwise (and under an alias destination) the `?:` names the objects themselves.
        if (valueArm && use != ResultUse::Discard && !outerExpected.IsAlias && valueName != "string"
            && !compiler->IsCxxRecord(valueName) && compiler->IsOwningValueType(valueName)
            && compiler->IsCopyableType(valueName)
            && (operand.temporary || IsCoalesceValueConsumed(ctx)))
            return ParseCoalesceOwnedCopies(ctx, lhs, valueName);
        auto* entry = BuildCoalesceTernary(ctx);
        if (entry == nullptr || ctx->parent == nullptr) return std::nullopt;
        if (!entry->hidden.empty())
        {
            // The bound name only borrows; diagnostics print the source text of the left side.
            lhsType.IsUnique = false;
            auto* left = ctx->logicalOrExpression();
            std::string leftText = left->getStart()->getInputStream()->getText(antlr4::misc::Interval(
                left->getStart()->getStartIndex(), left->getStop()->getStopIndex()));
            if (leftText.find(' ') != std::string::npos) leftText = "(" + leftText + ")";
            compiler->coalesceDiagnosticNames_[entry->hidden] = std::move(leftText);
            lhsType.VariableName = entry->hidden;
            compiler->RegisterPrimaryVariable(lhsType, lhs);
        }
        // Put the `?:` where the `??` sits, so upward and downward walks agree, then restore. Restoring
        // the previous links (not the originals) stays right if a generic body re-enters this `??`.
        struct Splice {
            antlr4::tree::ParseTree*& sibling;
            antlr4::tree::ParseTree* savedSibling;
            antlr4::tree::ParseTree*& falseArm;
            antlr4::tree::ParseTree* savedFalseArm;
            antlr4::tree::ParseTree*& falseArmParent;
            antlr4::tree::ParseTree* savedFalseArmParent;
            ~Splice() {
                sibling = savedSibling;
                falseArm = savedFalseArm;
                falseArmParent = savedFalseArmParent;
            }
        };
        auto* root = entry->root;
        auto& siblings = TreeAs<antlr4::ParserRuleContext>(ctx->parent)->children;
        auto self = std::find_if(siblings.begin(), siblings.end(),
            [&](antlr4::tree::ParseTree* child) { return child == ctx || child == root; });
        auto arm = std::find(root->children.begin(), root->children.end(),
            static_cast<antlr4::tree::ParseTree*>(root->conditionalExpression()));
        if (self == siblings.end() || arm == root->children.end()) return std::nullopt;
        Splice splice{ *self, *self, *arm, *arm, rhsCtx->parent, rhsCtx->parent };
        root->parent = ctx->parent;
        *self = root;
        *arm = rhsCtx;
        rhsCtx->parent = root;
        // The `?:` sees the destination the `??` had; its own entry gate withdrew it.
        DeclExpectedTypeScope expected(&declExpectedType, outerExpected);
        llvm::SaveAndRestore<bool> autoInit(autoDeclTernaryInit_, autoDeclTernary);
        // A discarded string `?:` leaks its join; keep the join as a temporary the statement frees.
        return ParseConditionalExpression(root,
            valueName == "string" && use == ResultUse::Discard ? ResultUse::Value : use);
}

// Redundant primitive casts keep their operand slot in IR, but are still prvalues.
static bool IsExplicitValueCastArmNode(antlr4::tree::ParseTree* node)
{
    while (node != nullptr)
    {
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node))
        {
            if (cast->castTypeName() != nullptr) return true;
            if (cast->children.size() == 1)
            {
                node = cast->children[0];
                continue;
            }
            return false;
        }
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
            primary != nullptr && primary->expression() != nullptr
            && primary->LeftParen() != nullptr)
        {
            node = primary->expression();
            continue;
        }
        auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
        if (rule == nullptr || rule->children.size() != 1) return false;
        node = rule->children[0];
    }
    return false;
}

bool MainListener::ArmIsNullByGuard(llvm::Value* arm) const
{
    auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arm);
    if (load == nullptr) return false;
    auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
    if (slot == nullptr || !compilerLLVM->AllocaIsLoadStoreOnly(slot)) return false;
    auto storedBefore = [&](const llvm::Instruction* end) {
        for (auto it = end->getIterator(); it != end->getParent()->begin();)
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&*--it);
                store != nullptr && store->getPointerOperand() == slot)
                return true;
        return false;
    };
    const llvm::Instruction* end = load;
    for (int depth = 0; depth < 8; ++depth)
    {
        if (storedBefore(end)) return false;
        const llvm::BasicBlock* block = end->getParent();
        const llvm::BasicBlock* pred = block->getSinglePredecessor();
        const llvm::Instruction* term = pred != nullptr ? cflat_llvm::GetTerminatorOrNull(pred) : nullptr;
        if (term == nullptr) return false;
        llvm::Value* tested = nullptr;
        if (term->getNumSuccessors() == 2 && term->getSuccessor(0) != term->getSuccessor(1)
            && term->getNumOperands() > 0)
            if (auto* compare = llvm::dyn_cast<llvm::ICmpInst>(term->getOperand(0)); compare != nullptr
                && compare->isEquality() && llvm::isa<llvm::ConstantPointerNull>(compare->getOperand(1))
                && block == term->getSuccessor(compare->getPredicate() == llvm::CmpInst::ICMP_EQ ? 0 : 1))
                tested = compare->getOperand(0);
        if (auto* read = llvm::dyn_cast_or_null<llvm::LoadInst>(tested);
            read != nullptr && read->getPointerOperand() == slot && read->getParent() == pred)
        {
            for (auto it = read->getIterator(); it != pred->end(); ++it)
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&*it);
                    store != nullptr && store->getPointerOperand() == slot)
                    return false;
            return true;
        }
        end = term;
    }
    return false;
}

MainListener::CoalesceLeft MainListener::AdoptOwnedReturnAsFallback(const LLVMBackend::TypedValue& lhsShape,
        llvm::Value* lhs, llvm::Value* lhsStorage, llvm::Value* rhs)
{
    auto* compiler = compilerLLVM;
    if (lhs == nullptr || rhs == nullptr || !rhs->getType()->isPointerTy() || compiler->IsOwningPtrTempValue(lhs))
        return CoalesceLeft::NoOwningReturn;
    const auto* owned = compiler->FindOwnedReturnEntry(rhs);
    // `p ?? (e ?? mk())`: the inner join owns nothing as a whole, so only a borrowed `p` is marked.
    const bool innerJoin = owned == nullptr && compiler->JoinCarriesFallback(rhs);
    if (innerJoin && JoinArmIsProvablyNull(lhs)) return CoalesceLeft::NoOwningReturn;
    if (!innerJoin)
    {
        if (owned == nullptr || !owned->IsOwningPtr || owned->TypeName.empty()) return CoalesceLeft::NoOwningReturn;
        compiler->RegisterOwnedNewTemp(rhs, owned->TypeName, owned->AllocAlign);
        // `p` is null for certain: the join is the call, and its consumers may take the call's ownership.
        if (JoinArmIsProvablyNull(lhs)) return CoalesceLeft::Null;
    }
    compiler->lastCallReturnsOwned = false;
    if (!lhs->getType()->isPointerTy() || compiler->IsUniqueFieldReadValue(lhs))
        return CoalesceLeft::NoOwningReturn;
    if (lhsShape.isExplicitMove || compiler->IsMovedOutPtrValue(lhs) || compiler->TernaryArmJoinsOwning(lhs, true)
        || ArmIsNullByGuard(lhs))
        return innerJoin ? CoalesceLeft::NoOwningReturn : CoalesceLeft::Owned;
    const auto* local = lhsStorage != nullptr ? compiler->FindVariableByStorage(lhsStorage) : nullptr;
    if (local == nullptr || (!local->IsOwning && !local->IsNewAllocated && !local->TypeAndValue.IsUnique))
        return CoalesceLeft::Unowned;
    return innerJoin ? CoalesceLeft::NoOwningReturn : CoalesceLeft::OwningLocal;
}

LLVMBackend::TypedValue MainListener::ParseConditionalExpressionCore(
        CFlatParser::ConditionalExpressionContext* ctx, ResultUse use) {
        RequireStackHeadroom(ctx);
        LLVMBackend::TypeAndValue outerExpected = declExpectedType;
        auto* compiler = Compiler(ctx);
        // STRCOAL: operands under a pointer destination keep `default` a null pointer; leaf shapes
        // live until the outermost `??` / `?:` ends.
        const bool isJoin = ctx->Question() != nullptr || ctx->QuestionQuestion() != nullptr;
        llvm::SaveAndRestore<bool> coalescePointer(coalescePointerDestination_,
            isJoin && !outerExpected.TypeName.empty()
                ? outerExpected.Pointer && !outerExpected.IsCxxRef() : coalescePointerDestination_);
        struct CoalesceScope {
            MainListener& self;
            const bool active;
            CoalesceScope(MainListener& listener, bool join) : self(listener), active(join) {
                if (active) ++self.coalesceDepth_;
            }
            ~CoalesceScope() {
                if (active && --self.coalesceDepth_ == 0) self.coalesceShapes_.clear();
            }
        } coalesceScope(*this, isJoin);
        const bool opensDeferredCallMoveSlot = inCallArgument_
            && deferredConditionalCallMoveSlot_ == nullptr
            && (ctx->Question() != nullptr || ctx->QuestionQuestion() != nullptr);
        llvm::Value* savedDeferredCallMoveSlot = deferredConditionalCallMoveSlot_;
        if (opensDeferredCallMoveSlot)
        {
            auto* pointerType = compiler->builder->getPtrTy();
            deferredConditionalCallMoveSlot_ = compiler->AllocaAtEntry(
                pointerType, nullptr, "conditional.call.move.source");
            llvm::cast<llvm::AllocaInst>(deferredConditionalCallMoveSlot_)->setMetadata(
                LLVMBackend::kMoveSourceSlotMD, llvm::MDNode::get(*compiler->context, {}));
            compiler->builder->CreateStore(
                llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(pointerType)),
                deferredConditionalCallMoveSlot_);
        }
        struct RestoreDeferredCallMoveSlot
        {
            llvm::Value*& Slot;
            llvm::Value* Saved;
            bool Active;
            ~RestoreDeferredCallMoveSlot() { if (Active) Slot = Saved; }
        } restoreDeferredCallMoveSlot{
            deferredConditionalCallMoveSlot_, savedDeferredCallMoveSlot,
            opensDeferredCallMoveSlot };
        auto deferConditionalCallMoveSources = [&](auto& sources) {
            if (deferredConditionalCallMoveSlot_ == nullptr) return;
            for (auto& source : sources)
                if (source.MoveParamSinkArgument && !source.BorrowedPointer)
                    source.DeferredSourceSlot = deferredConditionalCallMoveSlot_;
        };
        const bool uniquePointerDestination =
            (outerExpected.IsUnique && outerExpected.Pointer && !outerExpected.ElemPointer
                && !outerExpected.IsArrayView)
            || (compiler->IsCoreUniqueType(outerExpected.TypeName)
                && !outerExpected.Pointer && !outerExpected.IsArrayView
                && !compiler->IsInterfaceType(MangledGenericArgument(
                    *compiler, outerExpected.TypeName)));
        const bool uniqueInterfaceDestination = IsOwningUniqueInterfaceField(outerExpected);
        auto trackGlobalUniquePointerArm = [&](llvm::Value* value, llvm::Value* storage,
                                                const LLVMBackend::TypedValue& shape,
                                                bool movedPointerLikeDestination) {
            if ((!uniquePointerDestination && !movedPointerLikeDestination)
                || value == nullptr || storage == nullptr
                || !shape.hasSourceType || !shape.sourceType.get().IsUnique
                || !shape.sourceType.get().Pointer
                || (shape.isExplicitMove && !movedPointerLikeDestination)
                || !llvm::isa<llvm::GlobalVariable>(storage))
                return;
            LLVMBackend::NamedVariable source;
            source.Primary = value;
            source.Storage = storage;
            source.BaseType = value->getType();
            source.CallerName = compiler->FindVariableNameByStorage(storage);
            source.TypeAndValue = shape.sourceType;
            source.TypeAndValue.IsMove = false;
            source.IsOwning = true;
            compiler->RegisterUniqueFieldRead(value, storage, {}, source);
        };
        auto isFunctionValueDestination = [&](const LLVMBackend::TypeAndValue& destination) {
            if (!destination.Rare.get().FuncPtrReturnTypeName.empty()) return true;
            if (destination.Pointer) return false;
            const auto* encoded = compiler->GetEncodedClosureType(destination.TypeName);
            return encoded != nullptr && !encoded->Rare.get().FuncPtrReturnTypeName.empty();
        };
        const bool functionValueDestination = isFunctionValueDestination(outerExpected);
        auto parseFunctionDestinationConditionalArm = [&] (
                CFlatParser::ConditionalExpressionContext* arm,
                const LLVMBackend::TypeAndValue& destination) {
            if (isFunctionValueDestination(destination))
                if (auto* identifier = BareGenericFunctionValueIdentifierInExpression(arm))
                {
                    auto named = ParseIdentifier(identifier);
                    return TypedValueOfNamedOperand(named, arm);
                }
            if (auto* move = TopLevelMoveExpression(arm))
                return ParseTernaryMoveArm(move, arm);
            const ResultUse armUse = use == ResultUse::Discard && HoldsConditionalJoin(arm)
                ? ResultUse::Value : use;
            auto value = ParseConditionalExpression(arm, armUse);
            CarryNestedTernaryBorrow(compiler, value);
            if (isFunctionValueDestination(destination) && value.value != nullptr
                && value.value->getType()->isPointerTy()
                && compiler->IsNullFunctionSlotJoin(value.value))
                value.value = llvm::ConstantPointerNull::get(
                    llvm::cast<llvm::PointerType>(value.value->getType()));
            return value;
        };
        if (ctx->expression() != nullptr && ctx->conditionalExpression() != nullptr
            && IsGenericFunctionScalarDestination(compiler, outerExpected))
        {
            auto rejectGenericArm = [&](antlr4::tree::ParseTree* arm) {
                auto* identifier = BareGenericFunctionValueIdentifierInExpression(arm);
                if (identifier == nullptr) return false;
                const std::string name = identifier->getText();
                if (NamesVisibleVariable(compiler, name, identifier->parent)) return false;
                const std::string genericBase = compiler->ResolveGenericFunctionBase(name);
                if (!genericFunctionTemplates.count(genericBase)) return false;
                const std::string qualified = compiler->ResolveQualifiedName(name);
                if (compiler->GetFunction(name) != nullptr
                    || compiler->GetFunction(qualified) != nullptr)
                    return false;
                LogErrorContext(identifier, GenericFunctionScalarValueDiagnostic(compiler, name));
                return true;
            };
            if (rejectGenericArm(ctx->expression())
                || rejectGenericArm(ctx->conditionalExpression()))
                return {};
        }
        if (ctx->expression() != nullptr && ctx->conditionalExpression() != nullptr
            && !functionValueDestination
            && !IsGenericFunctionScalarDestination(compiler, outerExpected))
        {
            auto rejectUndeducedGenericArm = [&](antlr4::tree::ParseTree* arm) {
                auto* identifier = BareGenericFunctionValueIdentifierInExpression(arm);
                if (identifier == nullptr) return false;
                const std::string name = identifier->getText();
                if (LexicalLocalTypeShadowsValue(compiler, identifier, name)
                    || NamesVisibleVariable(compiler, name, identifier->parent))
                    return false;
                const std::string genericBase = compiler->ResolveGenericFunctionBase(name);
                if (!genericFunctionTemplates.count(genericBase)) return false;
                LogErrorContext(identifier, std::format(
                    "generic function '{}' needs a function-type destination to deduce T", name));
                return true;
            };
            if (rejectUndeducedGenericArm(ctx->expression())
                || rejectUndeducedGenericArm(ctx->conditionalExpression()))
                return {};
        }
        std::optional<OwnershipControlScope> nullCoalesceControlScope;
        const bool autoDeclTernary = std::exchange(autoDeclTernaryInit_, false);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType,
            ctx->children.size() == 1
                || (declExpectedType.Pointer && compiler->IsCxxRecord(declExpectedType.TypeName)));
        // A recorded arm source (an address-of, cast, element or `new`) decides the base when given.
        auto adjustCxxPointerArm = [&](llvm::Value*& value, const LLVMBackend::TypeAndValue& dest,
                                       const LLVMBackend::TypeAndValue* sourceOverride = nullptr) {
            if (value == nullptr || !dest.Pointer || !value->getType()->isPointerTy()
                || !compiler->IsCxxRecord(dest.TypeName)) return;
            if (compiler->builder->GetInsertBlock() == nullptr) return;
            auto source = sourceOverride != nullptr ? *sourceOverride : InferTernaryArmType(value);
            if (!source.Pointer || !compiler->IsCxxRecord(source.TypeName)) return;
            value = compiler->AdjustCxxPointerForStore(dest, source, value, "conditional expression");
        };
        auto carryCommonThinFunctionPointerType = [&](LLVMBackend::TypedValue& result,
                                                       const LLVMBackend::TypedValue& trueShape,
                                                       const LLVMBackend::TypedValue& falseShape,
                                                       llvm::Value* trueValue,
                                                       llvm::Value* falseValue) {
            auto sourceType = [&](const LLVMBackend::TypedValue& shape, llvm::Value* value) {
                auto type = shape.hasSourceType ? shape.sourceType.get() : InferTernaryArmType(value);
                if (shape.hasSourceType && shape.sourceType.get().Pointer
                    && !shape.sourceType.get().IsThinFnPtr()) return type;
                auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value);
                const auto* symbol = fn == nullptr ? nullptr : compiler->FindSymbolForFunction(fn);
                if (symbol == nullptr) return type;
                auto overloadSet = compiler->functionTable.find(symbol->SourceName);
                if (overloadSet == compiler->functionTable.end() || overloadSet->second.size() != 1)
                    return type;
                type = {};
                type.TypeName = "__c_fn_ptr";
                type.IsFunctionPointer = true;
                if (!symbol->ReturnType.TypeName.empty() || type.Rare.engaged())
                    type.Rare.mut().FuncPtrReturnTypeName = symbol->ReturnType.TypeName;
                type.FuncPtrReturnPointer = symbol->ReturnType.Pointer;
                type.FuncPtrVariadic = symbol->Variadic;
                type.FuncPtrReturnPointerDepth = symbol->ReturnType.PointerDepth;
                for (const auto& parameter : symbol->Parameters)
                {
                    LLVMBackend::TypeAndValue::FuncPtrParam fp;
                    fp.TypeName = parameter.TypeName;
                    fp.Pointer = parameter.Pointer;
                    fp.IsArrayView = parameter.IsArrayView;
                    fp.PointerDepth = parameter.ValuePointerDepth();
                    fp.IsMove = parameter.IsMove;
                    fp.IsRvalueRef = parameter.IsRvalueRef;
                    fp.ConstMask = parameter.FunctionParamConstMask();
                    fp.IsCxxRefToPointer = parameter.IsCxxRefToPointer;
                    if (fp.IsCxxRefToPointer && parameter.CxxConstRef())
                        fp.ConstMask |= static_cast<int64_t>(LLVMBackend::TypeAndValue::ConstBitAt(fp.PointerDepth));
                    fp.IsPointeeConst = (fp.ConstMask & 1) != 0;
                    fp.IsAlias = compiler->ParameterIsAliasByPointer(parameter);
                    if (symbol->IsCxx) fp.SetCxxReferentFromParameter(parameter);
                    type.Rare.mut().FuncPtrParams.push_back(std::move(fp));
                }
                return type;
            };
            auto left = sourceType(trueShape, trueValue);
            auto right = sourceType(falseShape, falseValue);
            auto hasRecordedConstMasks = [](const LLVMBackend::TypeAndValue& type) {
                return std::all_of(type.Rare.get().FuncPtrParams.begin(), type.Rare.get().FuncPtrParams.end(),
                    [](const auto& param) { return param.ConstMask >= 0; });
            };
            if (hasRecordedConstMasks(left) && hasRecordedConstMasks(right))
            {
                if (SameClosureSignature(left, right))
                {
                    result.sourceType = std::move(left);
                    result.sourceTypeName = result.sourceType.get().TypeName;
                    result.hasSourceType = true;
                }
                return;
            }
            std::string leftSpelling;
            std::string rightSpelling;
            if (compiler->CxxThinFunctionPointerSpelling(left, leftSpelling)
                && compiler->CxxThinFunctionPointerSpelling(right, rightSpelling)
                && leftSpelling == rightSpelling)
            {
                result.sourceType = std::move(left);
                result.sourceTypeName = result.sourceType.get().TypeName;
                result.hasSourceType = true;
            }
        };
        auto cxxPointerJoinDest = [&]() -> LLVMBackend::TypeAndValue {
            if (outerExpected.Pointer && compiler->IsCxxRecord(outerExpected.TypeName)
                && !inCallArgument_)
                return outerExpected;
            return {};
        };
        bool collapseLvalueArms = false;
        bool collapseLvalueSink = false;
        bool crossedCallArgument = false;
        for (auto* parent = ctx->parent; parent != nullptr; parent = parent->parent)
        {
            if (parent != ctorFieldArgument_
                && (RuleAs<CFlatParser::ArgumentNamedExpressionContext>(parent) != nullptr
                    || RuleAs<CFlatParser::ArgumentExpressionListContext>(parent) != nullptr))
            {
                if (ctorFieldArgument_ != nullptr && parent == ctorFieldArgument_->parent) continue;
                crossedCallArgument = true;
            }
            if (RuleAs<CFlatParser::InitializerContext>(parent) != nullptr)
            {
                collapseLvalueArms = !crossedCallArgument;
                break;
            }
            if (!crossedCallArgument)
                if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(parent);
                    HasAssignmentOperator(assignment))
                {
                    collapseLvalueSink = true;
                    break;
                }
        }
        auto* logicCtx = ctx->children.empty() ? nullptr : TreeAs<antlr4::ParserRuleContext>(ctx->children.front());

        if (ctx->QuestionQuestion())
        {
            auto isWholeJoinMove = [&]() {
                auto* node = static_cast<antlr4::tree::ParseTree*>(ctx);
                while (node != nullptr && node->parent != nullptr)
                {
                    auto* parent = node->parent;
                    if (RuleAs<CFlatParser::MoveExpressionContext>(parent) != nullptr)
                        return true;
                    if (parent->children.size() == 1
                        || (RuleAs<CFlatParser::PrimaryExpressionContext>(parent) != nullptr
                            && static_cast<CFlatParser::PrimaryExpressionContext*>(parent)->expression() == node))
                    {
                        node = parent;
                        continue;
                    }
                    if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(parent))
                    {
                        const bool coalesceOperand = conditional->QuestionQuestion() != nullptr
                            && (conditional->children.front() == node
                                || conditional->conditionalExpression() == node);
                        const bool ternaryResultArm = conditional->Question() != nullptr
                            && (conditional->expression() == node
                                || conditional->conditionalExpression() == node);
                        if (coalesceOperand || ternaryResultArm)
                        {
                            node = parent;
                            continue;
                        }
                    }
                    return false;
                }
                return false;
            };
            const bool wholeJoinIsMoved = isWholeJoinMove();
            const bool autoDeclarationDestination = collapseLvalueArms
                && [&]() {
                    for (auto* node = static_cast<antlr4::tree::ParseTree*>(ctx);
                        node != nullptr; node = node->parent)
                    {
                        auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node);
                        if (declaration == nullptr) continue;
                        auto* specifiers = declaration->declarationSpecifiers();
                        return specifiers != nullptr
                            && std::ranges::any_of(specifiers->declarationSpecifier(), [](auto* specifier) {
                                auto* typeSpecifier = specifier->typeSpecifier();
                                return typeSpecifier != nullptr && typeSpecifier->Auto() != nullptr;
                            });
                    }
                    return false;
                }();
            // `a ?? (b ?? g)` (and `a ?? b ?? g`): the inner join has no published destination, so it
            // takes the global-arm rule from the enclosing '??' it is a direct operand of.
            auto inheritsUniqueGlobalArms = [&]() {
                auto* node = static_cast<antlr4::tree::ParseTree*>(ctx);
                while (node != nullptr && node->parent != nullptr)
                {
                    auto* parent = node->parent;
                    if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(parent);
                        conditional != nullptr && conditional->QuestionQuestion() != nullptr
                        && (conditional->children.front() == node
                            || conditional->conditionalExpression() == node))
                        return std::ranges::find(uniqueGlobalArmJoins_, conditional)
                            != uniqueGlobalArmJoins_.end();
                    const bool parenthesized = RuleAs<CFlatParser::PrimaryExpressionContext>(parent)
                        != nullptr && static_cast<CFlatParser::PrimaryExpressionContext*>(parent)->expression() == node;
                    if (parent->children.size() != 1 && !parenthesized) return false;
                    node = parent;
                }
                return false;
            };
            // A whole `move` join into a `move T*` parameter is a sink: its owning global arm is nulled too.
            const bool moveSinkGlobalArms = inCallArgument_ && outerExpected.IsMove
                && outerExpected.Pointer && wholeJoinIsMoved;
            const bool movedRawPointerDestination = wholeJoinIsMoved
                && outerExpected.Pointer && !outerExpected.IsUnique
                && !outerExpected.IsArrayView && !outerExpected.IsInterface;
            const bool movedPointerLikeDestination = wholeJoinIsMoved
                && (autoDeclarationDestination
                    || movedRawPointerDestination);
            const bool uniqueGlobalArmDestination = uniquePointerDestination || moveSinkGlobalArms
                || movedRawPointerDestination || inheritsUniqueGlobalArms();
            // Only unique-destination joins lend their arm lowering to nested '??'. An `auto` move
            // does not: it would turn a nested struct join into a raw-pointer join it cannot consume.
            if (uniqueGlobalArmDestination) uniqueGlobalArmJoins_.push_back(ctx);
            struct UniqueGlobalArmJoinPop {
                std::vector<const antlr4::ParserRuleContext*>& joins;
                bool active;
                ~UniqueGlobalArmJoinPop() { if (active) joins.pop_back(); }
            } uniqueGlobalArmJoinPop{ uniqueGlobalArmJoins_, uniqueGlobalArmDestination };
            // Null-coalescing: lhs ?? rhs  ->  (lhs != null) ? lhs : rhs
            // Per-arm cast occurrence, exactly as ParseTernaryBranches scopes its two arms.
            llvm::Value* lhs = nullptr;
            LLVMBackend::TypedValue lhsTv;
            size_t lhsOcc = compiler->CurrentCastOccurrence();
            {
                LLVMBackend::CastOccurrenceScope armScope(compiler);
                lhsOcc = armScope.Id;
                lhsTv = ParseConditionOperand(ctx, ResultUse::Value);
                CarryNestedTernaryBorrow(compiler, lhsTv);
                lhs = lhsTv.value;
            }
            // Net: a '??' left operand must give a value to test (a void arm reaches here).
            if (!lhs || lhs->getType()->isVoidTy())
                LogErrorContext(ctx, "the left operand of '\?" "?' gives no value, so there is nothing to test for null");
            if (!ArmIsExplicitMove(logicCtx))
                if (auto value = TryParseCoalesceAsTernary(ctx, lhsTv, outerExpected, use, autoDeclTernary))
                    return *value;
            // A `move` arm is explicit by parse shape: mark its join source before the join is built.
            if (ArmIsExplicitMove(logicCtx))
                compiler->MarkUniqueFieldReadExplicitMove(lhs, lhsTv.receiverStorage,
                    compiler->builder->GetInsertBlock());
            auto pointerJoinDest = cxxPointerJoinDest();
            const auto lhsSource = InferTernaryArmType(lhsTv);
            adjustCxxPointerArm(lhs, pointerJoinDest,
                lhsTv.hasSourceType && lhsSource.Pointer ? &lhsSource : nullptr);
            const auto coalesceLeftExpected = InferTernaryArmType(lhsTv);
            const auto coalesceFunctionExpected = isFunctionValueDestination(
                coalesceLeftExpected) ? coalesceLeftExpected : outerExpected;
            const bool coalesceHasFunctionExpected = isFunctionValueDestination(
                coalesceFunctionExpected);
            llvm::Value* lhsStorage = lhsTv.receiverStorage;
            const bool lhsUniqueFieldRead = compiler->IsUniqueFieldReadValue(lhs);
            auto coalesceArmIsProvenBorrow = [&](const LLVMBackend::TypedValue& shape,
                                                  llvm::Value* value,
                                                  llvm::Value* storage) {
                if (value == nullptr || !value->getType()->isPointerTy()
                    || JoinArmIsProvablyNull(value)
                    || compiler->TernaryArmJoinsOwning(value, true))
                    return false;
                if (storage == nullptr) storage = shape.receiverStorage;
                if (!shape.hasSourceType || !shape.sourceType.get().Pointer
                    || shape.sourceType.get().IsUnique || shape.sourceType.get().IsArrayView)
                    return false;
                if (!shape.sourceFieldName.empty() && !shape.sourceIsElementAccess)
                    return true;
                const std::string sourceName = shape.sourceCallerName.empty()
                    ? shape.sourceType.get().VariableName : shape.sourceCallerName.get();
                if (!sourceName.empty() && compiler->IsFunctionParameter(sourceName)
                    && !compiler->IsVariableOwning(sourceName)
                    && !compiler->IsCxxRecord(shape.sourceType.get().TypeName))
                    return true;
                if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(storage))
                {
                    const std::string sourceName = shape.sourceCallerName.empty()
                        ? global->getName().str() : shape.sourceCallerName.get();
                    const auto globalNV = compiler->GetGlobalVariableNV(sourceName);
                    return globalNV.Storage == global && !globalNV.IsOwning
                        && !globalNV.IsNewAllocated;
                }
                const auto* local = compiler->FindVariableByStorage(storage);
                if (local == nullptr || local->IsOwning || local->IsNewAllocated
                    || local->IsOwningStruct || local->IsOwningString
                    || compiler->BorrowProofRetiredByRebind(*local))
                    return false;
                return (local->IsBorrowed && (!local->BorrowedOrigin.empty()
                            || !local->RareFields.get().BorrowedUniqueField.empty()))
                    || local->BorrowsOwningLocal
                    || ((local->IsAliasBorrow || local->TypeAndValue.IsAlias)
                        && !local->BorrowedOrigin.empty());
            };
            auto coalesceArmIsUnmovedUniqueField = [&](const LLVMBackend::TypedValue& shape,
                                                        llvm::Value* value,
                                                        llvm::Value* storage) {
                if (storage == nullptr) storage = shape.receiverStorage;
                return value != nullptr && value->getType()->isPointerTy()
                    && !shape.sourceIsElementAccess && !shape.isExplicitMove
                    && !compiler->IsMovedOutPtrValue(value)
                    && llvm::isa_and_nonnull<llvm::GetElementPtrInst>(storage)
                    && compiler->IsUniqueFieldReadValue(value);
            };
            auto clearUniqueFieldRead = [&](llvm::Value* value, llvm::Value* storage) {
                if (value == nullptr || storage == nullptr) return;
                if (value->getType()->isPointerTy())
                    compiler->builder->CreateStore(
                        llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(value->getType())),
                        storage);
                else if (value->getType()->isStructTy())
                    compiler->builder->CreateStore(
                        llvm::ConstantAggregateZero::get(value->getType()), storage);
            };

            llvm::Value* conditionValue = lhs;
            auto lhsType = InferTernaryArmType(lhs);
            if (!outerExpected.Pointer && compiler->IsCoreUniqueType(lhsType.TypeName))
            {
                LLVMBackend::NamedVariable uniqueValue;
                uniqueValue.Primary = lhs;
                uniqueValue.BaseType = lhs->getType();
                uniqueValue.TypeAndValue.TypeName = lhsType.TypeName;
                uniqueValue.TypeAndValue.VariableName.clear();
                if (lhsTv.isExplicitMove || ArmIsExplicitMove(logicCtx)) SpillMovedJoin(uniqueValue);
                if (auto* valid = compiler->CreateOverloadedFunctionCall("valid", { uniqueValue }))
                    conditionValue = valid;
            }

            // A move-interface return must release each unique<T> arm before the join is
            // materialized. Otherwise the wrapper dtors run at function exit and leave the
            // returned interface pointing at freed storage. Keep the join raw while the two
            // branch-local releases are emitted; the return path boxes it afterward.
            const bool movedUniquePointerReturn = wholeJoinIsMoved
                && compiler->currentFunctionReturnsOwned
                && compiler->currentFunctionReturnTV.Pointer
                && compiler->currentFunctionReturnTV.IsUnique
                && !compiler->currentFunctionReturnTV.ElemPointer;
            bool moveUniquePointerJoin = (compiler->currentFunctionReturnsOwned
                && compiler->currentFunctionReturnTV.IsInterface) || movedUniquePointerReturn;
            if (moveUniquePointerJoin)
            {
                auto* lhsStruct = llvm::dyn_cast<llvm::StructType>(lhs->getType());
                moveUniquePointerJoin = lhsStruct != nullptr && lhsStruct->hasName()
                    && compiler->IsCoreUniqueType(lhsStruct->getName().str());
                if (moveUniquePointerJoin)
                {
                    const auto& uniqueData = compiler->GetDataStructure(lhsStruct->getName().str());
                    moveUniquePointerJoin = std::ranges::any_of(uniqueData.StructFields,
                        [](const auto& field) { return field.VariableName == "_p"; });
                }
            }
            // An owning unique LOCAL or FIELD lhs joins as a raw pointer, like a '?:' arm; the
            // destination nulls its slot on the taken path only, a raw destination borrows it.
            // A unique struct value (not an interface) with a storage slot and no explicit move.
            auto ownedUniqueShape = [&](llvm::Value* value, llvm::Value* storage,
                                        const LLVMBackend::TypedValue& shape) {
                auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
                    value == nullptr ? nullptr : value->getType());
                if (st == nullptr || !st->hasName() || !compiler->IsCoreUniqueType(st->getName().str())
                    || storage == nullptr || shape.isExplicitMove)
                    return false;
                // An interface unique<I> keeps its struct shape (a named interface argument).
                return !compiler->IsInterfaceType(MangledGenericArgument(*compiler, st->getName().str()));
            };
            // Shared by both arms: a unique struct value whose storage is an owning local.
            auto owningUniqueLocal = [&](llvm::Value* value, llvm::Value* storage,
                                         const LLVMBackend::TypedValue& shape) {
                if (!ownedUniqueShape(value, storage, shape)) return false;
                const std::string localName = compiler->FindVariableNameByStorage(storage);
                const auto* local = compiler->FindVariableByStorage(storage);
                return local != nullptr && !localName.empty() && localName.find('.') == std::string::npos
                    && !local->IsBorrowed && !local->IsAliasBorrow && !local->TypeAndValue.IsAlias;
            };
            // An owning unique FIELD lhs (`o.p`) takes the same raw arm: only the taken path nulls it.
            // A field reached through a borrowed `this` keeps the struct join (T466 pins its sink).
            // A moved `auto` join whose lhs is itself a join ((gg ?? gh) ?? d) keeps the struct shape:
            // the inner join's result slot is no field owner, so it must not take the raw arm.
            const bool joinLhsOfAutoMove = autoDeclarationDestination && wholeJoinIsMoved
                && compiler->FindUniqueFieldReadJoin(lhs) != nullptr;
            const bool uniqueFieldJoin = !moveUniquePointerJoin && !joinLhsOfAutoMove && lhsUniqueFieldRead
                && !lhsTv.sourceRootIsBorrowedThisField && ownedUniqueShape(lhs, lhsStorage, lhsTv);
            const bool localUniqueJoin = !moveUniquePointerJoin && !lhsUniqueFieldRead
                && owningUniqueLocal(lhs, lhsStorage, lhsTv);
            const bool globalUniqueJoin = uniqueGlobalArmDestination && !lhsUniqueFieldRead
                && ownedUniqueShape(lhs, lhsStorage, lhsTv)
                && llvm::isa_and_nonnull<llvm::GlobalVariable>(lhsStorage);
            const bool rawUniqueJoin = uniqueFieldJoin || localUniqueJoin || globalUniqueJoin;
            llvm::Type* resultType = lhs->getType();
            if (moveUniquePointerJoin || rawUniqueJoin)
            {
                auto* lhsStruct = llvm::cast<llvm::StructType>(lhs->getType());
                const auto& uniqueData = compiler->GetDataStructure(lhsStruct->getName().str());
                for (const auto& field : uniqueData.StructFields)
                    if (field.VariableName == "_p")
                    {
                        if (auto* rawType = compiler->GetType(field)) resultType = rawType;
                        break;
                    }
            }
            auto* resultAlloca = compiler->CreateAlloca(resultType);
            LLVMBackend::MarkJoinTempSlot(resultAlloca);
            // An imported nontrivial C++ class join holds a copy or move of one arm: it is this
            // statement's temporary until an adopting consumer takes it.
            const auto* joinStruct = llvm::dyn_cast<llvm::StructType>(resultType);
            const bool cxxClassJoin = !moveUniquePointerJoin && !rawUniqueJoin && joinStruct != nullptr
                && joinStruct->hasName() && compiler->IsForeignNontrivialCxxClass(joinStruct->getName().str());
            // The join is live only once an arm has been copied in: an arm that throws must not
            // leave the unwinder destroying a raw slot. The flag is reset on every evaluation.
            llvm::AllocaInst* joinBuilt = nullptr;
            if (cxxClassJoin)
            {
                joinBuilt = compiler->CreateAlloca(compiler->builder->getInt1Ty());
                compiler->builder->CreateStore(compiler->builder->getFalse(), joinBuilt);
                compiler->RegisterOwnedStructTemp(resultAlloca, joinStruct->getName().str(), joinBuilt);
            }
            auto* rawCountAlloca = compiler->CreateAlloca(compiler->builder->getInt64Ty());
            TernaryArrayCountState lhsCount;
            TernaryArrayCountState rhsCount;

            auto* nullBlock = compiler->CreateBasicBlock("nullcoal_null");
            auto* notNullBlock = compiler->CreateBasicBlock("nullcoal_notnull");
            auto* resumeBlock = compiler->CreateBasicBlock("nullcoal_resume");
            // Hidden owner of a runtime fallback (LLVMBackend::NullCoalesceFallback); empty unless
            // the RHS is a bare `new` (or an inner '??' that owns one) and the LHS is not provably null.
            LLVMBackend::NullCoalesceFallback fallbackOwner;
            bool rhsOwnsFallback = false;
            auto coalesceLeft = CoalesceLeft::NoOwningReturn;   // see AdoptOwnedReturnAsFallback

            // A bare `new` LHS runs on both paths; ledger it here so the after-call cleanup frees it.
            if (inCallArgument_ && compiler->IsOwnedNewTemp(lhs))
                compiler->RegisterOwnedPtrTemp(lhs);
            {
                LLVMBackend::NullCoalesceTestScope nullCoalesceTest(compiler);
                compiler->CreateConditionJump(conditionValue, notNullBlock, nullBlock);
            }
            // insert point is now notNullBlock (lhs is not null)
            if (moveUniquePointerJoin)
            {
                auto* lhsStruct = llvm::dyn_cast<llvm::StructType>(lhs->getType());
                if (lhsStruct != nullptr && lhsStruct->hasName())
                {
                    LLVMBackend::NamedVariable receiver;
                    receiver.Primary = lhs;
                    receiver.Storage = lhsStorage;
                    receiver.BaseType = lhsStruct;
                    receiver.TypeAndValue.TypeName = lhsStruct->getName().str();
                    receiver.TypeAndValue.IsMove = true;
                    receiver.IsExplicitMove = true;
                    receiver.IsOwning = true;
                    LLVMBackend::TypeAndValue rawType;
                    rawType.TypeName = MangledGenericArgument(
                        *compiler, receiver.TypeAndValue.TypeName);
                    rawType.Pointer = true;
                    rawType.IsMove = true;
                    lhs = compiler->CreateCoreUniqueRawPointerCall(receiver, rawType);
                    lhsStorage = nullptr;
                }
            }
            if (rawUniqueJoin)
            {
                // Raw `get` arm: the destination's implicit move nulls the slot on this path. A field
                // arm keeps its read's null key, so a deref after the join is refused as maybe-moved.
                const std::string lhsNullKey = compiler->UniqueFieldReadNullKey(lhs);
                auto* lhsStruct = llvm::cast<llvm::StructType>(lhs->getType());
                LLVMBackend::NamedVariable receiver;
                receiver.Primary = lhs;
                receiver.Storage = lhsStorage;
                receiver.BaseType = lhsStruct;
                receiver.TypeAndValue.TypeName = lhsStruct->getName().str();
                LLVMBackend::TypeAndValue rawType;
                rawType.TypeName = MangledGenericArgument(*compiler, receiver.TypeAndValue.TypeName);
                rawType.Pointer = true;
                lhs = compiler->CreateCoreUniqueRawPointerCall(receiver, rawType);
                if (globalUniqueJoin)
                {
                    LLVMBackend::NamedVariable source;
                    source.Primary = lhs;
                    source.Storage = lhsStorage;
                    source.BaseType = lhs->getType();
                    source.CallerName = compiler->FindVariableNameByStorage(lhsStorage);
                    source.TypeAndValue.TypeName = rawType.TypeName;
                    source.TypeAndValue.Pointer = true;
                    source.TypeAndValue.IsUnique = true;
                    compiler->RegisterUniqueFieldRead(lhs, lhsStorage, lhsNullKey, source);
                }
                else
                    compiler->RegisterUniqueFieldRead(lhs, lhsStorage, lhsNullKey);
            }
            // A named-function LHS becomes its thin pointer before the join store (thin result only).
            if (resultAlloca->getAllocatedType()->isPointerTy())
                lhs = compiler->BareFunctionToThinValue(lhs, nullptr);
            if (!cxxClassJoin || !StoreCxxClassJoinArm(compiler, *compiler->builder, lhs, lhsStorage, lhsTv, resultAlloca))
                compiler->CreateAssignment(lhs, resultAlloca);
            if (joinBuilt != nullptr)
                compiler->builder->CreateStore(compiler->builder->getTrue(), joinBuilt);
            // Clear here only for an owning destination; borrowed results retain the field's owner.
            if (lhsUniqueFieldRead && !rawUniqueJoin
                && (uniquePointerDestination || uniqueInterfaceDestination || wholeJoinIsMoved))
                clearUniqueFieldRead(lhs, lhsStorage);
            lhsCount = GetTernaryArrayCountState(lhs, lhsStorage, lhsTv);
            compiler->builder->CreateStore(
                lhsCount.Available && lhsCount.Count != nullptr
                    ? compiler->Upconvert(lhsCount.Count, compiler->builder->getInt64Ty())
                    : compiler->builder->getInt64(-1),
                rawCountAlloca);
            auto* lhsBr = compiler->CreateJump(resumeBlock);
            // Numeric arms of a different type or sign join in a slot of the `?:` join type.
            llvm::Value* numericLhsValue = nullptr;
            llvm::Value* numericRhsValue = nullptr;
            LLVMBackend::TypeAndValue numericCommon;
            LLVMBackend::TypeAndValue numericLhsArm;
            LLVMBackend::TypeAndValue numericRhsArm;
            llvm::Type* numericType = nullptr;

            compiler->SwitchToBlock(nullBlock);
            nullCoalesceControlScope.emplace(compiler);
            llvm::Value* rhs = nullptr;
            // The right operand is an owning return, or a join that is one (`e ?? p ?? mk()`, null `p`).
            auto rhsCountedOwner = [&]() {
                return compiler->FindOwnedReturnEntry(rhs) != nullptr
                    || (compiler->IsOwnedNewTemp(rhs) && compiler->FindNullCoalesceJoin(rhs) != nullptr);
            };
            // A join with no destination (a call argument) carries the left arm's class when the right arm derives from it.
            std::string coalesceJoinClass;
            llvm::Value* rhsStorage = nullptr;
            LLVMBackend::TypedValue rhsShape;
            bool lhsAlias = compiler->IsAliasValue(lhs);
            bool rhsAlias = false;
            bool rhsCxxReferencePointer = false;
            bool lhsTempField = compiler->IsTempFieldValue(lhs);
            bool rhsTempField = false;
            bool rhsUniqueFieldRead = false;
            size_t rhsOcc = compiler->CurrentCastOccurrence();
            LLVMBackend::OwnedTempMark rhsMark = compiler->MarkOwnedTemps();
            bool rhsAddrIntoTemp = false;
            llvm::UncondBrInst* rhsBr = nullptr;
            try
            {
                BranchPostfixScope rhsPostfix(this);  // the RHS runs only when the LHS is null
                {
                    LLVMBackend::CastOccurrenceScope armScope(compiler);
                    rhsOcc = armScope.Id;
                    // Only a bare `default` rhs needs a published type; any other rhs keeps the
                    // withdrawn context, exactly as the '?:' arms do.
                    std::optional<DeclExpectedTypeScope> expectedScope;
                    if (IsDefaultOnlyExpression(ctx->conditionalExpression()))
                    {
                        auto rhsExpected = coalesceLeftExpected;
                        if (rhsExpected.TypeName.empty()) rhsExpected = outerExpected;
                        if (!rhsExpected.TypeName.empty())
                            expectedScope.emplace(&declExpectedType, rhsExpected,
                                isFunctionValueDestination(rhsExpected));
                    }
                    else if (coalesceHasFunctionExpected)
                        expectedScope.emplace(&declExpectedType, coalesceFunctionExpected, true);
                    auto rhsTv = parseFunctionDestinationConditionalArm(
                        ctx->conditionalExpression(), coalesceFunctionExpected);
                    rhsShape = rhsTv;
                    rhs = rhsTv.value;
                    rhsStorage = rhsTv.receiverStorage;
                    coalesceLeft = AdoptOwnedReturnAsFallback(lhsTv, lhs, lhsStorage, rhs);
                    // A discarded '??' keeps its right operand in Discard mode (its arm checks run),
                    // so a discarded '?:' gives no value: join a null of the left type, unread.
                    if (rhs == nullptr || rhs->getType()->isVoidTy())
                    {
                        if (use != ResultUse::Discard || lhs == nullptr || lhs->getType()->isVoidTy())
                            LogErrorContext(ctx, "the right operand of '\?" "?' gives no value, so there is nothing to join");
                        rhs = llvm::Constant::getNullValue(lhs->getType());
                        rhsShape = lhsTv;
                        rhsShape.hasSourceType = false;
                        rhsShape.isExplicitMove = false;
                        rhsStorage = nullptr;
                    }
                    if (ArmIsExplicitMove(ctx->conditionalExpression()))
                        compiler->MarkUniqueFieldReadExplicitMove(rhs, rhsStorage,
                            compiler->builder->GetInsertBlock());
                    // A unique left operand that is no lent slot fixes the join's type: the raw right
                    // operand is built as that owner in its own block.
                    // `u ?? nullptr` of an unmoved owner stays a borrow of `u`.
                    const bool leftHandedOver = ArmHandsUniqueOver(lhs, lhsTv.isExplicitMove);
                    if (auto* joinType = llvm::dyn_cast<llvm::StructType>(resultAlloca->getAllocatedType());
                        joinType != nullptr && joinType->hasName() && rhs->getType()->isPointerTy()
                        && (leftHandedOver || !llvm::isa<llvm::ConstantPointerNull>(rhs))
                        && (compiler->IsCoreUniqueType(joinType->getName().str())
                            || !compiler->CxxUniquePtrPointee(joinType->getName().str()).empty()))
                    {
                        const std::string uniqueType = joinType->getName().str();
                        if (!leftHandedOver || !ArmConvertsToUnique(rhs, false, uniqueType))
                            LogErrorContext(ctx, OwnedCoalesceArmDiagnostic(ctx, leftHandedOver, uniqueType, rhs));
                        rhs = ConvertArmToUnique(rhs, uniqueType);
                        rhsShape = LLVMBackend::TypedValue{ rhs };
                        rhsStorage = nullptr;
                    }
                    rhsCxxReferencePointer = LowerCxxReferenceJoinArmToPointer(compiler, rhs, rhsStorage,
                        rhsShape, coalesceLeftExpected, "null-coalescing expression");
                    auto lhsJoinType = InferTernaryArmType(lhsTv);
                    auto rhsJoinType = InferTernaryArmType(rhsShape);
                    const bool lhsNullArm = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(lhs)
                        || (lhsTv.hasSourceType && lhsTv.sourceType.get().IsCxxNullptrT);
                    const bool rhsNullArm = llvm::isa_and_nonnull<llvm::ConstantPointerNull>(rhs)
                        || (rhsShape.hasSourceType && rhsShape.sourceType.get().IsCxxNullptrT);
                    const bool voidDataDestination =
                        IsVoidDataPointerJoinDestination(compiler, &outerExpected);
                    const bool carriesCode = ConditionalArmCarriesCodeValue(compiler,
                            lhsJoinType, lhs, lhsOcc)
                        || ConditionalArmCarriesCodeValue(compiler, rhsJoinType, rhs, rhsOcc);
                    const bool explicitCast = carriesCode && IsJoinOperandOfExplicitCast(ctx);
                    const bool functionAndDataJoin = explicitCast && IsFunctionAndDataPointerJoin(
                        lhsJoinType, lhs, lhsOcc, rhsJoinType, rhs, rhsOcc, compiler);
                    const bool thinFunctionAndDataJoin = explicitCast && IsThinFunctionAndDataPointerJoin(
                        lhsJoinType, lhs, lhsOcc, rhsJoinType, rhs, rhsOcc, compiler);
                    if ((voidDataDestination && carriesCode) || thinFunctionAndDataJoin)
                    {
                        if (functionAndDataJoin && voidDataDestination)
                        {
                            LogErrorContext(ctx, std::format(
                                "the '{}' arms join a data pointer and a function pointer; cast the function-pointer arm to 'void*'",
                                "??"));
                        }
                        if (thinFunctionAndDataJoin)
                        {
                            LogErrorContext(ctx, FunctionAndDataPointerJoinDiagnostic("??",
                                lhsJoinType, lhs, lhsOcc, rhsJoinType, rhs, rhsOcc, compiler));
                        }
                        if (!explicitCast || !IsFunctionPointerOrNullJoin(
                                lhsJoinType, lhs, rhsJoinType, rhs, lhsNullArm, rhsNullArm))
                            LogErrorContext(ctx, compiler->DescribeCodeValueIntoData(
                                CodeValueDestSpelling(outerExpected), "initialize",
                                CodeValueCastAdvice(outerExpected)));
                    }
                    const std::string interfaceDestination =
                        TernaryInterfaceDestination(*compiler, outerExpected);
                    if (!lhsNullArm && !rhsNullArm
                        && !VoidPointerJoinIntoVoidDestination(compiler, lhsJoinType, rhsJoinType,
                            &outerExpected, inCallArgument_ && !callArgDestinationUnique_)
                        && UnrelatedPointerJoinTypes(compiler, lhsJoinType, rhsJoinType))
                    {
                        const std::string lhsClass = compiler->ResolveTypeAlias(lhsJoinType.TypeName);
                        const std::string rhsClass = compiler->ResolveTypeAlias(rhsJoinType.TypeName);
                        const bool shareInterface = ClassesShareInterface(lhsClass, rhsClass);
                        const bool canBox = !interfaceDestination.empty()
                            ? compiler->StructImplementsInterface(lhsClass, interfaceDestination)
                                && compiler->StructImplementsInterface(rhsClass, interfaceDestination)
                            : inCallArgument_ && shareInterface;
                        if (!canBox)
                        {
                            const bool deferToParent = IsNestedConditionalJoinArm(ctx)
                                && !outerExpected.Pointer && outerExpected.PointerDepth == 0
                                && !outerExpected.ElemPointer && shareInterface;
                            if (!deferToParent)
                                LogErrorContext(ctx, UnrelatedPointerJoinDiagnostic(
                                    compiler, lhsJoinType, rhsJoinType, "??"));
                        }
                    }
                    else if (!inCallArgument_
                             && (outerExpected.Pointer || outerExpected.PointerDepth > 0)
                             && interfaceDestination.empty())
                    {
                        auto isJoinValue = [&](llvm::Value* value) {
                            return llvm::isa_and_nonnull<llvm::PHINode>(value)
                                || llvm::isa_and_nonnull<llvm::SelectInst>(value)
                                || compiler->FindNullCoalesceJoin(value) != nullptr;
                        };
                        if (isJoinValue(lhs) || isJoinValue(rhs))
                        {
                            std::vector<std::string> leafClasses;
                            auto collect = [&](llvm::Value* value,
                                               const LLVMBackend::TypeAndValue& named) {
                                if (isJoinValue(value))
                                    return CollectJoinArmClasses(value, leafClasses);
                                if (llvm::isa_and_nonnull<llvm::ConstantPointerNull>(value))
                                    return true;
                                const std::string name =
                                    compiler->ResolveTypeAlias(named.TypeName);
                                if (!named.Pointer || named.PointerDepth > 1 || named.ElemPointer
                                    || !compiler->IsDataStructure(name))
                                    return false;
                                leafClasses.push_back(name);
                                return true;
                            };
                            if (collect(lhs, lhsJoinType) && collect(rhs, rhsJoinType))
                            {
                                std::vector<std::string> distinct;
                                for (const auto& cls : leafClasses)
                                    if (std::find(distinct.begin(), distinct.end(), cls)
                                        == distinct.end())
                                        distinct.push_back(cls);
                                if (distinct.size() >= 2
                                    && ClassesShareInterface(distinct[0], distinct[1]))
                                {
                                    auto pointerType = [](const std::string& cls) {
                                        return LLVMBackend::TypeAndValue{
                                            .TypeName = cls, .Pointer = true, .PointerDepth = 1 };
                                    };
                                    LogErrorContext(ctx, UnrelatedPointerJoinDiagnostic(
                                        compiler, pointerType(distinct[0]),
                                        pointerType(distinct[1]), "??"));
                                }
                            }
                        }
                    }
                    const auto rhsSource = InferTernaryArmType(rhsShape);
                    adjustCxxPointerArm(rhs, pointerJoinDest,
                        rhsShape.hasSourceType && rhsSource.Pointer ? &rhsSource : nullptr);
                    // A fixed array arm decays to a pointer to its element class (a call argument does the same).
                    const auto decayedArm = [](LLVMBackend::TypeAndValue arm) {
                        if (!arm.Pointer && arm.ConstArraySize > 0 && !arm.IsArrayView)
                        {
                            arm.Pointer = true;
                            arm.PointerDepth = 1;
                            arm.ElemPointer = false;
                        }
                        return arm;
                    };
                    const auto lhsCls = decayedArm(lhsSource);
                    const auto rhsCls = decayedArm(rhsSource);
                    // Without a destination (a call argument) a derived right arm joins as the left arm's class.
                    if (!pointerJoinDest.Pointer && lhsCls.Pointer && rhsCls.Pointer
                        && compiler->IsCxxRecord(lhsCls.TypeName) && compiler->IsCxxRecord(rhsCls.TypeName)
                        && (lhsCls.TypeName == rhsCls.TypeName
                            || compiler->IsCxxDerivedToBasePointer(rhsCls, lhsCls)))
                    {
                        if (lhsCls.TypeName != rhsCls.TypeName)
                            rhs = compiler->AdjustCxxPointerForStore(lhsCls, rhsCls, rhs,
                                "null-coalescing expression");
                        coalesceJoinClass = lhsCls.TypeName;
                    }
                    // A derived LEFT arm with no destination joins as the right arm's (base) class. The left
                    // was stored on its edge before the right arm was known: convert it again on that edge.
                    else if (!pointerJoinDest.Pointer && lhsCls.Pointer && rhsCls.Pointer
                        && compiler->IsCxxRecord(lhsCls.TypeName) && compiler->IsCxxRecord(rhsCls.TypeName)
                        && compiler->IsCxxDerivedToBasePointer(lhsCls, rhsCls))
                    {
                        llvm::IRBuilderBase::InsertPointGuard guard(*compiler->builder);
                        compiler->builder->SetInsertPoint(lhsBr);
                        lhs = compiler->AdjustCxxPointerForStore(rhsCls, lhsCls, lhs,
                            "null-coalescing expression");
                        compiler->builder->CreateStore(lhs, resultAlloca);
                        coalesceJoinClass = rhsCls.TypeName;
                    }
                    rhsUniqueFieldRead = compiler->IsUniqueFieldReadValue(rhs);
                    rhsAlias = !rhsCxxReferencePointer && compiler->IsAliasValue(rhs);
                    rhsTempField = compiler->IsTempFieldValue(rhs);
                }
                // An owning unique LOCAL rhs joins like the lhs local: its slot is a join source.
                const bool rhsOwnedLocal = !moveUniquePointerJoin && !rhsUniqueFieldRead
                    && owningUniqueLocal(rhs, rhsStorage, rhsShape);
                const bool rhsOwnedGlobal = uniqueGlobalArmDestination && !rhsUniqueFieldRead
                    && ownedUniqueShape(rhs, rhsStorage, rhsShape)
                    && llvm::isa_and_nonnull<llvm::GlobalVariable>(rhsStorage);
                // A raw-pointer coalesce result observes a desugared unique field on its RHS.
                if (rhs != nullptr && resultAlloca->getAllocatedType()->isPointerTy())
                {
                    auto* rhsStruct = llvm::dyn_cast<llvm::StructType>(rhs->getType());
                    if (rhsStruct != nullptr && rhsStruct->hasName()
                        && compiler->IsCoreUniqueType(rhsStruct->getName().str()))
                    {
                        const std::string rhsNullKey = compiler->UniqueFieldReadNullKey(rhs);
                        LLVMBackend::NamedVariable receiver;
                        receiver.Primary = rhs;
                        receiver.Storage = rhsStorage;
                        receiver.BaseType = rhs->getType();
                        receiver.TypeAndValue.TypeName = rhsStruct->getName().str();
                        receiver.TypeAndValue.IsMove = moveUniquePointerJoin;
                        receiver.IsExplicitMove = moveUniquePointerJoin;
                        receiver.IsOwning = moveUniquePointerJoin;
                        LLVMBackend::TypeAndValue rawType;
                        rawType.TypeName = MangledGenericArgument(
                            *compiler, receiver.TypeAndValue.TypeName);
                        rawType.Pointer = true;
                        rawType.IsMove = moveUniquePointerJoin;
                        rhs = compiler->CreateCoreUniqueRawPointerCall(receiver, rawType);
                        if (rhsTempField)
                            compiler->RegisterOwningTempUniqueField(rhs);
                        // The raw read keeps the field slot as its source, so the join records it and
                        // the destination's implicit move (not this join) nulls it when it is consumed.
                        if (rhsUniqueFieldRead || rhsOwnedLocal || rhsOwnedGlobal)
                        {
                            if (rhsOwnedGlobal)
                            {
                                LLVMBackend::NamedVariable source;
                                source.Primary = rhs;
                                source.Storage = rhsStorage;
                                source.BaseType = rhs->getType();
                                source.CallerName = compiler->FindVariableNameByStorage(rhsStorage);
                                source.TypeAndValue.TypeName = rawType.TypeName;
                                source.TypeAndValue.Pointer = true;
                                source.TypeAndValue.IsUnique = true;
                                compiler->RegisterUniqueFieldRead(
                                    rhs, rhsStorage, rhsNullKey, source);
                            }
                            else
                                compiler->RegisterUniqueFieldRead(rhs, rhsStorage, rhsNullKey);
                        }
                    }
                }
                // A struct join (a unique field lhs) keeps the struct rhs: its slot is still the source.
                else if (rhsOwnedLocal || rhsOwnedGlobal)
                    compiler->RegisterUniqueFieldRead(rhs, rhsStorage);
                // `nullcoal_null` does not dominate the resume block, so the end-of-statement flush
                // would skip its temps; mirror FinishTernaryArm and keep the yielded value. The
                // branch block does dominate the resume, so struct temps hoist there instead.
                // The join below is a load off a slot, which the address walk cannot follow.
                rhsAddrIntoTemp = compiler->AddressIntoStatementPtrTemp(rhs);
                if (!inCallArgument_ && !moveUniquePointerJoin && rhs != nullptr && lhs != nullptr
                    && resultAlloca->getAllocatedType()->isPointerTy()
                    && lhs->getType()->isPointerTy() && rhs->getType()->isPointerTy()
                    && !compiler->IsRawArrayResult(lhs)
                    && (!compiler->IsRawArrayResult(rhs) || rhsCountedOwner()))
                {
                    if (const auto* owned = compiler->FindOwnedNewTemp(rhs);
                        owned != nullptr && !JoinArmIsProvablyNull(lhs))
                    {
                        rhsOwnsFallback = true;
                        fallbackOwner.TypeName = owned->TypeName;
                        fallbackOwner.AllocAlign = owned->AllocAlign;
                        fallbackOwner.Slot = compiler->AllocaAtEntry(rhs->getType(), nullptr,
                                                                     "coalesce.fallback");
                        if (compiler->IsRawArrayResult(rhs))
                            fallbackOwner.CountSlot = compiler->AllocaAtEntry(
                                compiler->builder->getInt64Ty(), nullptr, "coalesce.fallback.count");
                    }
                    else if (const auto* inner = compiler->FindNullCoalesceJoin(rhs);
                             inner != nullptr && inner->Fallback.Slot != nullptr)
                        fallbackOwner = inner->Fallback;
                    if (fallbackOwner.Slot != nullptr)
                    {
                        // The LHS-taken path never runs the RHS, so the slot starts null on it.
                        llvm::IRBuilderBase::InsertPointGuard guard(*compiler->builder);
                        compiler->builder->SetInsertPoint(lhsBr);
                        compiler->builder->CreateStore(
                            llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(rhs->getType())),
                            fallbackOwner.Slot);
                    }
                }
                // Address-derived RHS temps hoist outside calls too (`(c ? (n ?? &(new T())->v) : p)`);
                // a bare `new` RHS is ledgered only in a call argument.
                compiler->HoistOwnedPtrTempsForAddress(rhsMark, rhs,
                                                       nullBlock->getSinglePredecessor(),
                                                       /*includeBareNew*/ inCallArgument_);
                compiler->FlushOwnedTempsSince(rhsMark, rhs, nullBlock->getSinglePredecessor());
                auto lhsSourceType = InferTernaryArmType(lhsTv);
                auto rhsSourceType = InferTernaryArmType(rhsShape);
                compiler->RejectImplicitIntegerPointeePointerConversion(
                    lhsSourceType, rhsSourceType);
                // Agreeing operands still have to fit a pointer destination (the `?:` twin above).
                if (!inCallArgument_ && (outerExpected.Pointer || outerExpected.PointerDepth > 0)
                    && !DeclExpectedTypeScope::explicitCast
                    && !compiler->IsImplicitUnrelatedStructPointeeConversion(lhsSourceType, rhsSourceType)
                    && !compiler->IsImplicitUnrelatedStructPointeeConversion(rhsSourceType, lhsSourceType))
                {
                    for (const auto* operand : { &lhsSourceType, &rhsSourceType })
                    {
                        if (compiler->IsImplicitUnrelatedStructPointeeConversion(
                                *operand, outerExpected, false, /*ownerTypes*/ true))
                        {
                            LogErrorContext(ctx, compiler->ImplicitIntegerPointeeConversionText(
                                *operand, outerExpected));
                            break;
                        }
                        // The `?:` twin above: a cross-class C++ `T**` operand is refused here.
                        if (LLVMBackend::ArrayDecayedPointer(*operand).ValuePointerDepth() >= 2
                            && compiler->RejectCxxClassPointerStore(
                                outerExpected, *operand, "conditional expression"))
                            break;
                    }
                }
                // Numeric arms take the `?:` common type; a type change widens each arm in its block.
                const auto isNumeric = [](llvm::Value* value) {
                    return value->getType()->isIntegerTy() || value->getType()->isFloatingPointTy();
                };
                if (isNumeric(lhs) && isNumeric(rhs))
                {
                    // The `?:` arm lookup (its `sourceType`): the shape's spelling keeps unsigned types.
                    auto armType = [&](const LLVMBackend::TypedValue& shape) {
                        if (shape.hasSourceType && !shape.sourceType.get().TypeName.empty())
                            return shape.sourceType.get();
                        if (!shape.sourceTypeName.empty())
                        {
                            LLVMBackend::TypeAndValue type;
                            type.TypeName = shape.sourceTypeName;
                            return type;
                        }
                        return InferTernaryArmType(shape.value);
                    };
                    numericLhsArm = armType(lhsTv);
                    numericRhsArm = armType(rhsShape);
                    // The `?:` declared-name rule: a named integer arm keeps its C type.
                    if (!inCxxCallArgument_)
                    {
                        ApplyNativeIntegerArmType(compiler, numericLhsArm, lhsTv, lhs, logicCtx,
                                                  rhsShape, ctx->conditionalExpression());
                        ApplyNativeIntegerArmType(compiler, numericRhsArm, rhsShape, rhs,
                                                  ctx->conditionalExpression(), lhsTv, logicCtx);
                    }
                    numericCommon = ConditionalArmCommonType(numericLhsArm, numericRhsArm);
                    numericType = numericCommon.TypeName.empty() ? nullptr : compiler->GetType(numericCommon);
                }
                // A data pointer beside a non-zero integer is no pointer join (the '?:' refusal text);
                // only the zero literal, nullptr and a provably null lhs stay legal.
                bool constantRhs = false;
                const bool integerArm = rhs != nullptr && (rhs->getType()->isIntegerTy()
                    // An array decays to a pointer value and keeps its element as sourceType: not a literal.
                    || (rhsShape.hasSourceType && !rhsShape.sourceType.get().Pointer
                        && rhsShape.sourceType.get().IsInteger() != -1
                        && rhsShape.sourceType.get().ConstArraySize == 0
                        && !(rhs->getType()->isPointerTy() && !llvm::isa<llvm::Constant>(rhs)))
                    || (IsSingleConstantOperand(ctx->conditionalExpression(), constantRhs)
                        && constantRhs));
                const bool zeroArm = rhs != nullptr && llvm::isa<llvm::Constant>(rhs)
                    && llvm::cast<llvm::Constant>(rhs)->isNullValue();
                if (lhs != nullptr && lhs->getType()->isPointerTy() && integerArm && !zeroArm
                    && !llvm::isa<llvm::ConstantPointerNull>(lhs))
                {
                    const int bits = rhs->getType()->isIntegerTy()
                        ? (int)rhs->getType()->getIntegerBitWidth() : rhsShape.sourceType.get().IsInteger();
                    LogErrorContext(ctx, std::format(
                        "ternary branches have incompatible types '{}' and '{}'", "pointer",
                        "i" + std::to_string(bits)));
                }
                // A discarded '??' must not drop an owning arm: the bare-call refusal, for an owned
                // return or a `new` (either arm).
                if (use == ResultUse::Discard)
                    for (llvm::Value* arm : { lhs, rhs })
                    {
                        std::string owner;
                        if (arm != nullptr && arm->getType()->isPointerTy())
                        {
                            if (const std::string* fn = compiler->FindOwnedReturnTemp(arm))
                                owner = *fn;
                            else if (compiler->FindOwnedNewTemp(arm) != nullptr)
                                owner = "new";
                        }
                        if (!owner.empty())
                            LogErrorContext(ctx, std::format(
                                "owning return value of '{}' must not be discarded; bind it, move it, "
                                "delete it, pass it on, or discard it explicitly with '_ ='", owner));
                    }
                if (numericType != nullptr)
                {
                    // Each arm widens in its own block; the resume block joins them with a PHI.
                    const bool lhsUnsignedArm = numericLhsArm.IsUnsignedInteger() != -1;
                    const bool rhsUnsignedArm = numericRhsArm.IsUnsignedInteger() != -1;
                    {
                        llvm::IRBuilderBase::InsertPointGuard guard(*compiler->builder);
                        compiler->builder->SetInsertPoint(lhsBr);
                        numericLhsValue = compiler->Upconvert(lhs, numericType, lhsUnsignedArm);
                    }
                    numericRhsValue = compiler->Upconvert(rhs, numericType, rhsUnsignedArm);
                }
                else
                {
                    if (resultAlloca->getAllocatedType()->isPointerTy())
                        rhs = compiler->BareFunctionToThinValue(rhs, nullptr);
                    if (!cxxClassJoin || !StoreCxxClassJoinArm(compiler, *compiler->builder, rhs, rhsStorage, rhsShape, resultAlloca))
                        compiler->CreateAssignment(rhs, resultAlloca);
                    if (joinBuilt != nullptr)
                        compiler->builder->CreateStore(compiler->builder->getTrue(), joinBuilt);
                }
                if (rhsOwnsFallback)
                    compiler->builder->CreateStore(rhs, fallbackOwner.Slot);
                rhsCount = GetTernaryArrayCountState(rhs, rhsStorage, rhsShape);
                compiler->builder->CreateStore(
                    rhsCount.Available && rhsCount.Count != nullptr
                        ? compiler->Upconvert(rhsCount.Count, compiler->builder->getInt64Ty())
                        : compiler->builder->getInt64(-1),
                    rawCountAlloca);
                if (rhsOwnsFallback && fallbackOwner.CountSlot != nullptr)
                    compiler->builder->CreateStore(
                        compiler->builder->CreateLoad(compiler->builder->getInt64Ty(), rawCountAlloca),
                        fallbackOwner.CountSlot);
                rhsPostfix.Flush();
                rhsBr = compiler->CreateJump(resumeBlock);
            }
            catch (...)
            {
                // expect_error continues after LogError throws, so every arm opened above must
                // be closed before the error propagates to its recovery path.
                if (compiler->IsInsertBlockLive()) compiler->builder->CreateBr(resumeBlock);
                for (auto* block : { nullBlock, notNullBlock })
                {
                    if (cflat_llvm::GetTerminatorOrNull(block) == nullptr)
                    {
                        compiler->SwitchToBlock(block);
                        compiler->builder->CreateBr(resumeBlock);
                    }
                }
                compiler->SwitchToBlock(resumeBlock);
                compiler->DiscardOwnedTempsSince(rhsMark);
                throw;
            }

            nullCoalesceControlScope.reset();
            compiler->SwitchToBlock(resumeBlock);
            llvm::Value* joined = nullptr;
            if (numericType != nullptr)
            {
                auto* numericJoin = compiler->builder->CreatePHI(numericType, 2, "coalesce.num");
                numericJoin->addIncoming(numericLhsValue, lhsBr->getParent());
                numericJoin->addIncoming(numericRhsValue, rhsBr->getParent());
                joined = numericJoin;
            }
            else
                joined = compiler->CreateLoad(resultAlloca);
            // A C++ reference result is an alias value, but as one arm of a '??' it is only a
            // borrowed pointer: `p ?? &cell()` joins to a plain pointer unless a cflat alias joins.
            const bool joinAlias = (lhsAlias && rhsAlias)
                || (lhsAlias && !compiler->IsCxxReferenceAliasArm(lhs))
                || (rhsAlias && !compiler->IsCxxReferenceAliasArm(rhs));
            if (rhsAddrIntoTemp || compiler->AddressIntoStatementPtrTemp(lhs))
                compiler->RegisterAddressIntoTempValue(joined);
            if (joined != nullptr && pointerJoinDest.Pointer)
                compiler->RegisterValueElementTypeName(joined, pointerJoinDest.TypeName);
            else if (joined != nullptr && !coalesceJoinClass.empty() && joined->getType()->isPointerTy())
                compiler->RegisterValueElementTypeName(joined, coalesceJoinClass);
            if (joinAlias) compiler->RegisterAliasValue(joined);
            if (lhsTempField || rhsTempField) compiler->RegisterTempFieldValue(joined);
            // A '??' joins two views exactly as '?:' does, and the join is a plain load off a
            // slot - so name its element here or every binding door takes the unnamed escape.
            PropagateTernaryViewElement(ctx, lhs, lhsStorage, rhs, rhsStorage, joined, true);
            // Ledger the arms for the interface-boxing path: this joins through a SLOT, so the
            // result is a plain load and the arms are unrecoverable from the IR afterwards.
            if (joined != nullptr && lhsBr != nullptr && rhsBr != nullptr
                && rhs != nullptr && joined->getType()->isPointerTy()
                && lhs->getType()->isPointerTy() && rhs->getType()->isPointerTy())
            {
                if (uniquePointerDestination && !inCallArgument_
                    && ArmIsExplicitMove(logicCtx))
                {
                    const bool provenBorrow = coalesceArmIsProvenBorrow(lhsTv, lhs, lhsStorage)
                        || coalesceArmIsProvenBorrow(rhsShape, rhs, rhsStorage);
                    if (provenBorrow)
                        RejectMixedOwnershipPointerTernaryJoin(lhs, rhs, joined,
                            lhsStorage, rhsStorage, logicCtx, ctx->conditionalExpression(), ctx,
                            nullptr, true, true);
                }
                compiler->RegisterNullCoalesceJoin(
                    joined, { { lhs, lhsBr->getParent(),
                                    coalesceLeft == CoalesceLeft::Unowned || coalesceArmIsProvenBorrow(lhsTv, lhs, lhsStorage),
                                    coalesceArmIsUnmovedUniqueField(lhsTv, lhs, lhsStorage) },
                              { rhs, rhsBr->getParent(),
                                    coalesceArmIsProvenBorrow(rhsShape, rhs, rhsStorage),
                                    coalesceArmIsUnmovedUniqueField(rhsShape, rhs, rhsStorage) } });
                compiler->AttachNullCoalesceFallback(joined, fallbackOwner);
                if (coalesceLeft == CoalesceLeft::Owned || coalesceLeft == CoalesceLeft::OwningLocal)
                    compiler->MarkCoalesceArmsOwned(joined, coalesceLeft == CoalesceLeft::OwningLocal);
                if (!inCallArgument_ && JoinArmIsProvablyNull(lhs)
                    && compiler->IsOwnedNewTemp(rhs))
                {
                    compiler->PropagateOwnedNewTemp(rhs, joined);
                    // An owning return may be an array: its count crosses the join with it.
                    if (compiler->IsRawArrayResult(rhs) && rhsCountedOwner())
                        compiler->RegisterRawArrayResult(joined,
                            compiler->builder->CreateLoad(compiler->builder->getInt64Ty(), rawCountAlloca),
                            compiler->FindRawArrayResult(rhs)->AllocAlign);
                }
                compiler->PropagateBondedValue(lhs, rhs, joined);
                compiler->RegisterJoinArmCastOccurrence(joined, 0, lhsOcc);
                compiler->RegisterJoinArmCastOccurrence(joined, 1, rhsOcc);
                trackGlobalUniquePointerArm(lhs, lhsStorage, lhsTv, movedPointerLikeDestination);
                trackGlobalUniquePointerArm(rhs, rhsStorage, rhsShape, movedPointerLikeDestination);
                compiler->PropagateUniqueFieldRead(lhs, rhs, joined);
                bool rawJoin = (compiler->IsRawArrayResult(lhs)
                        || compiler->IsRawArrayResult(rhs))
                    && compiler->TernaryArmJoinsOwning(lhs)
                    && compiler->TernaryArmJoinsOwning(rhs);
                auto lhsJoinType = InferTernaryArmType(lhsTv);
                auto rhsJoinType = InferTernaryArmType(rhsShape);
                auto isNullArm = [](llvm::Value* value,
                                    const LLVMBackend::TypedValue& shape) {
                    auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
                    return (constant != nullptr && constant->isNullValue())
                        || (shape.hasSourceType && shape.sourceType.get().IsCxxNullptrT);
                };
                const bool viewArrayJoin = resultAlloca->getAllocatedType()->isPointerTy()
                    && ((lhsJoinType.IsArrayView
                            && (rhsJoinType.IsArrayView || isNullArm(rhs, rhsShape)))
                        || (rhsJoinType.IsArrayView && isNullArm(lhs, lhsTv)));
                if (rawJoin || viewArrayJoin)
                {
                    auto allocAlignOf = [&](llvm::Value* value) {
                        if (const auto* raw = compiler->FindRawArrayResult(value))
                            return raw->AllocAlign;
                        if (const auto* scalar = compiler->FindOwnedNewTemp(value))
                            return scalar->AllocAlign;
                        return uint64_t{0};
                    };
                    uint64_t lhsAlign = allocAlignOf(lhs);
                    uint64_t rhsAlign = allocAlignOf(rhs);
                    bool lhsIsNull = isNullArm(lhs, lhsTv);
                    if (rawJoin && !lhsIsNull && lhsAlign != rhsAlign)
                        LogErrorContext(ctx, "cannot join owning pointer allocations with different "
                            "alignment; use the same 'alignas' on every allocating arm");
                    if (viewArrayJoin)
                    {
                        std::vector<size_t> countSources = lhsCount.SourceParams;
                        for (size_t index : rhsCount.SourceParams)
                            if (std::find(countSources.begin(), countSources.end(), index)
                                == countSources.end())
                                countSources.push_back(index);
                        compiler->RegisterRawArrayResult(joined,
                            compiler->builder->CreateLoad(compiler->builder->getInt64Ty(),
                                rawCountAlloca, "raw_array_count_join"),
                            lhsIsNull ? rhsAlign : lhsAlign, false, nullptr, true,
                            lhsCount.Known && rhsCount.Known, std::move(countSources));
                    }
                    if (rawJoin)
                    {
                        compiler->RegisterRawArrayResult(
                            joined, compiler->builder->CreateLoad(
                                compiler->builder->getInt64Ty(), rawCountAlloca,
                                "raw_array_count_join"),
                            lhsIsNull ? rhsAlign : lhsAlign);
                        compiler->PropagateTernaryOwnership(
                            lhs, rhs, joined, uniquePointerDestination);
                    }
                }
            }
            // A blessed unique<X> join is a one-slot STRUCT, so the pointer-shaped ledgering
            // above skips it. Its arms are just as unrecoverable from the IR, and the
            // owning-temp-field escape guards read this ledger.
            else if (joined != nullptr && lhs != nullptr && rhs != nullptr
                     && lhsBr != nullptr && rhsBr != nullptr
                     && joined->getType() == lhs->getType())
            {
                auto* st = llvm::dyn_cast<llvm::StructType>(joined->getType());
                if (st != nullptr && st->hasName()
                    && compiler->IsCoreUniqueType(st->getName().str()))
                {
                    // An `auto` move joins the arms as unique structs: a global unique arm is a join
                    // source here too, or its slot is never nulled (the pointer branch does this).
                    auto trackGlobalUniqueStructArm = [&](llvm::Value* value, llvm::Value* storage) {
                        auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(storage);
                        auto* slotType = global != nullptr
                            ? llvm::dyn_cast<llvm::StructType>(global->getValueType()) : nullptr;
                        if (value == nullptr || slotType == nullptr || !slotType->hasName()
                            || !compiler->IsCoreUniqueType(slotType->getName().str())) return;
                        LLVMBackend::NamedVariable source;
                        source.Primary = value;
                        source.Storage = storage;
                        source.BaseType = value->getType();
                        source.CallerName = compiler->FindVariableNameByStorage(storage);
                        source.TypeAndValue.IsUnique = true;
                        source.TypeAndValue.Pointer = true;
                        source.IsOwning = true;
                        compiler->RegisterUniqueFieldRead(value, storage, {}, source);
                    };
                    if (movedPointerLikeDestination)
                    {
                        trackGlobalUniqueStructArm(lhs, lhsStorage);
                        trackGlobalUniqueStructArm(rhs, rhsStorage);
                    }
                    compiler->RegisterNullCoalesceJoin(
                        joined, { { lhs, lhsBr->getParent(),
                                        coalesceArmIsProvenBorrow(lhsTv, lhs, lhsStorage),
                                        coalesceArmIsUnmovedUniqueField(lhsTv, lhs, lhsStorage) },
                                  { rhs, rhsBr->getParent(),
                                        coalesceArmIsProvenBorrow(rhsShape, rhs, rhsStorage),
                                        coalesceArmIsUnmovedUniqueField(rhsShape, rhs, rhsStorage) } });
                    compiler->PropagateUniqueFieldRead(lhs, rhs, joined);
                    // Both operands hand their owner over, so the join is one fresh owner, as for '?:'.
                    if (ArmHandsUniqueOver(lhs, lhsTv.isExplicitMove)
                        && (ArmHandsUniqueOver(rhs, rhsShape.isExplicitMove)
                            || llvm::isa<llvm::ConstantAggregateZero>(rhs)))
                    {
                        AdoptHeldJoinArms(lhs);
                        AdoptHeldJoinArms(rhs);
                        if (lhsTv.isExplicitMove) compiler->RegisterMovedOutPtrValue(lhs);
                        if (rhsShape.isExplicitMove) compiler->RegisterMovedOutPtrValue(rhs);
                        compiler->PropagateTernaryOwnership(lhs, rhs, joined);
                        const auto& returned = compiler->currentFunctionReturnTV;
                        const std::string owner = llvm::cast<llvm::StructType>(joined->getType())->getName().str();
                        const bool interfaceReceiver = IsParenMemberReceiver(ctx)
                            && compiler->IsInterfaceType(MangledGenericArgument(*compiler, owner));
                        // Like a call result, a use that only borrows the join releases it. An operator, a test,
                        // a `?.` or an interface receiver releases no call result: a temporary holds the join.
                        if (interfaceReceiver || IsEqualityOperand(ctx) || IsConditionOperand(ctx)
                            || IsParenGuardedReceiver(ctx))
                        {
                            HoldJoinedOwner(joined);
                        }
                        // A plain `T*` return takes the raw pointer out of the join and frees nothing.
                        else if (use != ResultUse::ReturnOperand || !returned.Pointer || returned.IsMove)
                            compiler->nullConditionalTempResults_.push_back(joined);
                    }
                }
            }
            LLVMBackend::TypedValue result{ joined, numericCommon.IsUnsignedInteger() != -1 };
            // The call machinery adopts a registered prvalue temp by value (as for a `?:` join).
            if (cxxClassJoin && joined != nullptr)
            {
                result.receiverStorage = resultAlloca;
                compiler->lastCxxRetTemp_ = resultAlloca;
                compiler->lastCxxRetValue_ = joined;
            }
            if (numericType != nullptr)
            {
                result.sourceType = numericCommon;
                result.sourceTypeName = numericCommon.TypeName;
                result.hasSourceType = true;
            }
            JoinElementBorrow(compiler, result, lhsTv, rhsShape);
            JoinConditionalViewFieldBorrow(result, lhsTv, rhsShape);
            // Both arms named one raw pointer shape: the '??' join carries it like a '?:' join.
            JoinTernaryPointerShape(result, lhsTv, rhsShape,
                                    inCallArgument_ || inCxxCallArgument_, false);
            // `q ?? e` is `q ? q : e` (clang): a prvalue when the fallback is one (a new, a call),
            // an lvalue when both arms are lvalues. Overload choice follows it: T*&& over T* const&.
            if ((rhsShape.isRvalue || IsExplicitValueCastArmNode(ctx->conditionalExpression()))
                && joined != nullptr && joined->getType()->isPointerTy())
                result.isRvalue = true;
            JoinTernaryClassPointee(result, lhsTv, rhsShape);
            // A '??' with no destination joins as one class pointer at depth 1 (coalesceJoinClass). Name that
            // pointee on the join, or a call argument reads it with an unknown depth and skips the T*&& slot.
            if (!coalesceJoinClass.empty() && !result.hasSourceType && result.pointerDepth == 1
                && result.value != nullptr && result.value->getType()->isPointerTy())
                result.sourceTypeName = coalesceJoinClass;
            bool joinedIsCoreUniqueStruct = false;
            if (joined != nullptr)
                if (auto* st = llvm::dyn_cast<llvm::StructType>(joined->getType());
                    st != nullptr && st->hasName())
                    joinedIsCoreUniqueStruct = compiler->IsCoreUniqueType(st->getName().str());
            if (inCallArgument_ && joined != nullptr
                && (joined->getType()->isPointerTy() || joinedIsCoreUniqueStruct)
                && lhsBr != nullptr && rhsBr != nullptr)
            {
                auto collectMoveSinkArm = [&](const LLVMBackend::TypedValue& shape,
                                               llvm::Value* value, llvm::Value* storage,
                                               llvm::BasicBlock* armBlock) {
                    auto markThisSources = [&](size_t first) {
                        if (!shape.sourceRootIsBorrowedThisField || shape.isExplicitMove) return;
                        // Only an owning arm (unique / owning value) is a this-field consume (T447).
                        const auto& armType = shape.sourceType.get();
                        if (!shape.hasSourceType || !(armType.IsUnique || compiler->IsCoreUniqueType(armType.TypeName)
                                || (!armType.Pointer && compiler->IsOwningValueType(armType.TypeName))))
                            return;
                        for (size_t i = first; i < result.conditionalMoveSources.size(); ++i)
                        {
                            result.conditionalMoveSources[i].RootIsBorrowedThisField = true;
                            result.conditionalMoveSources[i].ThisFieldPath = shape.sourceThisFieldPath;
                        }
                    };
                    // An explicit move of a borrowed argument is still a borrow for a sink;
                    // classify that leaf before forwarding any move-source ledger.
                    if (shape.isExplicitMove && CollectBorrowedPointerArm(shape, value, storage,
                            armBlock, result.conditionalMoveSources.mut()))
                        return;
                    if (!shape.conditionalMoveSources.empty())
                    {
                        auto& sources = result.conditionalMoveSources.mut();
                        sources.insert(sources.end(),
                            shape.conditionalMoveSources.begin(), shape.conditionalMoveSources.end());
                        return;
                    }
                    if (CollectRangeElementArm(shape, value, storage, armBlock,
                            result.conditionalMoveSources.mut()))
                        return;
                    size_t firstThisSource = result.conditionalMoveSources.size();
                    if (CollectBorrowedPointerArm(shape, value, storage, armBlock,
                            result.conditionalMoveSources.mut())
                        || CollectOwningLocalPointerArm(shape, value, storage, armBlock, nullptr,
                            result.conditionalMoveSources.mut()))
                    {
                        markThisSources(firstThisSource);
                        return;
                    }
                    // A unique field arm is a join source below (FindUniqueFieldReadJoin), with its null key.
                    if (value == nullptr || storage == nullptr || !value->getType()->isPointerTy()
                        || compiler->IsUniqueFieldReadValue(value)
                        || (shape.sourceFieldName.empty() && !shape.sourceRootIsBorrowedThisField)
                        || shape.sourceIsElementAccess)
                        return;
                    auto* fieldAddr = llvm::dyn_cast<llvm::GetElementPtrInst>(storage);
                    if (fieldAddr == nullptr || !compiler->IsOwningFieldAddress(fieldAddr)) return;
                    std::string sourceName = shape.sourceCallerName.get();
                    if (sourceName.empty()) sourceName = compiler->FindVariableNameByStorage(storage);
                    result.conditionalMoveSources.push_back({ storage, value->getType(), armBlock,
                        sourceName, shape.sourceFieldName, false });
                    result.conditionalMoveSources.back().MoveParamSinkArgument = true;
                    result.conditionalMoveSources.back().IsExplicitMove = shape.isExplicitMove;
                    markThisSources(result.conditionalMoveSources.size() - 1);
                };
                collectMoveSinkArm(lhsTv, lhs, lhsStorage, lhsBr->getParent());
                collectMoveSinkArm(rhsShape, rhs, rhsStorage, rhsBr->getParent());
                // The `??` join ledger retains local field arms whose raw-pointer source shape
                // was lost while lowering the coalesce value.
                if (const auto* fieldJoin = compiler->FindUniqueFieldReadJoin(joined))
                    for (const auto& source : fieldJoin->Sources)
                    {
                        // Pointer / `this` roots carry no NullKey: still clear the arm at run time.
                        if (source.Storage == nullptr || source.Block == nullptr) continue;
                        auto existing = std::find_if(result.conditionalMoveSources.begin(),
                            result.conditionalMoveSources.end(), [&](const auto& moveSource) {
                                return moveSource.Storage == source.Storage;
                            });
                        if (existing != result.conditionalMoveSources.end())
                        {
                            if (!existing->BorrowedPointer)
                            {
                                existing->MoveParamSinkArgument = true;
                                existing->NullKey = source.NullKey;
                            }
                            continue;
                        }
                        result.conditionalMoveSources.push_back({});
                        auto& moveSource = result.conditionalMoveSources.back();
                        moveSource.Storage = source.Storage;
                        moveSource.ValueType = joined->getType();
                        moveSource.ArmBlock = source.Block;
                        moveSource.MoveParamSinkArgument = true;
                        moveSource.NullKey = source.NullKey;
                    }
            }
            deferConditionalCallMoveSources(result.conditionalMoveSources);
            result.isAlias = joinAlias;
            return result;
        }

        // Claim the declaration destination before parsing the condition. A parenthesized
        // ternary in the condition recursively enters here and must not steal the outer slot.
        // Only a real `?:` claims it: a plain operand (a parenthesized arm `a ? X : (b ? Y : Z)`)
        // passes the slot on to the ternary inside it.
        const bool claimsCxxTernaryDecl = ctx->Question() != nullptr;
        // A nested `?:` arm also builds the slot, for a by-value or `const T&` parameter (MIXRES).
        const bool nestedCallTernaryArm = claimsCxxTernaryDecl && inCallArgument_
            && (ArmTernaryThroughParens(ctx->expression()) != nullptr
                || ArmTernaryThroughParens(ctx->conditionalExpression()) != nullptr);
        // TERNARY: a `move` / class-temporary-subobject arm is an xvalue the parameter slot builds like a
        // declaration; two xvalue arms bind a `const T&` directly, so only a mixed pair claims there.
        const PrvalueJoinTest prvalueCallJoin = [this](CFlatParser::ConditionalExpressionContext* join) {
            return CallLeafJoinIsPrvalue(join);
        };
        const bool xvalueClassArm = claimsCxxTernaryDecl && inCallArgument_
            && IsClassXvalueArmPair(ctx->expression(), ctx->conditionalExpression(), &prvalueCallJoin);
        const bool trueXvalueArm = xvalueClassArm
            && ClassXvalueArmShape(ctx->expression(), &prvalueCallJoin) > 0;
        const bool falseXvalueArm = xvalueClassArm
            && ClassXvalueArmShape(ctx->conditionalExpression(), &prvalueCallJoin) > 0;
        // TERNARY2: a `T&&` parameter binds the same prvalue join temp (`rref(k ? move a : mk(5))`).
        const bool constRefNestedCallTernary = (nestedCallTernaryArm || trueXvalueArm != falseXvalueArm)
            && ((outerExpected.IsCxxRef() && outerExpected.CxxConstRef() && !outerExpected.IsRvalueRef)
                || (outerExpected.IsRvalueRef && outerExpected.Pointer && !outerExpected.IsAlias))
            && outerExpected.CxxReferentLevel() == 0
            && compiler->IsForeignNontrivialCxxClass(outerExpected.TypeName)
            && IsWholeCxxCallArgumentShape(ctx, outerExpected);
        // A generic CFlat callee has no parameter class before deduction: claim the slot for
        // the mixed join's C++ prvalue class, typed from the leaves like clang's join type.
        const std::string nestedJoinClass = nestedCallTernaryArm && !inCxxCallArgument_
                && outerExpected.TypeName.empty() && !outerExpected.Pointer
                && !outerExpected.IsFunctionPointer
                && compiler->pendingCxxTernaryDeclDest_ == nullptr
                && IsWholeCxxCallArgumentShape(ctx, outerExpected)
            ? UnevaluatedMixedCxxJoinClass(ctx) : std::string();
        const std::string& cxxCallClaimType = nestedJoinClass.empty()
            ? outerExpected.TypeName : nestedJoinClass;
        // MVMIX: a `?:` whose leaves are all one C++ class H joins to an H object first ([expr.cond]);
        // a slot of another class T is left to the consumer, which converts the H join to T.
        std::string holderJoinClass;
        auto holderJoinCategory = LLVMBackend::CxxArmCategory::Lvalue;
        bool holderJoinRefusedForVolatileReference = false;
        auto holderJoinLeaf = [&](antlr4::tree::ParseTree* node) { return HolderJoinLeafTyped(node); };
        auto holderJoinForOtherClass = [&](const std::string& target) {
            if (!claimsCxxTernaryDecl || target.empty() || !compiler->IsCxxRecord(target)
                || !holderJoinLeaf(ctx))
                return false;
            const std::string holder = UnevaluatedMixedCxxJoinClass(ctx, &holderJoinCategory);
            const std::string resolvedTarget = compiler->ResolveTypeAlias(target);
            if (holder.empty() || holder == resolvedTarget || compiler->IsCxxBaseOf(resolvedTarget, holder))
                return false;
            holderJoinClass = holder;
            if (outerExpected.IsCxxRef() && !outerExpected.IsRvalueRef
                && outerExpected.CxxConstRef() && outerExpected.IsCxxPointeeVolatile
                && compiler->HasImplicitClassConversionOperator(holder))
            {
                holderJoinRefusedForVolatileReference = true;
                return true;
            }
            return true;
        };
        // HOLDJOIN: a call to another class first joins same-class C++ holder arms, then converts.
        // Direct C++ references use the same join; normal conversion and binding rules still apply.
        const bool directCxxRefArgument = (outerExpected.IsCxxRef() || outerExpected.IsRvalueRef)
            && outerExpected.CxxReferentLevel() == 0 && !outerExpected.IsCxxRefToPointer;
        if (claimsCxxTernaryDecl && inCallArgument_
            && ((!outerExpected.Pointer && !outerExpected.IsAlias && !outerExpected.IsRvalueRef)
                || directCxxRefArgument))
            holderJoinForOtherClass(cxxCallClaimType);
        // Operator operands bind after resolution: keep a converting holder's mixed join a prvalue
        // (call/compound RHS, binary LHS; a scalar-converting holder also on the RHS and unary - + ~ !).
        const bool classJoinOperand = (inCxxCallArgument_ && !inCallArgument_)
            || IsSoleOperatorOperandTernary(ctx);
        bool compoundAssignmentLhsOperand = false;
        const bool scalarJoinOperand = IsSoleOperatorOperandTernary(
            ctx, /*rightOperandToo*/ true, &compoundAssignmentLhsOperand);
        const bool classJoinTarget = compoundAssignmentLhsOperand
            || (classJoinOperand && outerExpected.TypeName.empty() && !outerExpected.Pointer);
        // A unary operand inherits the expected type of `int r = -(...)`; the scalar join does not
        // depend on it (its result is the operator's operand, not the destination).
        if (holderJoinClass.empty() && claimsCxxTernaryDecl
            && (classJoinTarget || scalarJoinOperand)
            && holderJoinLeaf(ctx))
        {
            const std::string holder = UnevaluatedMixedCxxJoinClass(ctx, &holderJoinCategory);
            if (!holder.empty() && holderJoinCategory == LLVMBackend::CxxArmCategory::Prvalue
                && ((classJoinTarget && compiler->HasImplicitClassConversionOperator(holder))
                    || (scalarJoinOperand && compiler->HasImplicitScalarConversionOperator(holder))))
                holderJoinClass = holder;
        }
        const bool cxxCallDefaultTernary = !holderJoinRefusedForVolatileReference
            && (constRefNestedCallTernary
            || (claimsCxxTernaryDecl && inCallArgument_
            && !outerExpected.Pointer && !outerExpected.IsAlias
            && !outerExpected.IsRvalueRef
            && compiler->IsForeignNontrivialCxxClass(cxxCallClaimType)
            && (IsDefaultOnlyExpression(ctx->expression())
                || IsDefaultOnlyExpression(ctx->conditionalExpression())
                || HasDefaultOnlyTernaryArm(ctx->expression())
                || HasDefaultOnlyTernaryArm(ctx->conditionalExpression())
                || nestedCallTernaryArm || xvalueClassArm)
            && (!nestedJoinClass.empty() || IsWholeCxxCallArgumentShape(ctx, outerExpected))))
            && !holderJoinForOtherClass(cxxCallClaimType);
        auto* cxxCallTernaryType = cxxCallDefaultTernary
            ? compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = cxxCallClaimType })
            : nullptr;
        llvm::Value* cxxCallTernarySlot = cxxCallTernaryType != nullptr
            ? compiler->AllocaAtEntry(cxxCallTernaryType, nullptr, "cxx.ternary.arg") : nullptr;
        struct CxxCallTernaryPendingScope
        {
            LLVMBackend* backend;
            bool active;
            llvm::Value* savedDest;
            std::string savedType;
            bool savedConsumed;
            bool savedFailed;
            CxxCallTernaryPendingScope(LLVMBackend* b, llvm::Value* slot,
                                       const std::string& typeName)
                : backend(b), active(slot != nullptr), savedDest(b->pendingCxxTernaryDeclDest_),
                  savedType(b->pendingCxxTernaryDeclTypeName_),
                  savedConsumed(b->pendingCxxTernaryDeclConsumed_),
                  savedFailed(b->pendingCxxTernaryDeclFailed_)
            {
                if (!active) return;
                backend->pendingCxxTernaryDeclDest_ = slot;
                backend->pendingCxxTernaryDeclTypeName_ = typeName;
                backend->pendingCxxTernaryDeclConsumed_ = false;
                backend->pendingCxxTernaryDeclFailed_ = false;
            }
            ~CxxCallTernaryPendingScope()
            {
                if (!active) return;
                backend->pendingCxxTernaryDeclDest_ = savedDest;
                backend->pendingCxxTernaryDeclTypeName_ = std::move(savedType);
                backend->pendingCxxTernaryDeclConsumed_ = savedConsumed;
                backend->pendingCxxTernaryDeclFailed_ = savedFailed;
            }
        } cxxCallTernaryPending(compiler, cxxCallTernarySlot, cxxCallClaimType);
        // A non-class pointer leaf (a string literal) of a nested claim joins as a scalar.
        llvm::SaveAndRestore<bool> nestedCallClaimScope(cxxNestedCallTernaryClaim_,
            cxxNestedCallTernaryClaim_ || (cxxCallTernarySlot != nullptr && nestedCallTernaryArm));
        const bool holderJoinDeclined = claimsCxxTernaryDecl && cxxCallTernarySlot == nullptr
            && compiler->pendingCxxTernaryDeclDest_ != nullptr
            && holderJoinForOtherClass(compiler->pendingCxxTernaryDeclTypeName_);
        // A prvalue holder join (mixed categories, or a prvalue arm) builds an H temporary in place.
        // A trivially copyable H joins as a plain value: its copy / move has nothing to run.
        llvm::Value* holderJoinSlot = !holderJoinClass.empty()
                && holderJoinCategory == LLVMBackend::CxxArmCategory::Prvalue
                && compiler->IsForeignNontrivialCxxClass(holderJoinClass)
            ? compiler->AllocaAtEntry(compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = holderJoinClass }),
                nullptr, "cxx.ternary.holder")
            : nullptr;
        llvm::Value* cxxTernaryDeclDest = holderJoinSlot != nullptr ? holderJoinSlot
            : claimsCxxTernaryDecl && !holderJoinDeclined ? compiler->pendingCxxTernaryDeclDest_ : nullptr;
        const std::string cxxTernaryDeclType = holderJoinSlot != nullptr ? holderJoinClass
            : claimsCxxTernaryDecl && !holderJoinDeclined ? compiler->pendingCxxTernaryDeclTypeName_
            : std::string();
        const bool cxxTernaryDecl = cxxTernaryDeclDest != nullptr
            && !cxxTernaryDeclType.empty();
        if (claimsCxxTernaryDecl)
        {
            compiler->pendingCxxTernaryDeclDest_ = nullptr;
            compiler->pendingCxxTernaryDeclTypeName_.clear();
        }
        auto failCxxTernaryDecl = [&] {
            if (cxxTernaryDecl) compiler->pendingCxxTernaryDeclFailed_ = true;
        };

        // Grammar: logicalOrExpression ('?' expression ':' conditionalExpression)?
        // - so `expression` is the TRUE branch and `conditionalExpression` is the FALSE branch.
        auto expressionTrueCtx = ctx->expression();
        auto expressionFalseCtx = ctx->conditionalExpression();

        if (logicCtx != nullptr)
        {
            // A `?:` condition ends at a sequence point: its postfix ++/-- land before either arm.
            std::optional<BranchPostfixScope> condPostfix;
            if (expressionTrueCtx != nullptr) condPostfix.emplace(this);
            auto condTv = ParseConditionOperand(
                ctx, expressionTrueCtx != nullptr ? ResultUse::Value : use);
            if (condPostfix.has_value())
            {
                condPostfix->Flush();
                condPostfix.reset();
            }

            // Both expression should exist or not exist.
            if ((expressionFalseCtx != nullptr) != (expressionTrueCtx != nullptr))
            {
                failCxxTernaryDecl();
                LogErrorContext(ctx, "Conditional expression requires both true and false branches.");
                return {};
            }
            else if (expressionFalseCtx != nullptr && (expressionTrueCtx != nullptr))
            {
                // In a function, branch so only the selected arm runs. A constant context (enum,
                // bitfield width, alignas, global init) has no live block and keeps the eager form.
                auto* insertBB = compiler->builder->GetInsertBlock();
                if (insertBB != nullptr && cflat_llvm::GetTerminatorOrNull(insertBB) == nullptr
                    && compiler->currentFunction != nullptr
                    && insertBB->getParent() == compiler->currentFunction)
                {
                    autoDeclTernaryActive_ = autoDeclTernary;
                    if (holderJoinSlot != nullptr)
                    {
                        auto joined = ParseHolderJoinTemp(ctx, condTv, expressionTrueCtx, expressionFalseCtx,
                            use, outerExpected, holderJoinSlot, holderJoinClass,
                            collapseLvalueArms, collapseLvalueSink);
                        MarkHolderJoinMoveLeaves(ctx);
                        return joined;
                    }
                    if (!holderJoinClass.empty())
                    {
                        auto joined = ParseTernaryBranches(ctx, condTv, expressionTrueCtx, expressionFalseCtx,
                            use, outerExpected, nullptr, std::string(), collapseLvalueArms, collapseLvalueSink);
                        MarkHolderJoinMoveLeaves(ctx);
                        // A trivial H prvalue join is a fresh copy, so `&&`-qualified conversions bind to it.
                        if (holderJoinCategory == LLVMBackend::CxxArmCategory::Prvalue && joined.value != nullptr
                            && !joined.value->getType()->isPointerTy())
                        {
                            auto* temp = compiler->AllocaAtEntry(joined.value->getType(), nullptr,
                                "cxx.ternary.holder");
                            compiler->builder->CreateStore(joined.value, temp);
                            compiler->lastCxxRetTemp_ = temp;
                            compiler->lastCxxRetValue_ = joined.value;
                            LLVMBackend::TypedValue result{ joined.value, false };
                            result.isRvalue = true;
                            result.storage = temp;
                            result.sourceType.mut().TypeName = holderJoinClass;
                            result.hasSourceType = true;
                            return result;
                        }
                        return joined;
                    }
                    return ParseTernaryBranches(ctx, condTv, expressionTrueCtx, expressionFalseCtx,
                        use, outerExpected, cxxTernaryDeclDest, cxxTernaryDeclType,
                        collapseLvalueArms, collapseLvalueSink);
                }

                // Eager fallback: BOTH arms execute unconditionally, so a deref only sound under
                // one arm's condition is unsafe here - suppress the same-block moved-null guard.
                failCxxTernaryDecl();
                llvm::Value* trueValue  = nullptr;
                llvm::Value* falseValue = nullptr;
                bool trueUnsigned = false;
                bool falseUnsigned = false;
                LLVMBackend::TypedValue trueShape, falseShape;
                bool trueDefault = IsDefaultOnlyExpression(expressionTrueCtx);
                bool falseDefault = IsDefaultOnlyExpression(expressionFalseCtx);
                auto expectedForDefault = [&](llvm::Value* otherValue, bool otherIsDefault) {
                    auto expected = otherIsDefault ? LLVMBackend::TypeAndValue{}
                        : InferTernaryArmType(otherValue);
                    if (expected.TypeName.empty()) expected = outerExpected;
                    return expected;
                };
                auto parseTrueArm = [&]() {
                    std::optional<DeclExpectedTypeScope> expectedScope;
                    if (outerExpected.Pointer && compiler->IsCxxRecord(outerExpected.TypeName))
                        expectedScope.emplace(&declExpectedType, outerExpected);
                    else if (trueDefault)
                    {
                        auto expected = expectedForDefault(falseValue, falseDefault);
                        if (!expected.TypeName.empty())
                            expectedScope.emplace(&declExpectedType, expected,
                                isFunctionValueDestination(expected));
                    }
                    else if (functionValueDestination && use != ResultUse::Discard)
                        expectedScope.emplace(&declExpectedType, outerExpected, true);
                    if (use == ResultUse::Discard)
                    {
                        auto trueNV = ParseAssignmentExpressionNamed(
                            expressionTrueCtx->assignmentExpression(), use);
                        trueValue = trueNV.Primary;
                        trueUnsigned = trueNV.TypeAndValue.IsUnsignedInteger() != -1;
                        ProcessPlusPlus();
                    }
                    else
                    {
                        auto trueTv = ParseTernaryArmExpression(expressionTrueCtx);
                        trueValue = trueTv.value;
                        trueShape = trueTv;
                        trueUnsigned = TernaryArmIsUnsigned(compiler, trueTv);
                    }
                };
                auto parseFalseArm = [&]() {
                    std::optional<DeclExpectedTypeScope> expectedScope;
                    if (outerExpected.Pointer && compiler->IsCxxRecord(outerExpected.TypeName))
                        expectedScope.emplace(&declExpectedType, outerExpected);
                    else if (falseDefault)
                    {
                        auto expected = expectedForDefault(trueValue, trueDefault);
                        if (!expected.TypeName.empty())
                            expectedScope.emplace(&declExpectedType, expected,
                                isFunctionValueDestination(expected));
                    }
                    else if (functionValueDestination && use != ResultUse::Discard)
                        expectedScope.emplace(&declExpectedType, outerExpected, true);
                    auto falseTv = parseFunctionDestinationConditionalArm(
                        expressionFalseCtx, outerExpected);
                    falseValue = falseTv.value;
                    falseShape = falseTv;
                    falseUnsigned = TernaryArmIsUnsigned(compiler, falseTv);
                };
                {
                    SuppressExplicitNullDerefGuardScope suppressGuard(compiler);
                    if (trueDefault) { parseFalseArm(); parseTrueArm(); }
                    else { parseTrueArm(); parseFalseArm(); }
                }

                // A branch that is a plain (non-`move`) string-returning CALL yields a fresh owned
                // temp the call path did not register (only `move` returns are). CreateSelect below
                // evaluates BOTH branches and the string case deep-copies the winner into a new owned
                // buffer, leaving each branch's temp unreferenced - so an unregistered plain-return
                // temp leaks. Register any call-result string branch for end-of-statement cleanup;
                // this reuses the operator-operand path's logic: a named local / field read lowers to
                // a load (not a CallInst) and is skipped, so it is never double-freed, and the free is
                // owned-bit-gated so a borrow return is a runtime no-op. `move` returns are already
                // registered and re-registration is idempotent (deduped).
                RegisterBorrowedStringOperandTemp(compiler, trueValue);
                RegisterBorrowedStringOperandTemp(compiler, falseValue);
                UnifyTernaryFunctionArms(ctx, expressionTrueCtx, expressionFalseCtx, trueValue, falseValue,
                                         trueShape, falseShape);

                auto here = []() {};   // eager form: both arms already live in the current block
                llvm::Value* eagerTrueStorage = trueShape.storage;
                llvm::Value* eagerFalseStorage = falseShape.storage;
                const bool eagerLifted = LiftTernaryFunctionArmToClosure(ctx, trueValue, falseValue,
                    trueShape, falseShape, eagerTrueStorage, eagerFalseStorage, here, here);
                bool joinUnsigned = TernaryJoinIsUnsigned(
                    trueUnsigned,  trueValue != nullptr && trueValue->getType()->isIntegerTy()
                        ? trueValue->getType()->getIntegerBitWidth() : 0,
                    falseUnsigned, falseValue != nullptr && falseValue->getType()->isIntegerTy()
                        ? falseValue->getType()->getIntegerBitWidth() : 0);
                if (!UnifyTernaryArmTypes(ctx, trueValue, falseValue, trueShape, falseShape,
                        eagerTrueStorage, eagerFalseStorage, here, here,
                        compiler->CurrentCastOccurrence(), compiler->CurrentCastOccurrence(),
                        trueUnsigned, falseUnsigned,
                        TernaryInterfaceDestination(*compiler, outerExpected),
                        !inCallArgument_ && (outerExpected.Pointer || outerExpected.PointerDepth > 0),
                        &outerExpected))
                    return {};

                auto pointerJoinDest = cxxPointerJoinDest();
                adjustCxxPointerArm(trueValue, pointerJoinDest);
                adjustCxxPointerArm(falseValue, pointerJoinDest);

                // LLVM's select requires an i1 condition; a non-bool CFlat condition
                // (int, char, pointer, float) must be lowered the same way if/while do.
                auto* selectCond = compiler->CoerceToBoolCondition(ConvertConditionToBool(condTv));
                auto* selectValue = compiler->CreateSelect(selectCond, falseValue, trueValue);
                RegisterSelectArrayViewJoin(outerExpected.IsArrayView, selectValue, selectCond,
                    trueValue, falseValue, trueShape, falseShape);

                // Owning-string ternary: a branch that reads an owning string FIELD or a named
                // owning local (`cond ? this.name : "-"`) yields a struct whose OWNED bit rides
                // along with the aliased buffer pointer. The select copies that struct verbatim,
                // so the ternary result shallow-aliases the branch's buffer; binding it to a local
                // (whose owned-bit-gated dtor then fires) frees a buffer the field/local still owns
                // (use-after-free). Deep-copy the selected string into an independent owned buffer
                // (always safe, mirrors the manual `"" + this.name` workaround and the direct
                // `string x = obj.name` deep-copy path), then hand it back as an owned temporary so
                // the standard owned-temp machinery frees it if it is not moved into a named local.
                auto* strTy = llvm::StructType::getTypeByName(*compiler->context, "string");
                if (strTy != nullptr && selectValue != nullptr && selectValue->getType() == strTy)
                {
                    auto* owned = compiler->EmitOwnedStringDeepCopy(selectValue);
                    if (owned != selectValue)
                    {
                        compiler->RegisterOwnedStringTemp(owned);
                        compiler->lastCallReturnsOwned = true;
                        return { owned, true };
                    }
                }
                // Eager form: both arms already ran, so only the selected one can be adopted
                // and the other leaks regardless. See PropagateTernaryOwnership.
                if (compiler->PropagateTernaryOwnership(
                        trueValue, falseValue, selectValue, uniquePointerDestination))
                {
                    compiler->ClearOwnedResultChannels();
                    RejectMixedOwnershipTernaryJoin(trueValue, falseValue, selectValue,
                        expressionTrueCtx, expressionFalseCtx, ctx);
                }
                compiler->PropagateAliasValue(trueValue, falseValue, selectValue);
                compiler->PropagateBondedValue(trueValue, falseValue, selectValue);
                compiler->PropagateFatInterfaceJoin(trueValue, falseValue, selectValue);
                PropagateTernaryViewElement(ctx, trueValue, nullptr, falseValue, nullptr, selectValue);
                if (selectValue != nullptr && pointerJoinDest.Pointer)
                    compiler->RegisterValueElementTypeName(selectValue, pointerJoinDest.TypeName);
                selectValue = CloneTernaryClosureValue(selectValue, ctx);
                LLVMBackend::TypedValue result{ selectValue, joinUnsigned };
                result.isAlias = compiler->IsAliasValue(selectValue);
                JoinTernaryPointerShape(result, trueShape, falseShape,
                                        inCallArgument_ || inCxxCallArgument_, true);
                JoinTernaryClassPointee(result, trueShape, falseShape);
                JoinConditionalStackCharBufferBorrow(result, trueShape, falseShape);
                JoinConditionalViewFieldBorrow(result, trueShape, falseShape);
                carryCommonThinFunctionPointerType(result, trueShape, falseShape,
                                                    trueValue, falseValue);
                CarryCommonFunctionSignature(compiler, result, trueShape, falseShape);
                if (eagerLifted) result.isRvalue = true;
                return result;
            }

            return condTv;
        }

        failCxxTernaryDecl();
        LogErrorContext(ctx, "Conditional expression has no logical-or sub-expression.");
        return {};
    }

// The unary expression a chain of single-child rules ends in (`a`, not `a + b`), else null.
static CFlatParser::UnaryExpressionContext* SoleUnaryOfChain(antlr4::ParserRuleContext* node)
{
    while (node != nullptr)
    {
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node)) return unary;
        if (node->children.size() != 1) return nullptr;
        node = TreeAs<antlr4::ParserRuleContext>(node->children[0]);
    }
    return nullptr;
}

/*
 * C++ lets a class overload && and ||. Such an overload is an ORDINARY call: C++ itself drops
 * short-circuit evaluation there, so both operands are evaluated and folded left to right. Returns
 * null when the first operand is not a class with that operator, which keeps every other
 * expression on the short-circuiting path below.
 */
LLVMBackend::TypedValue MainListener::TryClassLogicalOperatorChain(
        const std::string& op, antlr4::ParserRuleContext* ctx,
        const LLVMBackend::TypedValue& first,
        const std::function<LLVMBackend::TypedValue(size_t)>& parseOperand,
        const std::function<bool(size_t)>& isSoleTernaryOperand,
        const std::function<CFlatParser::UnaryExpressionContext*(size_t)>& soleUnaryOperand,
        size_t operandCount, size_t& resumeAt) {
        auto* compiler = Compiler(ctx);
        resumeAt = 1;
        if (first.value == nullptr) return {};
        if (!first.value->getType()->isStructTy())
        {
            // Only a C++ class on the right can select a free operator: no C++ import, no probe.
            if (operandCount < 2 || compiler->cxxImportGroups_.empty()) return {};
            // An enclosing probe already visited this node: probing again doubles per nesting level.
            const std::pair<const antlr4::ParserRuleContext*, const llvm::Function*> probeKey{
                ctx, compiler->currentFunction };
            if (refusedLogicalProbes_.contains(probeKey)) return {};
            bool selectedFreeOperator = false;
            EvaluateOperandTypeOnly([&]() {
                auto rhs = parseOperand(1);
                auto* rhsType = rhs.value != nullptr
                    ? llvm::dyn_cast<llvm::StructType>(rhs.value->getType()) : nullptr;
                if (rhsType != nullptr && rhsType->hasName()
                    && compiler->IsCxxRecord(rhsType->getName().str()))
                {
                    const std::string rhsName = rhsType->getName().str();
                    const auto candidates = compiler->functionTable.find("operator" + op);
                    const bool hasExactRightClassCandidate = (candidates != compiler->functionTable.end()
                        && std::any_of(candidates->second.begin(), candidates->second.end(),
                            [&](const auto& candidate) {
                                if (!candidate.IsCxx || candidate.IsMethod
                                    || candidate.Parameters.size() != 2) return false;
                                const std::string& parameter = candidate.Parameters[1].TypeName;
                                return parameter == rhsName || compiler->IsCxxBaseOf(parameter, rhsName);
                            }))
                        || HasCxxFreeOperatorForLeftClass(rhsName, "operator" + op, 1);
                    if (hasExactRightClassCandidate)
                        TryBinaryOperatorOverload(first.value, op, rhs.value, ctx, first.elemType,
                            rhs.pointerDepth, rhs.elemPointer, first.receiverStorage, rhs.receiverStorage,
                            false, true, first.isRvalue, rhs.isRvalue, first.sourceTypeName,
                            rhs.sourceTypeName, first.pointerDepth, first.elemPointer, {}, {}, false,
                            {}, {}, false, {}, {}, rhs.cxxPointeeConst, first.cxxArithIdentity,
                            rhs.cxxArithIdentity, rhs.isExplicitMove, first.isExplicitMove,
                            first.hasSourceType && first.sourceType.get().IsCxxNullptrT,
                            rhs.hasSourceType && rhs.sourceType.get().IsCxxNullptrT, false,
                            first.cxxPointeeConst, first.cxxObjectCv, rhs.cxxObjectCv, first.isAlias,
                            false, nullptr, nullptr, rhs.bitfieldStorage, nullptr, {},
                            &selectedFreeOperator);
                }
                LLVMBackend::NamedVariable named;
                named.Primary = rhs.value;
                named.Storage = rhs.storage;
                return named;
            });
            if (!selectedFreeOperator)
            {
                if (unevaluatedOperandDepth_ > 0) refusedLogicalProbes_.insert(probeKey);
                return {};
            }

            auto rhs = [&]() {
                CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, true);
                return parseOperand(1);
            }();
            NormalizeCxxReferenceOperand(ctx, rhs);
            bool selectedAgain = false;
            llvm::Value* accumulator = first.value;
            llvm::Value* accumulatorStorage = first.receiverStorage;
            bool accumulatorIsRvalue = first.isRvalue;
            llvm::Type* accumulatorRefType = nullptr;
            std::string accumulatorSourceTypeName = first.sourceTypeName;
            llvm::Value* folded = TryBinaryOperatorOverload(first.value, op, rhs.value, ctx,
                first.elemType, rhs.pointerDepth, rhs.elemPointer, first.receiverStorage,
                rhs.receiverStorage, false, true, first.isRvalue, rhs.isRvalue,
                first.sourceTypeName, rhs.sourceTypeName, first.pointerDepth, first.elemPointer,
                {}, {}, false, {}, {}, false, {}, {}, rhs.cxxPointeeConst,
                first.cxxArithIdentity, rhs.cxxArithIdentity, rhs.isExplicitMove,
                first.isExplicitMove,
                first.hasSourceType && first.sourceType.get().IsCxxNullptrT,
                rhs.hasSourceType && rhs.sourceType.get().IsCxxNullptrT, false,
                first.cxxPointeeConst, first.cxxObjectCv, rhs.cxxObjectCv, first.isAlias,
                false, nullptr, nullptr, rhs.bitfieldStorage, nullptr, {}, &selectedAgain);
            if (folded == nullptr || !selectedAgain) return {};
            CarryCxxOperatorResult(ctx, folded, operandCount > 2, accumulator,
                                   accumulatorStorage, accumulatorIsRvalue,
                                   accumulatorRefType, accumulatorSourceTypeName);
            resumeAt = 2;
            LLVMBackend::TypedValue result{ accumulator, false };
            result.receiverStorage = accumulatorStorage;
            result.cxxRefValueType = accumulatorRefType;
            result.isRvalue = accumulatorIsRvalue;
            result.sourceTypeName = accumulatorSourceTypeName;
            result.isAlias = accumulatorRefType != nullptr && compiler->lastCallReturnType.IsAlias;
            return result;
        }
        auto* structTy = llvm::cast<llvm::StructType>(first.value->getType());
        if (structTy->isLiteral() || !structTy->hasName()) return nullptr;
        const std::string typeName = structTy->getName().str();
        // HJBUILT: a free operator taking another class this one converts to (`operator T&() &`) is
        // a class operator too; the fold binds it through clang like the binary operators do.
        auto classReaches = [&](const std::string& from, const std::string& to) {
            uint64_t offset = 0;
            bool inaccessible = false;
            return from == to || compiler->HasImplicitClassConversionTo(from, to)
                || compiler->FindCxxBaseOffset(from, to, offset, inaccessible);
        };
        // The right operand (index) must reach the other parameter too, else C++ uses the
        // short-circuiting built-in (`h && 1`). Its type comes from an unevaluated probe, made only
        // when a candidate fits. A scalar parameter takes only the operand's exact scalar type.
        // An enum parameter takes only that enum's own operand. The enum is read from an unevaluated
        // probe of the operand's unary expression; a cast operand reads its source type instead.
        auto operandEnumKey = [&](size_t index) {
            CFlatParser::UnaryExpressionContext* unary = soleUnaryOperand(index);
            if (unary == nullptr)
            {
                // A cast operand (`(E)3`) is not a sole unary; its enum is the type it yields.
                std::string spelled;
                EvaluateOperandTypeOnly([&]() {
                    const LLVMBackend::TypedValue value = parseOperand(index);
                    spelled = value.sourceTypeName;
                    LLVMBackend::NamedVariable named;
                    named.Primary = value.value;
                    named.Storage = value.storage;
                    return named;
                });
                return compiler->ResolveEnumTypeName(spelled);
            }
            const UnevaluatedOperandType type = EvaluateOperandTypeOnly([&]() {
                return ParseUnaryExpression(unary, ResultUse::Value);
            });
            return compiler->ResolveEnumTypeName(type.Type.TypeName);
        };
        auto hasFreeOperatorViaConversion = [&](const std::string& leftName, size_t index) {
            // A `T&` conversion (`operator A&() &`) reaches the free operator too (clang binds it).
            if (index >= operandCount
                || !compiler->HasImplicitClassConversionOperator(leftName, false, true)) return false;
            auto found = compiler->functionTable.find("operator" + op);
            if (found == compiler->functionTable.end()) return false;
            std::optional<UnevaluatedOperandType> rightOperand;
            for (const auto& candidate : found->second)
            {
                if (!candidate.IsCxx || candidate.IsMethod || candidate.Parameters.size() != 2) continue;
                const std::string& left = candidate.Parameters[0].TypeName;
                const std::string& right = candidate.Parameters[1].TypeName;
                if (left == leftName || !compiler->IsCxxRecord(left)
                    || !compiler->HasImplicitClassConversionTo(leftName, left)) continue;
                if (!rightOperand)
                    rightOperand = EvaluateOperandTypeOnly([&]() {
                        const LLVMBackend::TypedValue value = parseOperand(index);
                        LLVMBackend::NamedVariable named;
                        named.Primary = value.value;
                        named.Storage = value.storage;
                        return named;
                    });
                if (!compiler->IsCxxRecord(right))
                {
                    // An enum parameter takes only its own enum (no int -> enum, no other enum).
                    const std::string rightEnum = compiler->ResolveEnumTypeName(right);
                    if (!rightEnum.empty())
                    {
                        if (operandEnumKey(index) == rightEnum) return true;
                        continue;
                    }
                    // An arithmetic operand reaches an arithmetic parameter by a standard conversion;
                    // the overload path then picks or reports ambiguity (literals type narrow, `1` is i8).
                    if (rightOperand->ValueType != nullptr
                        && (rightOperand->ValueType->isIntegerTy()
                            || rightOperand->ValueType->isFloatingPointTy())
                        && right != "void" && LLVMBackend::IsPrimitiveTypeName(right))
                        return true;
                    continue;
                }
                auto* structTy = rightOperand->ValueType != nullptr
                    ? llvm::dyn_cast<llvm::StructType>(rightOperand->ValueType) : nullptr;
                if (structTy != nullptr && structTy->hasName()
                    && compiler->IsCxxRecord(structTy->getName().str())
                    && classReaches(structTy->getName().str(), right))
                    return true;
            }
            return false;
        };
        /*
         * A free operator whose first parameter is the class itself is used only when the right
         * operand (index) can bind its other parameter; else C++ takes the short-circuiting
         * built-in (`r && se(1)` beside only an explicit `R(int)`). Read from an unevaluated
         * probe; any shape not proven unbindable keeps the operator.
         */
        auto directOperatorTakesOperand = [&](const std::string& leftName, size_t index) {
            auto found = compiler->functionTable.find("operator" + op);
            if (index >= operandCount || found == compiler->functionTable.end()) return true;
            std::optional<UnevaluatedOperandType> rightOperand;
            auto implicitCtorTakes = [&](const std::string& record) {
                compiler->EnsureCxxRecordProjected(record, false);
                auto entry = compiler->cxxRecordEntries_.find(record);
                if (entry == compiler->cxxRecordEntries_.end()) return true;
                for (const auto& ctor : entry->second.ctorTemplates)
                    if (!ctor.isExplicit && !ctor.isDeleted && !ctor.paramTypes.empty()) return true;
                for (const auto& member : entry->second.members)
                    if (member.kind == cflat_cinterop::RawCxxMember::Constructor && !member.isExplicit
                        && !member.isDeleted && member.paramTypes.size() >= 2
                        && !member.isCopyCtor && !member.isMoveCtor)
                        return true;
                return false;
            };
            for (const auto& candidate : found->second)
            {
                if (candidate.Parameters.empty() || candidate.Parameters[0].TypeName != leftName)
                    continue;
                // Members and non-C++ candidates are not judged here: they keep the operator.
                if (!candidate.IsCxx || candidate.IsMethod || candidate.Parameters.size() != 2)
                    return true;
                if (!rightOperand)
                    rightOperand = EvaluateOperandTypeOnly([&]() {
                        const LLVMBackend::TypedValue value = parseOperand(index);
                        LLVMBackend::NamedVariable named;
                        named.Primary = value.value;
                        named.Storage = value.storage;
                        return named;
                    });
                const auto& parameter = candidate.Parameters[1];
                auto* operandType = rightOperand->ValueType;
                if (operandType == nullptr || !compiler->IsCxxRecord(parameter.TypeName)
                    || parameter.Pointer != parameter.IsAlias)
                    return true;
                auto* operandClass = llvm::dyn_cast<llvm::StructType>(operandType);
                if (operandClass != nullptr && operandClass->hasName())
                {
                    const std::string source = operandClass->getName().str();
                    if (classReaches(source, parameter.TypeName)
                        || implicitCtorTakes(parameter.TypeName))
                        return true;
                    continue;
                }
                if (operandClass != nullptr || implicitCtorTakes(parameter.TypeName))
                    return true;
            }
            return false;
        };
        // A namespace free operator taking the class first is a class operator too: the fold
        // ranks it against the built-in (clang's exact user match beats the bool conversion).
        auto hasClassOperator = [&](const std::string& name) {
            return HasOperatorOverloadForFirstParam("operator" + op, name)
                || HasCxxFreeOperatorForLeftClass(name, "operator" + op);
        };
        if (!compiler->IsCxxRecord(typeName)
            || (!hasClassOperator(typeName) && !hasFreeOperatorViaConversion(typeName, 1)))
            return {};

        llvm::Value* accumulator = first.value;
        llvm::Value* accumulatorStorage = first.receiverStorage;
        bool accumulatorIsRvalue = first.isRvalue;
        llvm::Type* accumulatorRefType = nullptr;
        std::string accumulatorSourceTypeName = first.sourceTypeName;
        // Each link is decided by the accumulator's current type. Once it is not a class with an
        // operator for this link, the built-in short-circuits the rest: the caller resumes at i.
        size_t i = 1;
        for (; i < operandCount; ++i)
        {
            auto* accumulatorClass = accumulator != nullptr
                ? llvm::dyn_cast<llvm::StructType>(accumulator->getType()) : nullptr;
            if (accumulatorClass == nullptr || !accumulatorClass->hasName()) break;
            const std::string accumulatorName = accumulatorClass->getName().str();
            if (!compiler->IsCxxRecord(accumulatorName)
                || (!hasClassOperator(accumulatorName)
                    && !hasFreeOperatorViaConversion(accumulatorName, i)))
                break;
            if (HasOperatorOverloadForFirstParam("operator" + op, accumulatorName)
                && !directOperatorTakesOperand(accumulatorName, i)
                && !hasFreeOperatorViaConversion(accumulatorName, i))
                break;
            auto rv = [&] {
                auto* accumulatorType = accumulator != nullptr
                    ? llvm::dyn_cast<llvm::StructType>(accumulator->getType()) : nullptr;
                const std::string accumulatorTypeName = accumulatorType != nullptr
                    && accumulatorType->hasName() ? accumulatorType->getName().str()
                                                  : accumulatorSourceTypeName;
                const bool cxxOperatorArgument = inCxxCallArgument_
                    || (accumulatorType != nullptr && accumulatorType->hasName()
                        && IsCxxOperatorClassOperand(compiler, accumulator, accumulatorSourceTypeName)
                        && compiler->IsCxxRecord(accumulatorTypeName)
                        && !accumulatorTypeName.empty()
                        && HasOperatorOverloadForFirstParam("operator" + op, accumulatorTypeName)
                        && isSoleTernaryOperand(i));
                CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                return ParseCxxFoldOperand(compiler, [&] { return parseOperand(i); });
            }();
            NormalizeCxxReferenceOperand(ctx, rv);
            CxxFoldSretScope foldSret(compiler, i + 1 < operandCount);
            llvm::Value* folded = accumulator != nullptr && accumulator->getType()->isStructTy()
                ? TryBinaryOperatorOverload(accumulator, op, rv.value, ctx, first.elemType,
                                            rv.pointerDepth, rv.elemPointer, accumulatorStorage,
                                            rv.receiverStorage, false, true,
                                            accumulatorIsRvalue, rv.isRvalue,
                                            accumulator == first.value ? first.sourceTypeName.get()
                                                                       : std::string(),
                                            rv.sourceTypeName, 0, false, {}, {}, false, {}, {},
                                            false, {}, {}, rv.cxxPointeeConst,
                                            accumulator == first.value ? first.cxxArithIdentity.get() : std::string(),
                                            rv.cxxArithIdentity, rv.isExplicitMove, accumulator == first.value && first.isExplicitMove,
                                            accumulator == first.value && first.hasSourceType && first.sourceType.get().IsCxxNullptrT,
                                            rv.hasSourceType && rv.sourceType.get().IsCxxNullptrT,
                                            false, false,
                                            accumulator == first.value ? first.cxxObjectCv : 0,
                                            rv.cxxObjectCv, false, false, nullptr, nullptr,
                                            rv.bitfieldStorage)
                : nullptr;
            if (folded == nullptr)
            {
                // No overload took this operand: reduce it as the built-in does. The loop then
                // stops at the next link, since the accumulator is no longer a class.
                accumulator = compiler->CoerceToBoolCondition(
                    accumulator == first.value ? ConvertConditionToBool(first)
                                               : ConvertConditionToBool(accumulator));
                llvm::Value* right = compiler->CoerceToBoolCondition(ConvertConditionToBool(rv));
                accumulator = compiler->CreateOperation(
                    op == "&&" ? LLVMBackend::Operation::LogicalAnd
                               : LLVMBackend::Operation::LogicalOr, accumulator, right);
                accumulatorStorage = nullptr;
                accumulatorIsRvalue = true;
                accumulatorRefType = nullptr;
            }
            else
                CarryCxxOperatorResult(ctx, folded, i + 1 < operandCount, accumulator,
                                       accumulatorStorage, accumulatorIsRvalue,
                                       accumulatorRefType, accumulatorSourceTypeName);
        }
        resumeAt = i;
        LLVMBackend::TypedValue result{ accumulator, false };
        result.receiverStorage = accumulatorStorage;
        result.cxxRefValueType = accumulatorRefType;
        result.isRvalue = accumulatorIsRvalue;
        result.sourceTypeName = accumulatorSourceTypeName;
        result.isAlias = accumulatorRefType != nullptr && compiler->lastCallReturnType.IsAlias;
        return result;
    }

antlr4::ParserRuleContext* MainListener::OperandBelow(antlr4::ParserRuleContext* level) {
        if (level->children.size() != 1) return nullptr;
        auto* operand = TreeAs<antlr4::ParserRuleContext>(level->children.front());
        if (operand == nullptr) return nullptr;
        const int below = operatorlevel::Rank(operand->getRuleIndex());
        if (below < operatorlevel::kLoosestKept) return nullptr;
        // `(value) op y` is re-read at the and-expression level, so a skipped one is put back for it.
        static const int andRank = operatorlevel::Rank(CFlatParser::RuleAndExpression);
        const int rank = operatorlevel::Rank(level->getRuleIndex());
        if ((rank == 0 || rank > andRank) && below < andRank && FindValueCastHazard(operand) != nullptr)
            return nullptr;
        return operand;
}

LLVMBackend::TypedValue MainListener::ParseOperatorLevel(antlr4::ParserRuleContext* level, ResultUse use) {
        switch (level->getRuleIndex())
        {
        case CFlatParser::RuleCastExpression:
            return ParseSoleCastOperand(RuleAs<CFlatParser::CastExpressionContext>(level), use);
        case CFlatParser::RuleMultiplicativeExpression:
            return ParseMultiplicativeExpression(RuleAs<CFlatParser::MultiplicativeExpressionContext>(level), use);
        case CFlatParser::RuleAdditiveExpression:
            return ParseAdditiveExpression(RuleAs<CFlatParser::AdditiveExpressionContext>(level), use);
        case CFlatParser::RuleShiftExpression:
            return ParseShiftExpression(RuleAs<CFlatParser::ShiftExpressionContext>(level), use);
        case CFlatParser::RuleSpaceshipExpression:
            return ParseSpaceshipExpression(RuleAs<CFlatParser::SpaceshipExpressionContext>(level), use);
        case CFlatParser::RuleRelationalExpression:
            return ParseRelationalExpression(RuleAs<CFlatParser::RelationalExpressionContext>(level), use);
        case CFlatParser::RuleTypeCheckExpression:
            return ParseTypeCheckExpression(RuleAs<CFlatParser::TypeCheckExpressionContext>(level), use);
        case CFlatParser::RuleEqualityExpression:
            return ParseEqualityExpression(RuleAs<CFlatParser::EqualityExpressionContext>(level), use);
        case CFlatParser::RuleAndExpression:
            return ParseAndExpression(RuleAs<CFlatParser::AndExpressionContext>(level), use);
        case CFlatParser::RuleExclusiveOrExpression:
            return ParseExclusiveOrExpression(RuleAs<CFlatParser::ExclusiveOrExpressionContext>(level), use);
        case CFlatParser::RuleInclusiveOrExpression:
            return ParseInclusiveOrExpression(RuleAs<CFlatParser::InclusiveOrExpressionContext>(level), use);
        case CFlatParser::RuleLogicalAndExpression:
            return ParseLogicalAndExpression(RuleAs<CFlatParser::LogicalAndExpressionContext>(level), use);
        case CFlatParser::RuleLogicalOrExpression:
            return ParseLogicalOrExpression(RuleAs<CFlatParser::LogicalOrExpressionContext>(level), use);
        default:
            LogErrorContext(level, "Expression has an unexpected operator level.");
            return {};
        }
}

LLVMBackend::TypedValue MainListener::ParseConditionOperand(
        CFlatParser::ConditionalExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        auto* operand = TreeAs<antlr4::ParserRuleContext>(ctx->children.front());
        if (ctx->children.size() > 1 && operand != nullptr
            && operatorlevel::Rank(operand->getRuleIndex()) >= operatorlevel::kLoosestKept
            && FindValueCastHazard(operand) == nullptr)
            return ParseOperatorLevel(operand, use);
        return ParseLogicalOrExpression(ctx->logicalOrExpression(), use);
}

/*
 * An operand a folded `&&` / `||` does not need. It is still parsed, so its diagnostics (an
 * undefined name, a bad call) are reported as anywhere else, but its IR goes to a throwaway function:
 * a call in it must not count as an effect of the global's constant.
 */
void MainListener::ParseDiscardedFoldOperand(const std::function<void()>& parse)
{
        auto* compiler = Compiler();
        LLVMBackend::BuilderStateGuard savedState(compiler);
        auto* voidTy = llvm::FunctionType::get(compiler->builder->getVoidTy(), false);
        auto* discardFn = llvm::Function::Create(
            voidTy, llvm::Function::PrivateLinkage, "__global_fold_discard_tmp", compiler->module.get());
        compiler->builder->SetInsertPoint(llvm::BasicBlock::Create(*compiler->context, "entry", discardFn));
        LLVMBackend::ConstantFoldScope discardScope(compiler, discardFn);
        try
        {
            ShortCircuitMovedStateScope discardedMovedState(compiler);
            LLVMBackend::OwnedTempMark mark = compiler->MarkOwnedTemps();
            parse();
            compiler->FlushOwnedTempsSince(mark, nullptr);
        }
        catch (...)
        {
            savedState.restore();
            discardFn->eraseFromParent();
            throw;
        }
        savedState.restore();
        discardFn->eraseFromParent();
}

LLVMBackend::TypedValue MainListener::ParseLogicalOrExpression(CFlatParser::LogicalOrExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        auto* compiler = Compiler(ctx);
        auto logicCtxs = ctx->logicalAndExpression();

        if (logicCtxs.size() == 1)
        {
            return ParseLogicalAndExpression(logicCtxs[0], use);
        }
        else if (logicCtxs.size() > 1)
        {
            llvm::Value* left = nullptr;

            // Always use resultStorage path. The elseBlock optimization was broken:
            // when the first || operand is true it jumped to blockFalse instead of blockTrue,
            // because only the false-destination is stored in the block context.
            // Sequence point after each operand: its postfix ++/-- land before the next is tested.
            std::optional<BranchPostfixScope> firstPostfix(std::in_place, this);
            auto firstOperand = ParseCxxFoldOperand(compiler, [&] {
                return ParseLogicalAndExpression(logicCtxs[0], ResultUse::Value);
            });
            firstPostfix->Flush();
            firstPostfix.reset();
            size_t resumeAt = 1;
            LLVMBackend::TypedValue seed = firstOperand;
            bool resumed = false;
            if (LLVMBackend::TypedValue classChain = TryClassLogicalOperatorChain(
                    "||", ctx, firstOperand,
                    [&](size_t i) { return ParseLogicalAndExpression(logicCtxs[i], ResultUse::Value); },
                    [&](size_t i) { return SoleTernaryExpression(logicCtxs[i]) != nullptr; },
                    [&](size_t i) { return SoleUnaryOfChain(logicCtxs[i]); },
                    logicCtxs.size(), resumeAt))
            {
                if (resumeAt >= logicCtxs.size()) return classChain;
                seed = classChain;
                resumed = true;
            }

            // A global's constant fold has no blocks (no function holds them): a constant left operand
            // that is true decides the result and skips the rest; otherwise the value is an eager `or`,
            // which does not fold, so the caller reports "could not be reduced" as for any other value.
            if (compiler->InsideConstantFold())
            {
                llvm::Value* acc = compiler->CoerceToBoolCondition(ConvertConditionToBool(seed));
                for (size_t k = resumed ? resumeAt : 1; k < logicCtxs.size(); ++k)
                {
                    const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(acc);
                    if (constant != nullptr && !constant->isZero())
                    {
                        ParseDiscardedFoldOperand([&] { ParseLogicalAndExpression(logicCtxs[k], ResultUse::Value); });
                        continue;
                    }
                    auto operand = ParseCxxFoldOperand(compiler, [&] {
                        return ParseLogicalAndExpression(logicCtxs[k], ResultUse::Value);
                    });
                    llvm::Value* right = compiler->CoerceToBoolCondition(ConvertConditionToBool(operand));
                    acc = constant != nullptr ? right
                        : compiler->CreateOperation(LLVMBackend::Operation::LogicalOr, acc, right);
                }
                return { acc, false };
            }

            LLVMBackend::TypeAndValue boolValue = { .TypeName = "bool",.VariableName = "", .Pointer = false };
            auto resultStorage = compiler->CreateAlloca(compiler->GetType(boolValue));
            // Tag for the null-state walker: only these compiler slots carry condition temps.
            resultStorage->setName("cond.or");
            auto resumeBlock = compiler->CreateBasicBlock("resumeOR");
            llvm::BasicBlock* logicStart = nullptr;   // dominates every operand and the resume

            // A class fold that stopped early hands its accumulator to the built-in from resumeAt on.
            size_t builtinFrom = 0;
            if (resumed)
            {
                left = compiler->CoerceToBoolCondition(ConvertConditionToBool(seed));
                compiler->CreateAssignment(left, resultStorage);
                builtinFrom = resumeAt;
            }
            for (size_t k = builtinFrom; k < logicCtxs.size(); ++k)
            {
                const auto& logicCtx = logicCtxs[k];
                if (left == nullptr)
                {
                    left = compiler->CoerceToBoolCondition(ConvertConditionToBool(firstOperand));
                    compiler->CreateAssignment(left, resultStorage);
                }
                else
                {
                    auto falseBlock = compiler->CreateBasicBlock("falseOR");
                    if (logicStart == nullptr) logicStart = compiler->builder->GetInsertBlock();
                    auto branch = compiler->CreateConditionJump(left, resumeBlock, falseBlock);

                    compiler->InitializeBlock(falseBlock, false);
                    OwnershipControlScope shortCircuitControlScope(compiler);
                    ShortCircuitMovedStateScope preRhsMovedState(compiler);
                    LLVMBackend::OwnedTempMark rhsMark = compiler->MarkOwnedTemps();
                    BranchPostfixScope rhsPostfix(this);  // runs only when the left side is false
                    auto rightOperand = ParseCxxFoldOperand(compiler, [&] {
                        return ParseLogicalAndExpression(logicCtx, ResultUse::Value);
                    });
                    preRhsMovedState.Merge();
                    llvm::Value* right = compiler->CoerceToBoolCondition(ConvertConditionToBool(rightOperand));
                    rhsPostfix.Flush();
                    left = compiler->CreateOperation(LLVMBackend::Operation::LogicalOr, left, right);
                    // The short-circuit block does not dominate resumeOR, so the end-of-statement
                    // flush would skip its temps; the operands are already reduced to a bool here.
                    // A C++ brace list built here lives to the end of the full-expression (as
                    // in C++), guarded by a flag set only when this operand ran.
                    auto braceLists = compiler->HoistBraceListTempsSince(rhsMark, logicStart);
                    compiler->FlushOwnedTempsSince(rhsMark, nullptr, logicStart);
                    compiler->RestoreOwnedStructTemps(std::move(braceLists));
                    compiler->CreateAssignment(left, resultStorage);
                }
            }

            compiler->CreateBlockBreak(resumeBlock, false);

            compiler->InitializeBlock(resumeBlock, false);
            return { compiler->CreateLoad(resultStorage), false };
        }

        LogErrorContext(ctx, "Logical-OR expression has no operands.");
        return {};
    }

LLVMBackend::TypedValue MainListener::ParseLogicalAndExpression(CFlatParser::LogicalAndExpressionContext* ctx, ResultUse use) {
        LLVMBackend::ConstantDeadArmScope deadArm(Compiler(ctx), ShortCircuitedOperand(Compiler(ctx), ctx, false));
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        auto* compiler = Compiler(ctx);
        auto inclusiveCtxs = ctx->inclusiveOrExpression();

        if (inclusiveCtxs.size() == 1)
        {
            return ParseInclusiveOrExpression(inclusiveCtxs[0], use);
        }
        else if (inclusiveCtxs.size() > 1)
        {
            llvm::Value* left = nullptr;

            // Always use resultStorage path. The elseBlock optimization was broken:
            // in non-condition contexts (e.g. bool x = a && b inside a loop body) the
            // elseBlock from an enclosing scope (loop exit) was incorrectly used as the
            // false-branch target, causing the loop to exit instead of continuing.
            // Sequence point after each operand: its postfix ++/-- land before the next is tested.
            std::optional<BranchPostfixScope> firstPostfix(std::in_place, this);
            auto firstOperand = ParseCxxFoldOperand(compiler, [&] {
                return ParseInclusiveOrExpression(inclusiveCtxs[0], ResultUse::Value);
            });
            firstPostfix->Flush();
            firstPostfix.reset();
            size_t resumeAt = 1;
            LLVMBackend::TypedValue seed = firstOperand;
            bool resumed = false;
            if (LLVMBackend::TypedValue classChain = TryClassLogicalOperatorChain(
                    "&&", ctx, firstOperand,
                    [&](size_t i) { return ParseCxxFoldOperand(compiler, [&] {
                        return ParseInclusiveOrExpression(inclusiveCtxs[i], ResultUse::Value);
                    }); },
                    [&](size_t i) { return SoleTernaryExpression(inclusiveCtxs[i]) != nullptr; },
                    [&](size_t i) { return SoleUnaryOfChain(inclusiveCtxs[i]); },
                    inclusiveCtxs.size(), resumeAt))
            {
                if (resumeAt >= inclusiveCtxs.size()) return classChain;
                seed = classChain;
                resumed = true;
            }

            // Constant fold: no blocks (see the `||` twin). A false left operand decides the result.
            if (compiler->InsideConstantFold())
            {
                llvm::Value* acc = compiler->CoerceToBoolCondition(ConvertConditionToBool(seed));
                for (size_t k = resumed ? resumeAt : 1; k < inclusiveCtxs.size(); ++k)
                {
                    const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(acc);
                    if (constant != nullptr && constant->isZero())
                    {
                        ParseDiscardedFoldOperand([&] { ParseInclusiveOrExpression(inclusiveCtxs[k], ResultUse::Value); });
                        continue;
                    }
                    auto operand = ParseCxxFoldOperand(compiler, [&] {
                        return ParseInclusiveOrExpression(inclusiveCtxs[k], ResultUse::Value);
                    });
                    llvm::Value* right = compiler->CoerceToBoolCondition(ConvertConditionToBool(operand));
                    acc = constant != nullptr ? right
                        : compiler->CreateOperation(LLVMBackend::Operation::LogicalAnd, acc, right);
                }
                return { acc, false };
            }

            LLVMBackend::TypeAndValue boolValue = { .TypeName = "bool",.VariableName = "", .Pointer = false };
            auto resultStorage = compiler->CreateAlloca(compiler->GetType(boolValue));
            // Tag for the null-state walker: only these compiler slots carry condition temps.
            resultStorage->setName("cond.and");
            auto resumeBlock = compiler->CreateBasicBlock("resumeAND");
            llvm::BasicBlock* logicStart = nullptr;   // dominates every operand and the resume

            // A class fold that stopped early hands its accumulator to the built-in from resumeAt on.
            size_t builtinFrom = 0;
            if (resumed)
            {
                left = compiler->CoerceToBoolCondition(ConvertConditionToBool(seed));
                compiler->CreateAssignment(left, resultStorage);
                builtinFrom = resumeAt;
            }
            for (size_t k = builtinFrom; k < inclusiveCtxs.size(); ++k)
            {
                const auto& inclusiveCtx = inclusiveCtxs[k];
                if (left == nullptr)
                {
                    left = compiler->CoerceToBoolCondition(ConvertConditionToBool(firstOperand));
                    compiler->CreateAssignment(left, resultStorage);
                }
                else
                {
                    auto trueBlock = compiler->CreateBasicBlock("trueAND");
                    if (logicStart == nullptr) logicStart = compiler->builder->GetInsertBlock();
                    auto branch = compiler->CreateConditionJump(left, trueBlock, resumeBlock);

                    compiler->InitializeBlock(trueBlock, false);
                    OwnershipControlScope shortCircuitControlScope(compiler);
                    ShortCircuitMovedStateScope preRhsMovedState(compiler);
                    LLVMBackend::OwnedTempMark rhsMark = compiler->MarkOwnedTemps();
                    BranchPostfixScope rhsPostfix(this);  // runs only when the left side is true
                    auto rightOperand = ParseCxxFoldOperand(compiler, [&] {
                        return ParseInclusiveOrExpression(inclusiveCtx, ResultUse::Value);
                    });
                    preRhsMovedState.Merge();
                    llvm::Value* right = compiler->CoerceToBoolCondition(ConvertConditionToBool(rightOperand));
                    rhsPostfix.Flush();
                    left = compiler->CreateOperation(LLVMBackend::Operation::LogicalAnd, left, right);
                    // The short-circuit block does not dominate resumeAND, so the end-of-statement
                    // flush would skip its temps; the operands are already reduced to a bool here.
                    // A C++ brace list built here lives to the end of the full-expression (as
                    // in C++), guarded by a flag set only when this operand ran.
                    auto braceLists = compiler->HoistBraceListTempsSince(rhsMark, logicStart);
                    compiler->FlushOwnedTempsSince(rhsMark, nullptr, logicStart);
                    compiler->RestoreOwnedStructTemps(std::move(braceLists));
                    compiler->CreateAssignment(left, resultStorage);
                }
            }

            compiler->CreateBlockBreak(resumeBlock, false);

            compiler->InitializeBlock(resumeBlock, false);
            return { compiler->CreateLoad(resultStorage), false };
        }

        LogErrorContext(ctx, "Logical-AND expression has no operands.");
        return {};
    }

LLVMBackend::TypedValue MainListener::ParseInclusiveOrExpression(CFlatParser::InclusiveOrExpressionContext* ctx, ResultUse use) {
        LLVMBackend::ConstantDeadArmScope deadArm(Compiler(ctx), ShortCircuitedOperand(Compiler(ctx), ctx, true));
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        auto exclusiveCtxs = ctx->exclusiveOrExpression();
        if (exclusiveCtxs.size() == 1)
            return ParseExclusiveOrExpression(exclusiveCtxs[0], use);

        if (exclusiveCtxs.size() > 1)
        {
            auto* compiler = Compiler(ctx);
            compiler->lastCallReturnsOwned = false;
            auto lv = ParseCxxFoldOperand(compiler, [&] {
                return ParseExclusiveOrExpression(exclusiveCtxs[0], ResultUse::Value);
            });
            NormalizeCxxReferenceOperand(ctx, lv);
            RegisterBorrowedStringOperandTemp(compiler, lv.value);
            compiler->RegisterOwnedPtrTemp(lv.value);
        llvm::Value* acc = lv.value;
        LLVMBackend::TypedValue arithRunning = lv;
        std::string accumulatorCxxArithIdentity = CxxScalarOperandIdentity(
            compiler, lv.cxxArithIdentity, lv.sourceTypeName, lv.value);
        if (accumulatorCxxArithIdentity.empty())
            accumulatorCxxArithIdentity = CxxLiteralOperandIdentity(exclusiveCtxs[0]);
        llvm::Value* accumulatorStorage = lv.receiverStorage;
        bool accumulatorIsRvalue = lv.isRvalue;
        llvm::Type* accumulatorRefType = nullptr;
        std::string accumulatorSourceTypeName = lv.sourceTypeName;
            bool unsignedStorage = false;
            for (size_t i = 1; i < exclusiveCtxs.size(); i++)
            {
                compiler->lastCallReturnsOwned = false;
                const bool cxxOperatorArgument = inCxxCallArgument_
                    || (IsCxxOperatorClassOperand(compiler, acc, accumulatorSourceTypeName)
                        && SoleTernaryExpression(exclusiveCtxs[i]) != nullptr);
                auto rv = [&] {
                    CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                    return ParseCxxFoldOperand(compiler, [&] {
                        return ParseExclusiveOrExpression(exclusiveCtxs[i], ResultUse::Value);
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
                CxxFoldSretScope foldSret(compiler, i + 1 < exclusiveCtxs.size());
                // A struct operand routes to 'operator|' the way the shift/relational paths do;
                // without it an overloaded receiver reaches the raw integer op and fails the verifier.
                auto* overload = TryBinaryOperatorOverload(acc, "|", rv.value, ctx, lv.elemType,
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
                                                           exclusiveCtxs[i], rv.bitfieldStorage);
                if (overload == nullptr && acc != nullptr && rv.value != nullptr
                    && (acc->getType()->isStructTy() || rv.value->getType()->isStructTy()))
                    LogErrorContext(ctx, "no overload of 'operator|' matches the given arguments.");
                if (overload != nullptr)
                {
                    LLVMBackend::NamedVariable resultNV;
                    resultNV.Primary = overload;
                    resultNV.TypeAndValue = compiler->lastCallReturnType;
                    DiagnoseVoidResultConsumed(ctx, resultNV, use, "'operator|'");
                    CarryCxxOperatorResult(ctx, overload, i + 1 < exclusiveCtxs.size(), acc,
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
                    if (rightIdentity.empty()) rightIdentity = CxxLiteralOperandIdentity(exclusiveCtxs[i]);
                    bool resultUnsigned = BinaryJoinIsUnsigned(
                        lv.isUnsigned, BinaryOperandBits(acc), rv.isUnsigned, BinaryOperandBits(rv.value));
                    const LLVMBackend::TypedValue arithLhs = ArithRunningOperand(arithRunning, acc);
                    acc = compiler->CreateOperation(LLVMBackend::Operation::BitwiseOr, acc, rv.value,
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

        LogErrorContext(ctx, "Inclusive-OR expression has no operands.");
        return {};
    }

LLVMBackend::TypedValue MainListener::ParseExclusiveOrExpression(CFlatParser::ExclusiveOrExpressionContext* ctx, ResultUse use) {
        if (auto* operand = OperandBelow(ctx)) return ParseOperatorLevel(operand, use);
        CallPostfixScope operatorPostfix(this);
        DeclExpectedTypeGate declExpectedGate(&declExpectedType, ctx->children.size() == 1);
        auto andCtxs = ctx->andExpression();
        if (andCtxs.size() == 1)
            return ParseAndExpression(andCtxs[0], use);

        if (andCtxs.size() > 1)
        {
            auto* compiler = Compiler(ctx);
            compiler->lastCallReturnsOwned = false;
            auto lv = ParseCxxFoldOperand(compiler, [&] {
                return ParseAndExpression(andCtxs[0], ResultUse::Value);
            });
            NormalizeCxxReferenceOperand(ctx, lv);
            RegisterBorrowedStringOperandTemp(compiler, lv.value);
            compiler->RegisterOwnedPtrTemp(lv.value);
            llvm::Value* acc = lv.value;
            LLVMBackend::TypedValue arithRunning = lv;
            std::string accumulatorCxxArithIdentity = CxxScalarOperandIdentity(
                compiler, lv.cxxArithIdentity, lv.sourceTypeName, lv.value);
            if (accumulatorCxxArithIdentity.empty())
                accumulatorCxxArithIdentity = CxxLiteralOperandIdentity(andCtxs[0]);
            llvm::Value* accumulatorStorage = lv.receiverStorage;
            bool accumulatorIsRvalue = lv.isRvalue;
            llvm::Type* accumulatorRefType = nullptr;
            std::string accumulatorSourceTypeName = lv.sourceTypeName;
            bool unsignedStorage = false;
            for (size_t i = 1; i < andCtxs.size(); i++)
            {
                compiler->lastCallReturnsOwned = false;
                const bool cxxOperatorArgument = inCxxCallArgument_
                    || (IsCxxOperatorClassOperand(compiler, acc, accumulatorSourceTypeName)
                        && SoleTernaryExpression(andCtxs[i]) != nullptr);
                auto rv = [&] {
                    CxxCallArgumentScope cxxArgumentScope(inCxxCallArgument_, cxxOperatorArgument);
                    return ParseCxxFoldOperand(compiler, [&] {
                        return ParseAndExpression(andCtxs[i], ResultUse::Value);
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
                CxxFoldSretScope foldSret(compiler, i + 1 < andCtxs.size());
                // A struct operand routes to 'operator^' the way the shift/relational paths do;
                // without it an overloaded receiver reaches the raw integer op and fails the verifier.
                auto* overload = TryBinaryOperatorOverload(acc, "^", rv.value, ctx, lv.elemType,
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
                                                           andCtxs[i], rv.bitfieldStorage);
                if (overload == nullptr && acc != nullptr && rv.value != nullptr
                    && (acc->getType()->isStructTy() || rv.value->getType()->isStructTy()))
                    LogErrorContext(ctx, "no overload of 'operator^' matches the given arguments.");
                if (overload != nullptr)
                {
                    LLVMBackend::NamedVariable resultNV;
                    resultNV.Primary = overload;
                    resultNV.TypeAndValue = compiler->lastCallReturnType;
                    DiagnoseVoidResultConsumed(ctx, resultNV, use, "'operator^'");
                    CarryCxxOperatorResult(ctx, overload, i + 1 < andCtxs.size(), acc,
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
                    if (rightIdentity.empty()) rightIdentity = CxxLiteralOperandIdentity(andCtxs[i]);
                    bool resultUnsigned = BinaryJoinIsUnsigned(
                        lv.isUnsigned, BinaryOperandBits(acc), rv.isUnsigned, BinaryOperandBits(rv.value));
                    const LLVMBackend::TypedValue arithLhs = ArithRunningOperand(arithRunning, acc);
                    acc = compiler->CreateOperation(LLVMBackend::Operation::BitwiseXor, acc, rv.value,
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

        LogErrorContext(ctx, "Exclusive-OR expression has no operands.");
        return {};
    }

