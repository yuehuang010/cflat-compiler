#include "MainListener.h"
#include "CppStructName.h"
#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/SaveAndRestore.h>

// `{}` or `= {}` with no elements: a value-initialization of any field type (the C++-only
// FieldHasEmptyCxxBraceInitializer predicate does not cover a CFlat struct).
static bool FieldIsEmptyBraceDefault(const LLVMBackend::DeclTypeAndValue& field)
{
    const bool emptyAssignmentBrace = field.Initializer != nullptr
        && field.Initializer->LeftBrace() != nullptr
        && field.Initializer->initializerList() == nullptr;
    return emptyAssignmentBrace || field.HasEmptyBareBraceInitializer
        || (field.BraceInitializer != nullptr && field.BraceInitializer->fieldInit().empty());
}

namespace
{
std::string GenericMemberTemplateSignature(CFlatParser::FunctionDefinitionContext* func,
                                           LLVMBackend* compiler)
{
    return GenericFunctionTemplateSignature(func, compiler);
}

// Spellings a generated override uses; the extractor fills them where clang's canonical
// spelling names an unnamed enum (overrideParamTypes / overrideRetType), else the canonical one.
std::string OverrideParamSpelling(const cflat_cinterop::RawCxxMember& raw, size_t index)
{
    if (index < raw.overrideParamTypes.size() && !raw.overrideParamTypes[index].empty())
        return raw.overrideParamTypes[index];
    return raw.paramTypes[index];
}

std::string OverrideRetSpelling(const cflat_cinterop::RawCxxMember& raw)
{
    return raw.overrideRetType.empty() ? raw.retType : raw.overrideRetType.get();
}

struct AggregateTypeScopeGuard
{
    std::vector<std::string>& scopes;
    AggregateTypeScopeGuard(std::vector<std::string>& scopes, const std::string& name)
        : scopes(scopes) { scopes.push_back(name); }
    ~AggregateTypeScopeGuard() { scopes.pop_back(); }
};

bool ShouldWarnImplicitFieldNarrowing(llvm::Value* value, llvm::Type* destinationType,
                                      const std::string& destinationTypeName)
{
    auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
    if (constant == nullptr || destinationType == nullptr || !destinationType->isIntegerTy())
        return true;

    unsigned bits = destinationType->getIntegerBitWidth();
    const std::string& typeName = destinationTypeName;
    bool isUnsigned = typeName == "u8" || typeName == "u16"
        || typeName == "u32" || typeName == "u64" || typeName == "u128"
        || typeName == "c8" || typeName == "c16" || typeName == "c32";
    const llvm::APInt& integer = constant->getValue();
    return isUnsigned ? integer.isNegative() || integer.getActiveBits() > bits
                      : !integer.isSignedIntN(bits);
}

// A scalar field default into simd<T,N> storage splats across the lanes like the declaration
// 'simd<T,N> v = x;'; a bool converts as unsigned (true -> 1).
llvm::Value* SplatFieldDefaultIntoSimd(LLVMBackend& compiler, llvm::Value* value, llvm::Type* destType,
                                       bool srcUnsigned, bool destUnsigned)
{
    auto* vecType = llvm::dyn_cast_or_null<llvm::FixedVectorType>(destType);
    if (vecType == nullptr || value == nullptr
        || !(value->getType()->isIntegerTy() || value->getType()->isFloatingPointTy()))
        return value;
    return compiler.SplatScalarToVectorType(value, vecType,
        srcUnsigned || value->getType()->isIntegerTy(1), destUnsigned);
}

std::string CppStructCxxName(const std::string& name)
{
    return cflat_cinterop::GeneratedCflatStructCxxName(name);
}

std::string CppStructThunkStem(const std::string& name)
{
    return cflat_cinterop::GeneratedCflatStructIdentifier(name);
}
}

// The struct member a `: name(...)` entry spells: a plain identifier, or empty for a base spelling.
static std::string CtorInitializerFieldName(CFlatParser::ConstructorInitializerContext* entry)
{
    auto* base = entry->baseSpecifier();
    return base->Identifier().size() == 1 && base->genericTypeParameters() == nullptr
        ? base->Identifier(0)->getText() : std::string();
}

void MainListener::PrepareLaterCppStructDefinitions(
    CFlatParser::StructDefinitionContext* ctx, const std::string& namespaceName)
{
    auto* compiler = Compiler(ctx);
    auto* external = RuleAs<CFlatParser::ExternalDeclarationContext>(ctx->parent);
    if (external == nullptr || external->parent == nullptr)
        return;

    std::vector<CFlatParser::ExternalDeclarationContext*> siblings;
    if (auto* parent = RuleAs<CFlatParser::TranslationUnitContext>(external->parent))
        siblings = parent->externalDeclaration();
    else if (auto* parent = RuleAs<CFlatParser::NamespaceDefinitionContext>(external->parent))
        siblings = parent->externalDeclaration();
    else if (auto* parent = RuleAs<CFlatParser::IfConstBlockContext>(external->parent))
        siblings = parent->externalDeclaration();
    else if (auto* parent = RuleAs<CFlatParser::ExpectErrorDeclarationContext>(external->parent))
        siblings = parent->externalDeclaration();
    if (siblings.empty())
        return;

    auto current = std::find(siblings.begin(), siblings.end(), external);
    if (current == siblings.end())
        return;
    // Only ParseStructDefinition below changes the answer inside this loop.
    std::optional<std::unordered_set<std::string>> tentativeNames;
    for (++current; current != siblings.end(); ++current)
    {
        auto* future = (*current)->structDefinition();
        if (future == nullptr || preparsedCppStructDefinitions_.contains(future))
            continue;
        const auto annotations = ExtractAnnotations(future->annotationList());
        const bool isCppStruct = !BaseClauseIdentifiers(future).empty()
            || std::any_of(annotations.begin(), annotations.end(),
                           [](const auto& ann) { return ann.Name == "cpp"; });
        const std::string futureName = namespaceName.empty()
            ? future->directDeclarator()->getText()
            : namespaceName + "." + future->directDeclarator()->getText();
        if (!isCppStruct)
            continue;
        if (!tentativeNames) tentativeNames = compiler->TentativeCxxTypeNames();
        if (!tentativeNames->contains(futureName))
            continue;
        preparsedCppStructDefinitions_.insert(future);
        llvm::SaveAndRestore<bool> notAhead(completingAhead_, false);
        ParseStructDefinition(future, {}, namespaceName);
        tentativeNames.reset();
    }
}

// A bitfield declared in the struct is a name a field default may read, though it is packed into a
// storage slot that carries a synthetic `__bfN` name.
static bool DeclaresBitfieldNamed(LLVMBackend* compiler, const std::string& structName,
    const std::string& memberName)
{
    const auto* data = compiler->FindDataStructure(structName);
    return data != nullptr
        && std::any_of(data->Bitfields.begin(), data->Bitfields.end(),
            [&](const auto& bitfield) { return bitfield.Name == memberName; });
}

llvm::Value* MainListener::EmitAggregateFieldInitialization(
        const std::string& structName,
        llvm::StructType*& structType,
        std::vector<LLVMBackend::DeclTypeAndValue>& fields,
        size_t fieldCount,
        llvm::Value* destination,
        CFlatParser::InitializerListContext* braceOverrides,
        bool preservePartialScope,
        bool storeEachField,
        size_t onlyField,
        const CtorFieldInits* ctorList)
{
    auto* compiler = Compiler();
    // A constructor's list reads earlier fields, as C++ does: each one is stored before the next.
    storeEachField = storeEachField || ctorList != nullptr;
    // A struct whose construction is observable builds each field before the next default runs.
    // (An `auto` field retypes the struct mid-walk, so a by-value build of one stays two-pass.)
    storeEachField = storeEachField || (NeedsDeclarationOrderConstruction(structName)
        && (destination != nullptr || std::none_of(fields.begin(), fields.end(),
                [](const auto& field) { return field.TypeName == "auto"; })));
    const size_t skippedLead = onlyField != SIZE_MAX ? onlyField : 0;
    std::vector<llvm::Value*> initializers(skippedLead, nullptr);
    std::vector<char> initializerUnsigned(skippedLead, 0);
    std::vector<char> initializedInPlace(skippedLead, 0);
    std::vector<char> skippedOverride(skippedLead, 1);
    std::vector<llvm::Value*> fieldDestinations(fields.size(), nullptr);
    std::unordered_set<std::string> skippedFields;
    // A field given in the braces never runs its declared default.
    std::unordered_set<std::string> givenFields;
    // `f = {}` / `f()` on a plain CFlat struct field: the seed builds it from its type alone.
    auto seedBuildsEmptyField = [&](const std::string& fieldName) {
        auto field = std::find_if(fields.begin(), fields.end(), [&](const auto& value) {
            return value.VariableName == fieldName;
        });
        if (field != fields.end() && !field->Pointer && !field->ElemPointer
            && !field->IsAlias && !field->IsArrayView && !field->IsFunctionPointer
            && field->ConstArraySize == 0 && field->Rare.get().ConstInnerDimensions.empty()
            && !compiler->IsCxxRecord(field->TypeName)
            && !compiler->IsCoreUniqueType(field->TypeName)
            && !compiler->HasUnavailableNestedCxxDefault(field->TypeName)
            && !compiler->GetDataStructure(structName).IsUnion)
        {
            auto* fieldType = compiler->GetType(*field);
            return fieldType != nullptr && fieldType->isStructTy();
        }
        return false;
    };
    if (ctorList != nullptr)
        for (const auto& [fieldName, entry] : *ctorList)
        {
            givenFields.insert(fieldName);
            if (!entry->argumentExpressionList()->argumentNamedExpression().empty()
                || !seedBuildsEmptyField(fieldName))
                skippedFields.insert(fieldName);
        }
    if (braceOverrides != nullptr)
    {
        for (auto* fi : braceOverrides->fieldInit())
        {
            if (fi->Identifier() == nullptr) continue;
            const std::string fieldName = fi->Identifier()->getText();
            givenFields.insert(fieldName);
            if (fi->initializerList() != nullptr)
            {
                auto field = std::find_if(fields.begin(), fields.end(), [&](const auto& value) {
                    return value.VariableName == fieldName;
                });
                // T[N][M]: each inner dimension is one brace level before the elements.
                bool hasExpressionElement = false;
                auto scanElements = [&](auto&& scanSelf, CFlatParser::InitializerListContext* level,
                                        size_t dimension) -> void {
                    for (auto* element : level->fieldInit())
                    {
                        if (element == nullptr || hasExpressionElement) continue;
                        if (field != fields.end() && dimension < field->Rare.get().ConstInnerDimensions.size())
                        {
                            if (element->initializerList() != nullptr)
                                scanSelf(scanSelf, element->initializerList(), dimension + 1);
                        }
                        else if (element->Identifier() == nullptr && !element->assignmentExpression().empty())
                            hasExpressionElement = true;
                    }
                };
                scanElements(scanElements, fi->initializerList(), 0);
                const bool ctorArrayOverride = hasExpressionElement && field != fields.end()
                    && field->ConstArraySize > 0 && !field->Pointer && !field->ElemPointer
                    && !field->IsArrayView && !compiler->IsCxxRecord(field->TypeName)
                    && !compiler->HasForeignNontrivialCxxField(field->TypeName)
                    && CflatStructNeedsCtorConstruction(field->TypeName);
                if (field != fields.end()
                    && ((explicitNoArgConstructors_.count(field->TypeName) != 0
                            && !ctorArrayOverride)
                        || (ctorArrayOverride && destination == nullptr)))
                    continue;
            }
            // `f = {}` on a plain CFlat struct field: the seed builds it once, like an omitted field.
            // Every other empty brace stays with the override arm.
            if (fi->initializerList() == nullptr && fi->assignmentExpression().empty()
                && seedBuildsEmptyField(fieldName))
                continue;
            skippedFields.insert(fieldName);
        }
    }
    // In-place construction: fields without an initializer read as 0, like the value seed below.
    // An unsized type (a by-value member declared later) stores with alignment 1, raised once it
    // is sized: asking its layout now would cache it with the member still opaque.
    if (onlyField != SIZE_MAX) {}
    else if (destination != nullptr && structType->isSized())
        compiler->builder->CreateStore(llvm::Constant::getNullValue(structType), destination);
    else if (destination != nullptr)
        compiler->RecordUnsizedAlignFixup(compiler->builder->CreateAlignedStore(
            llvm::Constant::getNullValue(structType), destination, llvm::Align(1)), structType);
    // A field initializer that unwinds destroys the fields already built.
    std::optional<LLVMBackend::UnwindPartialScope> partialFields;
    if (!preservePartialScope)
        partialFields.emplace(*compiler);
    llvm::Value* structValue = nullptr;
    auto emitExplicitNoArgNestedOverride = [&](unsigned fieldIndex) {
        if (destination == nullptr || braceOverrides == nullptr) return;
        const auto& field = fields[fieldIndex];
        if (explicitNoArgConstructors_.count(field.TypeName) == 0
            && !(field.ConstArraySize > 0 && !field.Pointer && !field.ElemPointer
                 && !field.IsArrayView && !compiler->IsCxxRecord(field.TypeName)
                 && CflatStructNeedsCtorConstruction(field.TypeName)))
            return;
        for (auto* fi : braceOverrides->fieldInit())
        {
            if (fi == nullptr || fi->Identifier() == nullptr
                || fi->Identifier()->getText() != field.VariableName
                || fi->initializerList() == nullptr)
                continue;
            if (field.ConstArraySize == 0 && fieldIndex < fieldDestinations.size()
                && fieldDestinations[fieldIndex] != nullptr)
            {
                auto* fieldDestination = fieldDestinations[fieldIndex];
                compiler->NoteBraceNestedSlot(fieldDestination, destination, field.VariableName);
                EmitFieldInitializer(fieldDestination, field.TypeName, fi->initializerList(),
                                     false, nullptr, false,
                                     fieldDestination, &field.TypeName);
            }
            else
            {
                const bool fieldAlreadyBuilt = field.ConstArraySize > 0 && !field.Pointer
                    && !field.ElemPointer && !field.IsArrayView;
                EmitFieldInitializer(destination, structName, braceOverrides, !fieldAlreadyBuilt,
                                     &field.VariableName);
            }
            return;
        }
    };
    auto storeField = [&](unsigned index) {
        if (index >= structType->getNumElements())
            return;
        llvm::Value* rvalue = initializers[index];
        llvm::Value* const firstPassValue = rvalue;
        auto* destType = structType->getTypeAtIndex(index);
        auto& field = fields[index];
        if (index < skippedOverride.size() && skippedOverride[index])
            return;
        if (destination != nullptr && initializedInPlace[index])
        {
            emitExplicitNoArgNestedOverride(index);
            return;
        }
        llvm::Value* fieldDestination = nullptr;
        if (destination != nullptr)
            fieldDestination = compiler->builder->CreateStructGEP(
                structType, destination, index, field.VariableName);
        // The Slot entry and the nested override must name the same field address, or the
        // nested suspend misses the entry and the whole field object is unwound twice.
        if (index < fieldDestinations.size())
            fieldDestinations[index] = fieldDestination;
        if (rvalue == nullptr && (destType->isStructTy() || destType->isArrayTy()))
        {
            if (destType->isArrayTy()
                && (fieldCount != SIZE_MAX
                    || !compiler->HasUnavailableNestedCxxDefault(field.TypeName)))
                rvalue = GenerateDefaultValue(field);
            else if (destType->isArrayTy())
                return;
            else if (compiler->GetFunction(field.TypeName))
            {
                // The callee takes sret for a native in-place ctor too (IsNativeValueConstructor).
                const bool armFieldSret = fieldDestination != nullptr && !field.Pointer
                    && !field.IsAlias && !field.IsArrayView
                    && (compiler->ReturnsViaInPlaceSret(field.TypeName)
                        || (!compiler->IsCxxRecord(field.TypeName)
                            && compiler->IsNativeValueConstructor(field.TypeName,
                                LLVMBackend::TypeAndValue{ .TypeName = field.TypeName }, {})));
                if (armFieldSret)
                {
                    compiler->pendingCxxSretDest_ = fieldDestination;
                    compiler->pendingCxxSretTypeName_ = field.TypeName;
                    compiler->pendingCxxSretReturn_ = true;
                    compiler->pendingCxxSretForFixedArray_ = true;
                }
                rvalue = compiler->CreateOverloadedFunctionCall(field.TypeName, {}, true);
                const bool initializedDirectly = armFieldSret
                    && compiler->pendingCxxSretDest_ == nullptr;
                if (armFieldSret)
                {
                    compiler->pendingCxxSretDest_ = nullptr;
                    compiler->pendingCxxSretTypeName_.clear();
                    compiler->pendingCxxSretReturn_ = false;
                    compiler->pendingCxxSretForFixedArray_ = false;
                }
                if (initializedDirectly)
                {
                    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                fieldDestination, field.TypeName);
                    emitExplicitNoArgNestedOverride(index);
                    return;
                }
            }
            else
                rvalue = llvm::Constant::getNullValue(destType);
        }
        if (rvalue == nullptr)
            return;

        rvalue = SplatFieldDefaultIntoSimd(*compiler, rvalue, destType,
            index < initializerUnsigned.size() && initializerUnsigned[index] != 0,
            field.IsUnsignedInteger() != -1);
        rvalue = compiler->Upconvert(rvalue, destType,
            index < initializerUnsigned.size() && initializerUnsigned[index] != 0);
        if (rvalue->getType() != destType)
        {
            if (destType->isStructTy())
            {
                // A field default of another type would be dropped: refuse, do not default-construct.
                if (firstPassValue != nullptr && firstPassValue->getType()->isStructTy() && !(llvm::isa<llvm::Constant>(firstPassValue)
                        && llvm::cast<llvm::Constant>(firstPassValue)->isNullValue()))
                    compiler->LogErrorMessage(
                        "cannot initialize field '{}' of type '{}' from a value of another type - the value "
                        "would be dropped and the field default-constructed instead",
                        { field.VariableName, field.TypeName });
                if (compiler->GetFunction(field.TypeName))
                    rvalue = compiler->CreateOverloadedFunctionCall(field.TypeName, {}, true);
                else
                    rvalue = llvm::Constant::getNullValue(destType);
            }
            else
            {
                compiler->RefuseImplicitFloatToInt(rvalue, destType, field.IsUnsignedInteger() != -1);
                if (ShouldWarnImplicitFieldNarrowing(rvalue, destType, field.TypeName))
                    compiler->LogWarning(std::format(
                        "implicit narrowing to '{}' in field '{}' - use an explicit cast",
                        SpellType(*compiler, field), field.VariableName));
                // A `bool` field default that tests an owner frees it here: no statement end follows.
                const auto testedMark = compiler->MarkOwnedTemps();
                rvalue = compiler->CreateCast(rvalue, destType, false, field.IsUnsignedInteger() != -1);
                compiler->FlushOwnedTempsSince(testedMark, nullptr);
            }
        }
        if (rvalue->getType() == destType)
        {
            if (destination != nullptr)
                compiler->builder->CreateStore(rvalue, fieldDestination);
            else
                structValue = compiler->CreateInsertValue(structValue, rvalue, index);
            if (rvalue != firstPassValue)
                compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Value, rvalue,
                                            field.TypeName);
            if (destination != nullptr)
                emitExplicitNoArgNestedOverride(index);
        }
    };
    if (storeEachField && destination == nullptr)
        structValue = llvm::Constant::getNullValue(structType);
    const size_t firstField = onlyField != SIZE_MAX ? onlyField : 0;
    for (size_t fieldIndex = firstField; fieldIndex < fields.size() && fieldIndex < fieldCount;
         ++fieldIndex)
    {
        // A given field replaces the declaration initializer: work on a copy without it.
        LLVMBackend::DeclTypeAndValue emptyBraceCopy;
        auto* fieldSlot = &fields[fieldIndex];
        if (givenFields.count(fieldSlot->VariableName) != 0)
        {
            emptyBraceCopy = *fieldSlot;
            emptyBraceCopy.Initializer = nullptr;
            emptyBraceCopy.BraceInitializer = nullptr;
            emptyBraceCopy.HasEmptyBareBraceInitializer = false;
            fieldSlot = &emptyBraceCopy;
        }
        auto& field = *fieldSlot;
        if (skippedFields.count(field.VariableName) != 0)
        {
            if (ctorList != nullptr)
                EmitCtorListFieldInit(destination, structName, field.VariableName,
                                      ctorList->at(field.VariableName));
            else if (destination != nullptr)
                EmitFieldInitializer(destination, structName, braceOverrides, true,
                                     &field.VariableName);
            initializers.push_back(nullptr);
            initializerUnsigned.push_back(0);
            initializedInPlace.push_back(0);
            skippedOverride.push_back(1);
            continue;
        }
        // An omitted default under a brace list runs as its own function: the struct's names,
        // earlier fields through `this`, its own full expression.
        if (braceOverrides != nullptr && destination != nullptr && HasNonConstantFieldDefault(field))
            if (auto* defaultFn = compiler->GetFunction(FieldDefaultFunctionName(structName, fieldIndex)))
            {
                compiler->CreateCallOrInvoke(defaultFn->getFunctionType(), defaultFn, { destination },
                                             true, "", true);
                if (!field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView)
                {
                    auto* built = compiler->builder->CreateStructGEP(
                        structType, destination, (unsigned)fieldIndex, field.VariableName);
                    if (auto* fieldType = compiler->GetType(field); fieldType->isArrayTy())
                    {
                        llvm::Type* elemTy = nullptr;
                        const uint64_t n = compiler->PeelFixedArrayType(fieldType, elemTy);
                        compiler->NoteUnwindArrayPrefix(built, elemTy, compiler->builder->getInt64(n),
                                                        field.TypeName);
                    }
                    else
                        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                    built, field.TypeName);
                }
                initializers.push_back(nullptr);
                initializerUnsigned.push_back(0);
                initializedInPlace.push_back(0);
                skippedOverride.push_back(1);
                continue;
            }
        llvm::Value* fieldDestination = nullptr;
        if (destination != nullptr && fieldIndex < structType->getNumElements())
            fieldDestination = compiler->builder->CreateStructGEP(
                structType, destination, (unsigned)fieldIndex, field.VariableName);
        fieldDestinations[fieldIndex] = fieldDestination;
        // A native ctor that may capture `this` builds the child in its field slot, never a
        // copied temporary. A field with no initializer is armed by the store pass below.
        const bool nativeFieldCtor = !compiler->ReturnsViaInPlaceSret(field.TypeName)
            && FieldDefaultBuildsInSlot(field) && HasNativeInPlaceField({ field });
        // A braced C++-class array field builds its elements in its own slot: a temporary array
        // would be bit-copied, and a self-referential element (`Self[2] s = {1, 2}`) would dangle.
        const bool cxxArrayBraceSlot = fieldDestination != nullptr && !field.Pointer
            && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize > 0 && FieldDefaultBraceList(field) != nullptr
            && (compiler->IsCxxRecord(field.TypeName)
                || compiler->IsLoweredCFlatOnlyStruct(field.TypeName));
        // An expression default of such a class arms its own slot, per call site or `?:` arm.
        const bool localRulesInit = fieldDestination != nullptr && field.Initializer != nullptr
            && field.Initializer->assignmentExpression() != nullptr && FieldTakesLocalCxxRules(field)
            && FieldDefaultBraceList(field) == nullptr;
        const bool armFieldSret = cxxArrayBraceSlot || (!localRulesInit && fieldDestination != nullptr
            && !field.Pointer && !field.IsAlias && !field.IsArrayView && field.ConstArraySize == 0
            && (nativeFieldCtor || (compiler->ReturnsViaInPlaceSret(field.TypeName)
            && (FieldDefaultBraceList(field) != nullptr || field.Initializer == nullptr
                || FieldHasEmptyCxxBraceInitializer(field)
                || FieldInitializerIsSingleCall(field.Initializer->assignmentExpression())))));
        bool initializedArrayInPlace = false;
        // `= default` on a C++-field array is built in place like a field with no initializer:
        // a bit-copied temporary would move a self-referential member (std::list sentinel).
        // `= {}` on a C++-class array value-initializes each element, the same per-slot default.
        // `{}` value-initializes each element through the default constructor only when cflat can
        // call one; a list-only class keeps the element list path.
        const auto defaultCtorCallable = [&]() {
            std::string bindError;
            compiler->TryBindCxxImplicitDefaultCtor(field.TypeName, bindError);
            return compiler->FindCxxDefaultCtor(field.TypeName) != nullptr;
        };
        const bool emptyAssignBrace = field.Initializer != nullptr
            && field.Initializer->LeftBrace() != nullptr && field.Initializer->initializerList() == nullptr
            && (compiler->IsLoweredCFlatOnlyStruct(field.TypeName)
                || (compiler->IsCxxRecord(field.TypeName) && defaultCtorCallable()));
        const bool inPlaceCxxArrayDefault = field.Initializer != nullptr
            && (field.Initializer->Default() != nullptr || emptyAssignBrace) && fieldDestination != nullptr
            && !field.Pointer && !field.IsArrayView && field.ConstArraySize > 0
            && (fieldCount != SIZE_MAX || !compiler->HasUnavailableNestedCxxDefault(field.TypeName))
            && HasGlobalCxxFieldDefaultConstruction(field);
        if (armFieldSret)
        {
            compiler->pendingCxxSretDest_ = fieldDestination;
            compiler->pendingCxxSretTypeName_ = field.TypeName;
            compiler->pendingCxxSretReturn_ = true;
            compiler->pendingCxxSretForFixedArray_ = true;
        }
        llvm::Value* rvalue = nullptr;
        bool fieldSrcUnsigned = false;
        bool builtInPlace = false;
        auto* braceList = FieldDefaultBraceList(field);
        // A [cpp] struct member holding a native ctor field: its C++ default ctor runs in the slot.
        bool builtByCxxCtor = false;
        if (fieldDestination != nullptr && !field.Pointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && braceList == nullptr
            && (field.Initializer == nullptr || field.Initializer->Default() != nullptr)
            && compiler->CppStructHoldsInPlaceField(field.TypeName))
        {
            GlobalScopeGuard defaultCtorScope(global_scope);
            builtByCxxCtor = EmitNontrivialCxxDefaultAt(fieldDestination, field);
        }
        // `{}` on a CFlat struct value-initializes it: its own default constructor, built in place.
        const bool emptyStructBrace = braceList == nullptr && FieldIsEmptyBraceDefault(field)
            && field.ConstArraySize == 0 && fieldDestination != nullptr && !field.Pointer
            && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
            && !compiler->IsCxxRecord(field.TypeName)
            && compiler->GetFunction(field.TypeName) != nullptr && compiler->GetType(field) != nullptr
            && compiler->GetType(field)->isStructTy();
        if (builtByCxxCtor) {}
        else if (emptyStructBrace)
        {
            GlobalScopeGuard fieldInitScope(global_scope);
            rvalue = EmitStructDefaultInto(fieldDestination, field.TypeName);
            builtInPlace = rvalue == nullptr;
        }
        else if (braceList != nullptr || FieldHasEmptyCxxBraceInitializer(field))
        {
            GlobalScopeGuard fieldInitScope(global_scope);
            rvalue = ParseFieldDefaultBraceInitializer(structName, field, braceList,
                armFieldSret ? fieldDestination : nullptr);
            if (cxxArrayBraceSlot && compiler->pendingCxxSretDest_ == nullptr)
                initializedArrayInPlace = true;
        }
        else if (field.Initializer != nullptr)
        {
            auto* assignmentExpression = field.Initializer->assignmentExpression();
            // A C++ class field is built in its own slot when the destination is in memory.
            const bool cxxSlot = fieldDestination != nullptr && !field.Pointer && !field.ElemPointer
                && !field.IsAlias && !field.IsArrayView && field.ConstArraySize == 0
                && (compiler->IsCxxRecord(field.TypeName) || FieldTakesLocalCxxRules(field));
            if (assignmentExpression != nullptr)
            {
                rvalue = ParseFieldDefaultInitializer(
                    structName, field, assignmentExpression, &fieldSrcUnsigned,
                    cxxSlot ? fieldDestination : nullptr, &builtInPlace);
                if (field.TypeName == "auto" && rvalue != nullptr)
                {
                    field.TypeName = rvalue->getType()->getStructName();
                    structType = compiler->CreateStructType(structName, fields);
                }
            }
            else if (field.Initializer->Default() != nullptr && !inPlaceCxxArrayDefault)
            {
                GlobalScopeGuard fieldInitScope(global_scope);
                // An arm already set by armFieldSret belongs to the caller; only an unarmed slot is ours.
                const bool ownArm = cxxSlot && compiler->pendingCxxSretDest_ == nullptr;
                if (ownArm)
                {
                    compiler->pendingCxxSretDest_ = fieldDestination;
                    compiler->pendingCxxSretTypeName_ = field.TypeName;
                    compiler->pendingCxxSretReturn_ = true;
                    compiler->pendingCxxSretForFixedArray_ = true;
                }
                rvalue = GenerateDefaultValue(field);
                if (ownArm)
                {
                    builtInPlace = compiler->pendingCxxSretDest_ == nullptr && rvalue == nullptr;
                    compiler->pendingCxxSretDest_ = nullptr;
                    compiler->pendingCxxSretTypeName_.clear();
                    compiler->pendingCxxSretReturn_ = false;
                    compiler->pendingCxxSretForFixedArray_ = false;
                }
            }
        }
        // A field already built in its slot is not defaulted again: a second temporary would leak.
        // A bitfield storage word takes the declared defaults of the bitfields packed into it.
        if (rvalue == nullptr && field.IsBitfieldStorage)
        {
            std::vector<std::string> wordMembers;
            bool givenMember = false;
            if ((braceOverrides != nullptr || ctorList != nullptr) && destination != nullptr)
                if (const auto* data = compiler->FindDataStructure(structName))
                    for (const auto& bitfield : data->Bitfields)
                        if (bitfield.StorageFieldIndex == fieldIndex)
                        {
                            wordMembers.push_back(bitfield.Name);
                            givenMember = givenMember || givenFields.count(bitfield.Name) != 0;
                        }
            if (givenMember || !field.BitfieldDefaults.empty())
            {
                llvm::Type* storageType = structType->getTypeAtIndex((unsigned)fieldIndex);
                // A brace list emits these defaults in the caller, so the struct's namespace is set here.
                auto defaultNamespaceName = [&]() -> std::string {
                    if (braceOverrides == nullptr || field.BitfieldDefaults.empty())
                        return compiler->GetCurrentNamespace();
                    std::string name = NamespaceNameFromContext(
                        nullptr, field.BitfieldDefaults.front().Initializer);
                    const size_t dot = structName.substr(0, structName.find('$')).rfind('.');
                    // `import ... namespace N` leaves no namespace node in the tree.
                    if (name.empty() && dot != std::string::npos)
                        name = compiler->ResolveNamespace(structName.substr(0, dot), true);
                    return name;
                };
                if (givenMember)
                {
                    // Every bitfield of the word in declaration order: a given one is written in its
                    // place, as a skipped plain field is; an omitted one takes its default.
                    llvm::Value* slot = compiler->builder->CreateStructGEP(structType, destination,
                        (unsigned)fieldIndex);
                    for (const auto& name : wordMembers)
                    {
                        if (givenFields.count(name) != 0)
                        {
                            if (ctorList != nullptr)
                                EmitCtorListFieldInit(destination, structName, name, ctorList->at(name));
                            else
                                EmitFieldInitializer(destination, structName, braceOverrides, true, &name);
                            continue;
                        }
                        // Only a default reads the struct under construction; a given value is the caller's.
                        GlobalScopeGuard bitfieldScope(global_scope);
                        LLVMBackend::NamespaceScope defaultNamespace(compiler, defaultNamespaceName());
                        WalkThisFrame walkThis(compiler, structName, destination, structType);
                        for (const auto& member : field.BitfieldDefaults)
                            if (member.Name == name)
                                if (auto* placed = EmitBitfieldMemberDefault(structName, member, storageType))
                                    MergeBitfieldBits(slot, storageType, member, placed);
                    }
                    initializers.push_back(nullptr);
                    initializerUnsigned.push_back(0);
                    initializedInPlace.push_back(0);
                    skippedOverride.push_back(1);
                    continue;
                }
                // The bitfield defaults read the struct under construction through `this`, in a frame
                // of their own so the caller's scope is untouched.
                GlobalScopeGuard bitfieldScope(global_scope);
                LLVMBackend::NamespaceScope defaultNamespace(compiler, defaultNamespaceName());
                WalkThisFrame walkThis(compiler, structName, destination, structType);
                llvm::Value* slot = storeEachField && destination != nullptr
                    ? compiler->builder->CreateStructGEP(structType, destination, (unsigned)fieldIndex)
                    : nullptr;
                rvalue = EmitBitfieldStorageDefault(structName, field, storageType, slot);
            }
        }
        if (rvalue == nullptr && !builtByCxxCtor && !initializedArrayInPlace && !builtInPlace)
        {
            auto* fieldType = compiler->GetType(field);
            if ((field.Initializer == nullptr || inPlaceCxxArrayDefault)
                && FieldDefaultBraceList(field) == nullptr
                && fieldDestination != nullptr && fieldType != nullptr && fieldType->isArrayTy())
            {
                if (fieldCount != SIZE_MAX
                    || !compiler->HasUnavailableNestedCxxDefault(field.TypeName))
                {
                    GlobalScopeGuard fieldInitScope(global_scope);
                    EmitFixedArrayDefaultInit(fieldDestination, field);
                    initializedArrayInPlace = true;
                }
            }
            else if (field.Initializer == nullptr && FieldDefaultBraceList(field) == nullptr
                && !FieldHasEmptyCxxBraceInitializer(field)
                && !field.Pointer && fieldType != nullptr && fieldType->isStructTy()
                && compiler->IsCxxRecord(field.TypeName)
                && (compiler->CxxElementNeedsDefaultConstruction(field.TypeName)
                    || compiler->HasNonPublicCxxDefaultCtor(field.TypeName)))
            {
                // C++ default-initializes a class member even when the field has no `= default`.
                // A SIZE_MAX fieldCount is the synthesized ctor body, emitted at declaration time;
                // leave an unavailable member zeroed there and diagnose at a real construction.
                std::string ctorError;
                compiler->TryBindCxxImplicitDefaultCtor(field.TypeName, ctorError);
                if (ctorError.empty()
                    && compiler->FindCxxDefaultCtor(field.TypeName) != nullptr)
                {
                    GlobalScopeGuard defaultCtorScope(global_scope);
                    rvalue = GenerateDefaultValue(field);
                }
                else if (fieldCount != SIZE_MAX && !ctorError.empty())
                    compiler->LogErrorMessage("{}", { ctorError });
                else if (fieldCount != SIZE_MAX)
                {
                    const auto* cxxInfo = compiler->GetCxxClassInfo(field.TypeName);
                    compiler->LogErrorMessage(
                        "C++ class '{}' has no default constructor cflat can call{}",
                        { compiler->DisplayCxxClassName(field.TypeName),
                          cxxInfo != nullptr && cxxInfo->hasDeletedDefaultCtor
                              ? " (it is deleted)" : "" });
                }
            }
            else if (fieldType != nullptr && fieldType->isArrayTy())
            {
                GlobalScopeGuard fieldInitScope(global_scope);
                rvalue = GenerateDefaultValue(field);
            }
        }
        const bool initializedDirectly = initializedArrayInPlace || builtByCxxCtor || builtInPlace
            || (armFieldSret && compiler->pendingCxxSretDest_ == nullptr);
        if (armFieldSret)
        {
            compiler->pendingCxxSretDest_ = nullptr;
            compiler->pendingCxxSretTypeName_.clear();
            compiler->pendingCxxSretReturn_ = false;
            compiler->pendingCxxSretForFixedArray_ = false;
        }
        initializers.push_back(rvalue);
        initializerUnsigned.push_back(fieldSrcUnsigned ? 1 : 0);
        initializedInPlace.push_back(initializedDirectly ? 1 : 0);
        skippedOverride.push_back(0);
        if (initializedDirectly)
        {
            if (initializedArrayInPlace)
            {
                llvm::Type* elemTy = nullptr;
                const uint64_t n = compiler->PeelFixedArrayType(
                    compiler->GetType(field), elemTy);
                compiler->NoteUnwindArrayPrefix(fieldDestination, elemTy,
                    compiler->builder->getInt64(n), field.TypeName);
            }
            else
                compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                            fieldDestination, field.TypeName);
        }
        if (!initializedDirectly)
            compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Value, rvalue,
                                        field.TypeName);
        // Defaults that name members read the object: store before the next one runs.
        if (storeEachField)
            storeField((unsigned)fieldIndex);
    }

    if (!storeEachField || destination != nullptr)
        structValue = llvm::Constant::getNullValue(structType);
    for (unsigned index = 0; !storeEachField && index < initializers.size(); ++index)
        storeField(index);
    return structValue;
}

bool MainListener::FieldDefaultBuildsInSlot(const LLVMBackend::DeclTypeAndValue& field)
{
    if (FieldDefaultBraceList(field) != nullptr || FieldHasEmptyCxxBraceInitializer(field))
        return true;
    return field.Initializer != nullptr && !FieldHasEmptyCxxBraceInitializer(field)
        && (field.Initializer->Default() != nullptr
            || FieldInitializerIsSingleCall(field.Initializer->assignmentExpression()));
}

bool MainListener::HasNativeInPlaceField(const std::vector<LLVMBackend::DeclTypeAndValue>& fields)
{
    auto* compiler = Compiler();
    return std::any_of(fields.begin(), fields.end(), [&](const auto& field) {
        return !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
            && !field.IsFunctionPointer && !field.IsInterface
            && (compiler->CppStructHoldsInPlaceField(field.TypeName)
                || (!compiler->IsCxxRecord(field.TypeName)
                    && compiler->IsNativeValueConstructor(field.TypeName,
                        LLVMBackend::TypeAndValue{ .TypeName = field.TypeName }, {})));
    });
}

llvm::Value* MainListener::ComputeAggregateFieldDefault(
        const std::string& structName,
        llvm::StructType*& structType,
        std::vector<LLVMBackend::DeclTypeAndValue>& fields,
        size_t fieldIndex,
        bool& fieldSrcUnsigned,
        llvm::Value* structPtr)
{
    auto* compiler = Compiler();
    auto& typeValue = fields[fieldIndex];
    auto initializer = typeValue.Initializer;
    llvm::Value* rvalue = nullptr;
    fieldSrcUnsigned = false;
    auto* braceList = FieldDefaultBraceList(typeValue);
    if (braceList != nullptr || FieldHasEmptyCxxBraceInitializer(typeValue))
    {
        // Clear stale file-scope state so this body's stores and calls become instructions.
        GlobalScopeGuard defaultCtorScope(global_scope);
        rvalue = ParseFieldDefaultBraceInitializer(structName, typeValue, braceList);
    }
    else if (initializer != nullptr)
    {
        auto assignmentExpression = initializer->assignmentExpression();
        if (assignmentExpression != nullptr)
        {
            rvalue = ParseFieldDefaultInitializer(
                structName, typeValue, assignmentExpression, &fieldSrcUnsigned);
            if (typeValue.TypeName == "auto")
            {
                typeValue.TypeName = rvalue->getType()->getStructName();
                structType = compiler->CreateStructType(structName, fields);
            }
        }
        else if (initializer->Default() != nullptr)
        {
            // This default is generated for the aggregate body, not as a file-scope initializer.
            GlobalScopeGuard defaultCtorScope(global_scope);
            rvalue = GenerateDefaultValue(typeValue);
        }
    }
    if (rvalue == nullptr && compiler->GetType(typeValue)->isArrayTy()
        && !compiler->HasUnavailableNestedCxxDefault(typeValue.TypeName))
    {
        GlobalScopeGuard defaultCtorScope(global_scope);
        rvalue = GenerateDefaultValue(typeValue);
    }
    if (rvalue == nullptr && typeValue.IsInlineAggregateField
        && typeValue.Initializer == nullptr && !typeValue.Pointer)
    {
        GlobalScopeGuard defaultCtorScope(global_scope);
        rvalue = GenerateDefaultValue(typeValue);
    }
    if (rvalue == nullptr && typeValue.Initializer == nullptr
        && FieldDefaultBraceList(typeValue) == nullptr && !typeValue.Pointer
        && compiler->IsCxxRecord(typeValue.TypeName)
        && (compiler->CxxElementNeedsDefaultConstruction(typeValue.TypeName)
            || compiler->HasNonPublicCxxDefaultCtor(typeValue.TypeName)))
    {
        // Defer missing-ctor errors until a caller actually default-constructs this type.
        std::string ctorError;
        compiler->TryBindCxxImplicitDefaultCtor(typeValue.TypeName, ctorError);
        if (ctorError.empty()
            && compiler->FindCxxDefaultCtor(typeValue.TypeName) != nullptr)
        {
            GlobalScopeGuard defaultCtorScope(global_scope);
            rvalue = GenerateDefaultValue(typeValue);
        }
    }
    if (rvalue == nullptr && typeValue.IsBitfieldStorage && !typeValue.BitfieldDefaults.empty())
    {
        GlobalScopeGuard bitfieldScope(global_scope);
        rvalue = EmitBitfieldStorageDefault(structName, typeValue,
            structType->getTypeAtIndex((unsigned)fieldIndex),
            structPtr != nullptr
                ? compiler->builder->CreateStructGEP(structType, structPtr, (unsigned)fieldIndex)
                : nullptr);
    }
    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Value,
                                rvalue, typeValue.TypeName);
    return rvalue;
}

llvm::Value* MainListener::EmitBitfieldMemberDefault(const std::string& structName,
        const LLVMBackend::BitfieldDefault& member, llvm::Type* storageType)
{
    auto* compiler = Compiler();
    // Each default is an expression of the struct's scope, truncated to its width at its offset.
    LLVMBackend::DeclTypeAndValue memberField;
    memberField.TypeName = member.TypeName;
    memberField.VariableName = member.Name;
    memberField.Initializer = member.Initializer;
    llvm::Value* value = nullptr;
    bool srcUnsigned = false;
    if (auto* expression = member.Initializer->assignmentExpression(); expression != nullptr)
        value = ParseFieldDefaultInitializer(structName, memberField, expression, &srcUnsigned);
    else if (auto* list = member.Initializer->initializerList(); list != nullptr)
        value = ParseFieldDefaultBraceInitializer(structName, memberField, list);
    if (value == nullptr) return nullptr;
    // Convert to the declared type as a plain field does (bool is a truth test), then widen.
    auto* memberType = compiler->GetType(memberField);
    value = compiler->Upconvert(value, memberType, srcUnsigned);
    if (value->getType() != memberType)
    {
        compiler->RefuseImplicitFloatToInt(value, memberType, member.IsUnsigned);
        value = compiler->CreateCast(value, memberType, !srcUnsigned, member.IsUnsigned);
    }
    value = compiler->CreateCast(value, storageType, !member.IsUnsigned, member.IsUnsigned);
    const uint64_t mask = member.BitWidth >= 64 ? ~0ULL : ((1ULL << member.BitWidth) - 1);
    return compiler->builder->CreateShl(
        compiler->builder->CreateAnd(value, llvm::ConstantInt::get(storageType, mask)),
        member.BitOffset);
}

void MainListener::MergeBitfieldBits(llvm::Value* slot, llvm::Type* storageType,
        const LLVMBackend::BitfieldDefault& member, llvm::Value* placed)
{
    auto* compiler = Compiler();
    const uint64_t mask = member.BitWidth >= 64 ? ~0ULL : ((1ULL << member.BitWidth) - 1);
    const uint64_t bits = mask << member.BitOffset;
    auto* current = compiler->builder->CreateLoad(storageType, slot);
    auto* kept = compiler->builder->CreateAnd(current, llvm::ConstantInt::get(storageType, ~bits));
    compiler->builder->CreateStore(compiler->builder->CreateOr(kept, placed), slot);
}

llvm::Value* MainListener::EmitBitfieldStorageDefault(const std::string& structName,
        const LLVMBackend::DeclTypeAndValue& storage, llvm::Type* storageType,
        llvm::Value* storageSlot)
{
    auto* compiler = Compiler();
    llvm::Value* word = nullptr;
    for (const auto& member : storage.BitfieldDefaults)
    {
        llvm::Value* placed = EmitBitfieldMemberDefault(structName, member, storageType);
        if (placed == nullptr) continue;
        word = word == nullptr ? placed : compiler->builder->CreateOr(word, placed);
        // A later default of this word reads the bits an earlier one stored, through `this`.
        if (storageSlot != nullptr) MergeBitfieldBits(storageSlot, storageType, member, placed);
    }
    return word;
}

llvm::Value* MainListener::ResolveAggregateFieldValue(
        llvm::StructType* structType,
        std::vector<LLVMBackend::DeclTypeAndValue>& fields,
        size_t fieldIndex,
        llvm::Value* rvalue,
        bool fieldSrcUnsigned)
{
    auto* compiler = Compiler();
    auto& typeValue = fields[fieldIndex];
    llvm::Value* const firstPassValue = rvalue;
    auto* destType = structType->getTypeAtIndex((unsigned)fieldIndex);
    if (rvalue == nullptr && (destType->isStructTy() || destType->isArrayTy()))
    {
        std::string fieldTypeName = typeValue.TypeName;
        if (destType->isArrayTy())
            rvalue = GenerateDefaultValue(typeValue);
        else if (compiler->GetFunction(fieldTypeName))
            // forceRoot is an exact-key lookup; a namespace walk could select a sibling type's ctor.
            rvalue = compiler->CreateOverloadedFunctionCall(fieldTypeName, {}, true);
        else
            rvalue = llvm::Constant::getNullValue(destType);
    }
    if (rvalue == nullptr && typeValue.IsBitfieldStorage)
        rvalue = llvm::Constant::getNullValue(destType);
    if (rvalue == nullptr)
        return nullptr;
    rvalue = SplatFieldDefaultIntoSimd(*compiler, rvalue, destType, fieldSrcUnsigned,
        typeValue.IsUnsignedInteger() != -1);
    rvalue = compiler->Upconvert(rvalue, destType, fieldSrcUnsigned);
    if (rvalue->getType() != destType)
    {
        if (destType->isStructTy())
        {
            // A field default of another type would be dropped: refuse, do not default-construct.
            if (firstPassValue != nullptr && firstPassValue->getType()->isStructTy() && !(llvm::isa<llvm::Constant>(firstPassValue)
                    && llvm::cast<llvm::Constant>(firstPassValue)->isNullValue()))
                compiler->LogErrorMessage(
                    "cannot initialize field '{}' of type '{}' from a value of another type - the value "
                    "would be dropped and the field default-constructed instead",
                    { typeValue.VariableName, typeValue.TypeName });
            std::string fieldTypeName = typeValue.TypeName;
            if (compiler->GetFunction(fieldTypeName))
                // forceRoot is an exact-key lookup; a namespace walk could select a sibling type's ctor.
                rvalue = compiler->CreateOverloadedFunctionCall(fieldTypeName, {}, true);
            else
                rvalue = llvm::Constant::getNullValue(destType);
        }
        else
        {
            compiler->RefuseImplicitFloatToInt(rvalue, destType,
                typeValue.IsUnsignedInteger() != -1);
            if (ShouldWarnImplicitFieldNarrowing(rvalue, destType, typeValue.TypeName))
                compiler->LogWarning(std::format(
                    "implicit narrowing to '{}' in field '{}' - use an explicit cast",
                    SpellType(*compiler, typeValue), typeValue.VariableName));
            // A `bool` field default that tests an owner frees it here: no statement end follows.
            const auto testedMark = compiler->MarkOwnedTemps();
            rvalue = compiler->CreateCast(rvalue, destType, false,
                typeValue.IsUnsignedInteger() != -1);
            compiler->FlushOwnedTempsSince(testedMark, nullptr);
        }
    }
    if (rvalue != firstPassValue)
        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Value,
                                    rvalue, typeValue.TypeName);
    return rvalue;
}

bool MainListener::CflatStructNeedsCtorConstruction(const std::string& typeName, int depth)
{
    if (explicitNoArgConstructors_.count(typeName) != 0) return true;
    if (depth > 32) return false;
    auto* compiler = Compiler();
    const auto data = compiler->GetDataStructure(typeName);
    if (data.StructType == nullptr || data.IsUnion) return false;
    for (const auto& field : data.StructFields)
    {
        if (field.Pointer || field.ElemPointer || field.IsAlias || field.IsArrayView
            || field.IsFunctionPointer || field.TypeName == typeName
            || compiler->IsCxxRecord(field.TypeName))
            continue;
        if (CflatStructNeedsCtorConstruction(field.TypeName, depth + 1)) return true;
    }
    return false;
}

// True when a parse tree holds a postfix ++/-- (`int id = g++;`).
bool MainListener::ExpressionHasPostfixIncDec(antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return false;
    if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node))
        for (auto* child : postfix->children)
            if (auto* token = TreeAs<antlr4::tree::TerminalNode>(child);
                token != nullptr && (token->getSymbol()->getType() == CFlatParser::PlusPlus
                    || token->getSymbol()->getType() == CFlatParser::MinusMinus))
                return true;
    for (auto* child : node->children)
        if (ExpressionHasPostfixIncDec(child)) return true;
    return false;
}

// A constant default: literals and operators only (no name, call, `new`, ++/--, interpolation).
bool MainListener::IsConstantFieldDefault(antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return true;
    if (auto* token = TreeAs<antlr4::tree::TerminalNode>(node))
    {
        const auto type = token->getSymbol()->getType();
        if (type == CFlatParser::Identifier || type == CFlatParser::PlusPlus
            || type == CFlatParser::MinusMinus || type == CFlatParser::New) return false;
        return type != CFlatParser::StringLiteral || token->getText().find('{') == std::string::npos;
    }
    // `.name = value` in a brace list: the designator is not a read.
    const bool designated = RuleAs<CFlatParser::FieldInitContext>(node) != nullptr;
    for (auto* child : node->children)
    {
        if (designated && TreeAs<antlr4::tree::TerminalNode>(child) != nullptr) continue;
        if (!IsConstantFieldDefault(child)) return false;
    }
    return true;
}

// `new T` / `new T()`: no argument of its own.
bool MainListener::IsBareNewDefault(antlr4::tree::ParseTree* node)
{
    while (node != nullptr)
    {
        if (auto* allocation = RuleAs<CFlatParser::NewExpressionContext>(node))
            return (allocation->argumentExpressionList() == nullptr
                    || allocation->argumentExpressionList()->argumentNamedExpression().empty())
                && allocation->assignmentExpression() == nullptr
                && allocation->initializerList() == nullptr;
        const bool emptyCall = node->children.size() == 3
            && TreeAs<antlr4::tree::TerminalNode>(node->children[1]) != nullptr
            && TreeAs<antlr4::tree::TerminalNode>(node->children[2]) != nullptr;
        if (node->children.size() != 1 && !emptyCall) return false;
        node = node->children[0];
    }
    return false;
}

bool MainListener::HasNonConstantFieldDefault(const LLVMBackend::DeclTypeAndValue& field)
{
    if (auto* list = FieldDefaultBraceList(field)) return !IsConstantFieldDefault(list);
    return field.Initializer != nullptr && field.Initializer->assignmentExpression() != nullptr
        && !IsConstantFieldDefault(field.Initializer->assignmentExpression());
}

/*
 * C++ aggregate initialization runs field by field in declaration order and never runs the default
 * of a given field. True when that is observable: a default is not a constant, or (for the order of
 * a ctor's walk) a by-value member has a written ctor. A brace list over a struct that has its own
 * written constructor keeps construct-then-replace when the only effect is a member's ctor or a
 * `new T()` default; the constructors of its member types do not matter here.
 */
bool MainListener::NeedsDeclarationOrderConstruction(const std::string& typeName, bool forBraces,
        int depth)
{
    // Each type is walked once per query: a shared field type would otherwise be re-walked per path.
    std::unordered_set<std::string> visited;
    const bool keepsReplace = forBraces && Compiler()->HasUserConstructor(typeName);
    auto walk = [&](auto&& self, const std::string& name, int level) -> bool {
        if (level > 32 || !visited.insert(name).second) return false;
        auto* compiler = Compiler();
        const auto data = compiler->GetDataStructure(name);
        if (data.StructType == nullptr || data.IsUnion || IsOpaqueCxxRecord(name)) return false;
        for (const auto& field : data.StructFields)
        {
            const bool bareNew = forBraces && field.Initializer != nullptr
                && IsBareNewDefault(field.Initializer->assignmentExpression());
            if (bareNew ? !keepsReplace : HasNonConstantFieldDefault(field)) return true;
            // A bitfield's default lives in its storage slot; a non-constant one orders the same way.
            if (field.IsBitfieldStorage && std::any_of(field.BitfieldDefaults.begin(),
                    field.BitfieldDefaults.end(), [&](const auto& member) {
                        LLVMBackend::DeclTypeAndValue memberField;
                        memberField.Initializer = member.Initializer;
                        return HasNonConstantFieldDefault(memberField); }))
                return true;
            if (field.Pointer || field.ElemPointer || field.IsAlias || field.IsArrayView
                || field.IsFunctionPointer || field.TypeName == name
                || compiler->IsCoreUniqueType(field.TypeName))
                continue;
            if (compiler->HasUserNoArgConstructor(field.TypeName))
            {
                if (keepsReplace) continue;
                return true;
            }
            if (self(self, field.TypeName, level + 1)) return true;
        }
        return false;
    };
    return walk(walk, typeName, depth);
}

// A C++ record only its own constructor can build.
bool MainListener::IsOpaqueCxxRecord(const std::string& typeName)
{
    return Compiler()->IsCxxRecord(typeName) && braceAggregateCppStructs_.count(typeName) == 0;
}

std::string MainListener::FieldDefaultFunctionName(const std::string& structName, size_t fieldIndex)
{
    return structName + ".__fielddefault_" + std::to_string(fieldIndex);
}

/*
 * One `void f(S* this)` per non-constant field default, built in the struct's own context, for a
 * brace list that omits the field. Same field walk as the default ctor, restricted to one field.
 */
void MainListener::EmitFieldDefaultFunctions(const std::string& structName,
        llvm::StructType* structType, std::vector<LLVMBackend::DeclTypeAndValue> fields)
{
    auto* compiler = Compiler();
    if (structType == nullptr || IsOpaqueCxxRecord(structName)) return;
    for (size_t fieldIndex = 0; fieldIndex < fields.size(); ++fieldIndex)
    {
        const std::string functionName = FieldDefaultFunctionName(structName, fieldIndex);
        if (!HasNonConstantFieldDefault(fields[fieldIndex])
            || compiler->GetFunction(functionName) != nullptr) continue;
        LLVMBackend::TypeAndValue voidReturn;
        voidReturn.TypeName = "void";
        LLVMBackend::DeclTypeAndValue thisParam;
        thisParam.TypeName = structName;
        thisParam.VariableName = structName + "__";
        thisParam.Pointer = true;
        auto* function = compiler->CreateFunctionDefinition(functionName, voidReturn, { thisParam });
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        llvm::Value* self = function->getArg(0);
        compiler->RegisterThisPointer(thisParam, self, structType);
        EmitAggregateFieldInitialization(structName, structType, fields, fieldIndex + 1, self,
                                         nullptr, false, true, fieldIndex);
        compiler->CreateReturnCall(nullptr);
        compiler->CreateBlockBreak(nullptr, true);
    }
}

llvm::Value* MainListener::EmitFreshBraceValue(const std::string& typeName,
        CFlatParser::InitializerListContext* list)
{
    if (!CanFreshBraceInitializeAggregate(typeName, list)) return nullptr;
    auto* compiler = Compiler(list);
    auto* slot = compiler->CreateAlloca(compiler->GetDataStructure(typeName).StructType);
    return EmitFreshBraceInitializeAggregate(slot, typeName, list, false) ? slot : nullptr;
}

bool MainListener::CanFreshBraceInitializeAggregate(
        const std::string& typeName,
        CFlatParser::InitializerListContext* list,
        bool force)
{
    if (list == nullptr || list->fieldInit().empty()) return false;
    const auto fieldInits = list->fieldInit();
    const bool hasNamedField = std::any_of(fieldInits.begin(), fieldInits.end(),
        [](auto* fi) { return fi != nullptr && fi->Identifier() != nullptr; });
    if (!hasNamedField) return false;
    auto* compiler = Compiler(list);
    auto data = compiler->GetDataStructure(typeName);
    if (data.StructType == nullptr || data.IsUnion) return false;
    auto isDirectMoveValue = [](auto&& self, antlr4::tree::ParseTree* node) -> bool {
        while (node != nullptr)
        {
            if (RuleAs<CFlatParser::MoveExpressionContext>(node) != nullptr)
                return true;
            // `c ? move a : move b` moves whichever source it selects, like a direct move.
            if (auto* cond = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
                cond != nullptr && cond->expression() != nullptr
                && cond->conditionalExpression() != nullptr)
                return self(self, cond->expression()) && self(self, cond->conditionalExpression());
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
                primary != nullptr && primary->expression() != nullptr
                && primary->children.size() == 3)
            {
                node = primary->expression();
                continue;
            }
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr || rule->children.size() != 1) return false;
            node = rule->children[0];
        }
        return false;
    };
    const bool hasDropBearingOverride = std::any_of(fieldInits.begin(), fieldInits.end(),
        [&](auto* fi) {
            if (fi == nullptr || fi->Identifier() == nullptr
                || fi->assignmentExpression().empty())
                return false;
            auto* initExpr = fi->assignmentExpression()[0];
            if (!isDirectMoveValue(isDirectMoveValue, initExpr))
                return false;
            const std::string fieldName = fi->Identifier()->getText();
            auto field = std::find_if(data.StructFields.begin(), data.StructFields.end(),
                [&](const auto& value) { return value.VariableName == fieldName; });
            return field != data.StructFields.end() && !field->Pointer && !field->ElemPointer
                && !field->IsUnique && !compiler->IsCoreUniqueType(field->TypeName)
                && !field->IsAlias && !field->IsArrayView && !field->IsFunctionPointer
                && !compiler->IsCxxRecord(field->TypeName)
                && !compiler->HasForeignNontrivialCxxField(field->TypeName)
                && compiler->HasNonTrivialDestructor(field->TypeName);
        });
    const bool needsOrder = NeedsDeclarationOrderConstruction(typeName, /*forBraces*/ true);
    if ((explicitNoArgConstructors_.count(typeName) != 0
            && !compiler->IsImmovableCFlatStruct(typeName))
        || IsOpaqueCxxRecord(typeName)
        || (compiler->GetFunction(typeName) == nullptr && !hasDropBearingOverride
            && !needsOrder))
        return false;
    auto containsCtorArrayOverride = [&](auto&& self, const std::string& targetType,
                                         CFlatParser::InitializerListContext* targetList,
                                         unsigned depth) -> bool {
        if (targetList == nullptr || depth >= 32) return false;
        auto targetData = compiler->GetDataStructure(targetType);
        if (targetData.StructType == nullptr || targetData.IsUnion) return false;
        for (auto* fi : targetList->fieldInit())
        {
            if (fi == nullptr || fi->Identifier() == nullptr || fi->initializerList() == nullptr)
                continue;
            const std::string fieldName = fi->Identifier()->getText();
            auto field = std::find_if(targetData.StructFields.begin(), targetData.StructFields.end(),
                [&](const auto& value) { return value.VariableName == fieldName; });
            if (field == targetData.StructFields.end()) continue;
            const bool ctorArray = field->ConstArraySize > 0 && !field->Pointer
                && !field->ElemPointer && !field->IsArrayView
                && !compiler->IsCxxRecord(field->TypeName)
                && !compiler->HasForeignNontrivialCxxField(field->TypeName)
                && CflatStructNeedsCtorConstruction(field->TypeName);
            if (ctorArray)
            {
                // Each inner dimension is one brace level (T[N][M]: rows, then elements).
                auto elementLevel = [&](auto&& levelSelf, CFlatParser::InitializerListContext* level,
                                        size_t dimension) -> bool {
                    for (auto* element : level->fieldInit())
                    {
                        if (element == nullptr) continue;
                        if (dimension < field->Rare.get().ConstInnerDimensions.size())
                        {
                            if (element->initializerList() != nullptr
                                && levelSelf(levelSelf, element->initializerList(), dimension + 1))
                                return true;
                            continue;
                        }
                        if (element->Identifier() == nullptr && !element->assignmentExpression().empty())
                            return true;
                        if (FieldInitIsBraceElement(element)
                            && self(self, field->TypeName, element->initializerList(), depth + 1))
                            return true;
                    }
                    return false;
                };
                if (elementLevel(elementLevel, fi->initializerList(), 0)) return true;
            }
            else if (field->ConstArraySize > 0 && !field->Pointer && !field->ElemPointer
                && !field->IsArrayView && !compiler->IsCxxRecord(field->TypeName))
            {
                for (auto* element : fi->initializerList()->fieldInit())
                    if (FieldInitIsBraceElement(element)
                        && self(self, field->TypeName, element->initializerList(), depth + 1))
                        return true;
            }
            if (!field->Pointer && !field->ElemPointer && !field->IsAlias
                && !field->IsArrayView && !field->IsFunctionPointer
                && !compiler->IsCxxRecord(field->TypeName)
                && field->ConstArraySize == 0 && field->Rare.get().ConstInnerDimensions.empty()
                && self(self, field->TypeName, fi->initializerList(), depth + 1))
                return true;
        }
        return false;
    };
    const bool hasCtorArrayOverride = containsCtorArrayOverride(
        containsCtorArrayOverride, typeName, list, 0);
    // A named `f = {}` needs the seed to build f once; the value-then-override path would build it twice.
    const bool hasEmptyFieldBrace = std::any_of(fieldInits.begin(), fieldInits.end(),
        [](auto* fi) { return fi != nullptr && fi->Identifier() != nullptr
            && fi->initializerList() == nullptr && fi->assignmentExpression().empty(); });
    const bool immovableCtor = explicitNoArgConstructors_.count(typeName) != 0
        && compiler->IsImmovableCFlatStruct(typeName);
    if (!force && !hasEmptyFieldBrace && !hasCtorArrayOverride && !hasDropBearingOverride
        && !needsOrder
        && !immovableCtor
        && !compiler->IsImmovableCFlatStruct(typeName)
        && !compiler->HasForeignNontrivialCxxField(typeName)) return false;
    return true;
}

bool MainListener::EmitFreshBraceInitializeAggregate(
        llvm::Value* destination,
        const std::string& typeName,
        CFlatParser::InitializerListContext* list,
        bool force)
{
    if (destination == nullptr || !CanFreshBraceInitializeAggregate(typeName, list, force))
        return false;
    auto* compiler = Compiler(list);
    auto data = compiler->GetDataStructure(typeName);
    auto fields = data.StructFields;
    auto* structType = data.StructType;
    if (explicitNoArgConstructors_.count(typeName) != 0
        && compiler->IsImmovableCFlatStruct(typeName))
    {
        if (EmitStructDefaultInto(destination, typeName) != nullptr)
            LogErrorContext(list, std::format(
                "cannot construct immovable type '{}' directly in its destination",
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName })));
        EmitFieldInitializer(destination, typeName, list, false);
        return true;
    }
    // Keep already-built omitted fields live while the explicit field expressions run.
    LLVMBackend::UnwindPartialScope building(*compiler);
    EmitAggregateFieldInitialization(typeName, structType, fields, fields.size(), destination,
                                     list, true);
    // Preserve diagnostics for malformed entries that were not handled by a field pass.
    for (auto* fi : list->fieldInit())
    {
        if (fi == nullptr) continue;
        if (fi->Identifier() == nullptr)
        {
            LogErrorContext(fi, std::format(
                "positional initializers are not supported for struct type '{}'; use 'field = value'",
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName })));
            continue;
        }
        const std::string fieldName = fi->Identifier()->getText();
        auto field = std::find_if(fields.begin(), fields.end(), [&](const auto& value) {
            return value.VariableName == fieldName;
        });
        // A given bitfield was written with its storage word, in declaration order.
        if (field == fields.end() && !DeclaresBitfieldNamed(compiler, typeName, fieldName))
            EmitFieldInitializer(destination, typeName, list, true, &fieldName);
    }
    return true;
}

// True until the members of a type are declared: it has no layout yet, or it is an instance laid out alone
// before whose full pass is still at its nested definitions and fields.
bool MainListener::LacksMembers(const std::string& typeName)
{
        auto found = compilerLLVM->dataStructures.find(typeName);
        if (found == compilerLLVM->dataStructures.end() || found->second.StructType == nullptr) return false;
        if (found->second.StructType->isOpaque()) return true;
        if (membersUndeclared_.empty()) return false;
        for (std::string owner = typeName;; owner.resize(owner.rfind('.')))
        {
            if (membersUndeclared_.contains(owner)) return true;
            if (owner.rfind('.') == std::string::npos) return false;
        }
}

bool MainListener::GenericMemberNeedsDeferredBody(antlr4::ParserRuleContext* member)
{
        if (member == nullptr) return false;
        auto* compiler = Compiler(member);
        using LocalAliasScope = std::unordered_map<std::string, bool>;
        std::vector<LocalAliasScope> localAliasScopes;

        auto localAlias = [&](const std::string& name) -> const bool* {
            for (auto it = localAliasScopes.rbegin(); it != localAliasScopes.rend(); ++it)
                if (auto found = it->find(name); found != it->end()) return &found->second;
            return nullptr;
        };
        auto resolveAliasWithoutMaterializing = [&](std::string name)
        {
            for (size_t depth = 0; depth < 16; ++depth)
            {
                const std::string* target = nullptr;
                for (auto frame = compiler->aliasScopeStack_.rbegin();
                     frame != compiler->aliasScopeStack_.rend() && target == nullptr; ++frame)
                    if (auto found = frame->typeAliases.find(name); found != frame->typeAliases.end())
                        target = &found->second;
                if (target == nullptr)
                    target = compiler->FindFirstVisibleScoped(compiler->typeAliases, name);
                if (target == nullptr || *target == name) break;
                name = *target;
            }
            return name;
        };

        auto isOpaqueName = [&](const std::string& spelling)
        {
            if (spelling.empty()) return false;
            std::string name = compiler->ResolveQualifiedName(spelling);
            bool wasSubstituted = false;
            if (auto substituted = activeTypeSubstitutions.find(name);
                substituted != activeTypeSubstitutions.end())
            {
                name = substituted->second;
                wasSubstituted = true;
            }
            if (!wasSubstituted)
                if (const bool* alias = localAlias(spelling)) return *alias;
            if (name.starts_with("alias ")) name.erase(0, 6);
            while (!name.empty() && name.back() == '*') name.pop_back();
            if (name.ends_with("[]")) return false;
            name = resolveAliasWithoutMaterializing(name);
            auto found = compiler->dataStructures.find(name);
            if (found == compiler->dataStructures.end() || found->second.StructType == nullptr)
            {
                if (!structScopeStack.empty())
                {
                    std::string nestedName = structScopeStack.back() + "." + name;
                    found = compiler->dataStructures.find(nestedName);
                }
            }
            return found != compiler->dataStructures.end() && LacksMembers(found->first);
        };
        auto isOpaqueMemberAlias = [&](CFlatParser::MemberTypeSpecifierContext* memberType)
        {
            auto* owner = memberType == nullptr ? nullptr : memberType->memberTypeOwner();
            if (owner == nullptr || owner->genericTypeParameters() == nullptr) return false;
            std::string ownerText = owner->getText();
            std::string base = ownerText.substr(0, ownerText.find('<'));
            base = compiler->ResolveQualifiedName(base);
            auto* args = owner->genericTypeParameters()->typeParameterList();
            if (args == nullptr) return false;
            auto entries = args->typeParameterEntry();
            for (const auto& [ownerName, aliasFrame] : compiler->aggregateAliasScopes_)
            {
                if (MangledBase(ownerName) != base) continue;
                bool matches = true;
                for (size_t i = 0; i < entries.size(); ++i)
                {
                    auto* entry = entries[i];
                    auto* type = entry->typeSpecifier();
                    auto* generic = type == nullptr ? nullptr : type->genericIdentifier();
                    if (generic == nullptr || generic->Identifier() == nullptr
                        || generic->genericTypeParameters() != nullptr || entry->pointer() != nullptr
                        || entry->arrayTypeSuffix() != nullptr)
                    {
                        matches = false;
                        break;
                    }
                    std::string argName = generic->Identifier()->getText();
                    argName = compiler->ResolveQualifiedName(argName);
                    if (auto substituted = activeTypeSubstitutions.find(argName);
                        substituted != activeTypeSubstitutions.end())
                        argName = substituted->second;
                    else
                        argName = resolveAliasWithoutMaterializing(argName);
                    LLVMBackend::TypeAndValue argType{ .TypeName = argName };
                    if (MangledGenericArgument(*compiler, ownerName, i) != MangleType(*compiler, argType))
                    {
                        matches = false;
                        break;
                    }
                }
                if (!matches) continue;
                for (auto* member : memberType->memberTypeMember())
                    if (member->genericTypeParameters() == nullptr)
                        if (auto alias = aliasFrame.typeAliases.find(member->memberNameToken()->getText());
                        alias != aliasFrame.typeAliases.end())
                            return isOpaqueName(alias->second);
            }
            return false;
        };

        std::function<bool(CFlatParser::TypeSpecifierContext*)> isOpaqueTypeSpecifier;
        std::function<bool(CFlatParser::TypeNameContext*)> isOpaqueTypeName;
        std::function<bool(CFlatParser::DeclarationSpecifiersContext*)> isOpaqueDeclarationType;
        isOpaqueTypeName = [&](CFlatParser::TypeNameContext* typeName)
        {
            if (typeName == nullptr) return false;
            auto* specifiers = typeName->specifierQualifierList();
            if (specifiers == nullptr) return false;
            bool indirect = typeName->abstractDeclarator() != nullptr
                && (typeName->abstractDeclarator()->pointer() != nullptr
                    || (typeName->abstractDeclarator()->arrayTypeSuffix() != nullptr
                        && typeName->abstractDeclarator()->arrayTypeSuffix()->arrayDimSpec()
                            ->assignmentExpression().empty()));
            if (indirect) return false;
            for (auto* specifier : specifiers->typeSpecifier())
                if (isOpaqueTypeSpecifier(specifier)) return true;
            return false;
        };
        auto isOpaqueGenericType = [&](const std::string& spelledBase,
                                       CFlatParser::GenericTypeParametersContext* params,
                                       CFlatParser::TypeSpecifierContext* useSite)
        {
            if (params == nullptr || params->typeParameterList() == nullptr) return false;
            std::vector<std::string> args;
            for (auto* entry : params->typeParameterList()->typeParameterEntry())
            {
                // This probe also sees dead arms; resolving such an argument would queue the next level.
                if (ExpandsActiveTemplate(entry)) return false;
                args.push_back(ResolveTypeArgEntry(entry));
            }
            const std::string templateBase = ResolveGenericTemplateSpellingAtScope(
                compiler, spelledBase, args, EnclosingAggregateScopesFromContext(compiler, useSite),
                useSite, spelledBase, false);
            // An unresolved spelling (a non-generic name given template arguments) is refused elsewhere.
            if (templateBase.empty()) return false;
            compiler->CompleteCxxTemplateTypeArgs(templateBase, args);
            return LacksMembers(MangleGenericInstance(*compiler, templateBase, args));
        };
        isOpaqueTypeSpecifier = [&](CFlatParser::TypeSpecifierContext* typeSpecifier)
        {
            if (typeSpecifier == nullptr) return false;
            if (auto* nested = typeSpecifier->typeName()) return isOpaqueTypeName(nested);
            if (auto* generic = typeSpecifier->genericIdentifier())
            {
                if (auto* args = generic->genericTypeParameters())
                {
                    auto* list = args->typeParameterList();
                    if (list != nullptr)
                        for (auto* entry : list->typeParameterEntry())
                        {
                            if (entry->typeSpecifier() == nullptr || entry->pointer() != nullptr
                                || entry->arrayTypeSuffix() != nullptr) continue;
                            if (isOpaqueTypeSpecifier(entry->typeSpecifier())) return true;
                        }
                    return isOpaqueGenericType(generic->Identifier()->getText(), args, typeSpecifier);
                }
                return generic->Identifier() != nullptr
                    && isOpaqueName(generic->Identifier()->getText());
            }
            if (auto* qualified = typeSpecifier->qualifiedGenericIdentifier())
            {
                if (auto* args = qualified->genericTypeParameters())
                {
                    auto* list = args->typeParameterList();
                    if (list != nullptr)
                        for (auto* entry : list->typeParameterEntry())
                        {
                            if (entry->typeSpecifier() == nullptr || entry->pointer() != nullptr
                                || entry->arrayTypeSuffix() != nullptr) continue;
                            if (isOpaqueTypeSpecifier(entry->typeSpecifier())) return true;
                        }
                    std::string base = qualified->Identifier() == nullptr
                        ? std::string{} : qualified->Identifier()->getText();
                    for (auto* member : qualified->memberNameToken())
                        base += "." + member->getText();
                    return isOpaqueGenericType(std::move(base), args, typeSpecifier);
                }
                return isOpaqueName(qualified->getText());
            }
            if (auto* memberType = typeSpecifier->memberTypeSpecifier())
                return isOpaqueMemberAlias(memberType);
            if (auto* tuple = typeSpecifier->tupleTypeSpecifier())
            {
                if (tuple->tupleTypePackEntry() != nullptr)
                    return isOpaqueTypeSpecifier(tuple->tupleTypePackEntry()->typeSpecifier());
                for (auto* entry : tuple->tupleTypeEntry())
                    if (entry->pointer() == nullptr && entry->arrayTypeSuffix() == nullptr
                        && isOpaqueTypeSpecifier(entry->typeSpecifier())) return true;
            }
            return false;
        };
        isOpaqueDeclarationType = [&](CFlatParser::DeclarationSpecifiersContext* specs)
        {
            if (specs == nullptr) return false;
            for (auto* spec : specs->declarationSpecifier())
            {
                auto* type = spec->typeSpecifier();
                if (type == nullptr) continue;
                const std::string softWord = type->getText();
                if (softWord == "alias" || softWord == "adopt" || softWord == "bond"
                    || softWord == "unique" || softWord == "manifest" || softWord == "application"
                    || softWord == "virtual" || softWord == "override") continue;
                if (spec->pointer() != nullptr || spec->Question() != nullptr) continue;
                auto* suffix = spec->arrayTypeSuffix();
                if (suffix != nullptr && suffix->arrayDimSpec()->assignmentExpression().empty()) continue;
                if (isOpaqueTypeSpecifier(type)) return true;
            }
            return false;
        };

        bool incompleteByValue = false;
        CFlatParser::CompoundStatementContext* body = nullptr;
        if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(member))
        {
            body = function->compoundStatement();
            incompleteByValue = isOpaqueDeclarationType(function->declarationSpecifiers());
            if (auto* parameterList = function->parameterTypeList() == nullptr
                    ? nullptr : function->parameterTypeList()->parameterList())
                for (auto* parameter : parameterList->parameterDeclaration())
                    incompleteByValue = incompleteByValue
                        || isOpaqueDeclarationType(parameter->declarationSpecifiers());
        }
        else if (auto* destructor = RuleAs<CFlatParser::DestructorDefinitionContext>(member))
            body = destructor->compoundStatement();

        bool incompleteLocal = false;
        std::function<void(antlr4::tree::ParseTree*)> scanLocals = [&](antlr4::tree::ParseTree* node)
        {
            // Blocks, using and declarations all span two or more tokens.
            if (node == nullptr || incompleteLocal || !antlr4::RuleContext::is(*node)
                || SpansOneToken(node))
                return;
            if (RuleAs<CFlatParser::ExpectErrorStatementContext>(node) != nullptr
                || RuleAs<CFlatParser::ExpectErrorDeclarationContext>(node) != nullptr)
                return;
            if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(node))
            {
                localAliasScopes.emplace_back();
                for (auto* child : compound->children) scanLocals(child);
                localAliasScopes.pop_back();
                return;
            }
            if (auto* usingDecl = RuleAs<CFlatParser::UsingDeclarationContext>(node))
            {
                if (usingDecl->Identifier() != nullptr && !localAliasScopes.empty())
                {
                    bool opaque = false;
                    auto* suffix = usingDecl->arrayTypeSuffix();
                    const bool isView = suffix != nullptr
                        && suffix->arrayDimSpec()->assignmentExpression().empty();
                    if (usingDecl->pointer() == nullptr && !isView
                        && usingDecl->typeSpecifier() != nullptr)
                        opaque = isOpaqueTypeSpecifier(usingDecl->typeSpecifier());
                    localAliasScopes.back()[usingDecl->Identifier()->getText()] = opaque;
                }
                return;
            }
            if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
            {
                if (isOpaqueDeclarationType(declaration->declarationSpecifiers()))
                    incompleteLocal = true;
                if (incompleteLocal) return;
            }
            for (auto* child : node->children) scanLocals(child);
        };
        if (!incompleteByValue) scanLocals(body);
        if (!incompleteByValue && !incompleteLocal) return false;
        return true;
}

void MainListener::DeferGenericMemberBody(antlr4::ParserRuleContext* member,
    antlr4::ParserRuleContext* aggregate, const std::string& ownerName,
    DeferredGenericMemberKind kind, const std::string& nameOverride,
    bool suppliesNoArgCtor, size_t cppCtorIndex, bool hasExplicitNoArgCtor,
    bool waitForEnclosingLayout)
{
        DeferredGenericMemberBody deferred = CaptureMemberContext(aggregate, ownerName);
        deferred.kind = kind;
        deferred.function = RuleAs<CFlatParser::FunctionDefinitionContext>(member);
        deferred.destructor = RuleAs<CFlatParser::DestructorDefinitionContext>(member);
        deferred.nameOverride = nameOverride;
        deferred.suppliesNoArgCtor = suppliesNoArgCtor;
        deferred.cppCtorIndex = cppCtorIndex;
        deferred.hasExplicitNoArgCtor = hasExplicitNoArgCtor;
        deferred.waitForEnclosingLayout = waitForEnclosingLayout;
        deferred.forDepth = std::exchange(deferringForDepth_, false) && !waitForEnclosingLayout;
        deferredGenericMemberBodies_.push_back(std::move(deferred));
}

MainListener::DeferredGenericMemberBody MainListener::CaptureMemberContext(
    antlr4::ParserRuleContext* aggregate, const std::string& ownerName)
{
        std::string templateName;
        if (auto* structCtx = RuleAs<CFlatParser::StructDefinitionContext>(aggregate))
            for (const auto& [name, ctx] : genericStructTemplates)
                if (ctx == structCtx) { templateName = name; break; }
        if (auto* classCtx = RuleAs<CFlatParser::ClassDefinitionContext>(aggregate))
            for (const auto& [name, ctx] : genericClassTemplates)
                if (ctx == classCtx) { templateName = name; break; }
        auto* compiler = Compiler(aggregate);
        DeferredGenericMemberBody context;
        context.ownerName = ownerName;
        context.declaringNamespace = templateName.empty()
            ? compiler->GetCurrentNamespace() : DeclaringNamespaceOf(compiler, templateName);
        context.typeSubstitutions = activeTypeSubstitutions;
        context.valueSubstitutions = activeValueSubstitutions;
        for (const auto& [name, value] : activeValueSubstitutions)
            if (const auto macro = compiler->GetCompileTimeMacro(name); macro.type.starts_with("value:"))
                context.valueTypes[name] = macro.type.substr(6);
        context.packSubstitutions = activePackSubstitutions;
        context.typeChain = activeTypeChain_;
        context.origin = compiler->gts.activeInstantiationOrigin;
        context.sourceFile = compiler->sourceFileName;
        context.enumSpecialization = compiler->activeGenericEnumSpecialization_;
        // A nested body can name statics of any enclosing instance ("O.G<int>.z" from G's own In).
        // One entry per definition: a recursive instance stacks the same definition once per level.
        for (antlr4::tree::ParseTree* up = aggregate; up != nullptr; up = up->parent)
            if (auto* node = TreeAs<antlr4::ParserRuleContext>(up))
                if (auto instance = compiler->ActiveAggregateInstance(node); !instance.empty())
                    context.enclosingInstances.push_back({ node, std::move(instance) });
        return context;
}

void MainListener::RunInMemberContext(const DeferredGenericMemberBody& context,
    std::optional<bool> globalScope, const std::function<void()>& action)
{
        llvm::SaveAndRestore chainScope(activeTypeChain_,
            context.typeChain != nullptr ? context.typeChain : activeTypeChain_);
        // What else ProcessPendingInstantiations sets up for a body compiled at once.
        auto* compiler = Compiler();
        llvm::SaveAndRestore originScope(compiler->gts.activeInstantiationOrigin, context.origin);
        llvm::SaveAndRestore fileScope(compiler->sourceFileName, context.sourceFile);
        llvm::SaveAndRestore enumScope(compiler->activeGenericEnumSpecialization_, context.enumSpecialization);
        llvm::SaveAndRestore localEnums(compiler->activeLocalEnumScopes_, {});
        llvm::SaveAndRestore deadArm(inUntakenArm_, false);
        auto savedTypes = activeTypeSubstitutions;
        auto savedValues = activeValueSubstitutions;
        auto savedPacks = activePackSubstitutions;
        struct RestoreSubstitutions
        {
            TypeSubstitutionMap& types;
            std::unordered_map<std::string, std::string>& values;
            std::unordered_map<std::string, std::vector<std::string>>& packs;
            TypeSubstitutionMap savedTypes;
            std::unordered_map<std::string, std::string> savedValues;
            std::unordered_map<std::string, std::vector<std::string>> savedPacks;
            ~RestoreSubstitutions()
            {
                types = std::move(savedTypes);
                values = std::move(savedValues);
                packs = std::move(savedPacks);
            }
        } restore{ activeTypeSubstitutions, activeValueSubstitutions, activePackSubstitutions,
                   std::move(savedTypes), std::move(savedValues), std::move(savedPacks) };
        activeTypeSubstitutions = context.typeSubstitutions;
        activeValueSubstitutions = context.valueSubstitutions;
        activePackSubstitutions = context.packSubstitutions;

        GenericValueMacroScope valueMacros(compilerLLVM);
        valueMacros.Park(restore.savedValues);
        for (const auto& [name, value] : activeValueSubstitutions)
        {
            const auto declared = context.valueTypes.find(name);
            valueMacros.Bind(name, value,
                declared != context.valueTypes.end() ? declared->second : std::string{});
        }
        LLVMBackend::NamespaceScope namespaceScope(compilerLLVM, context.declaringNamespace);
        LLVMBackend::AliasScopeGuard aliasScope(compilerLLVM, context.ownerName);
        struct RestoreMemberContext
        {
            std::vector<std::string>& stack;
            bool& globalScope;
            bool wasGlobal;
            RestoreMemberContext(std::vector<std::string>& s, bool& g, const std::string& owner,
                std::optional<bool> wanted) : stack(s), globalScope(g), wasGlobal(g)
            {
                stack.push_back(owner);
                globalScope = wanted.value_or(g);
            }
            ~RestoreMemberContext()
            {
                stack.pop_back();
                globalScope = wasGlobal;
            }
        } memberContext(structScopeStack, global_scope, context.ownerName, globalScope);
        // The enclosing instances name their bare statics again (see SharedStaticOwnerAt).
        auto& activeInstances = Compiler()->activeAggregateInstances_;
        const size_t activeBefore = activeInstances.size();
        auto closeInstances = llvm::make_scope_exit([&] { activeInstances.resize(activeBefore); });
        activeInstances.insert(activeInstances.end(), context.enclosingInstances.begin(),
            context.enclosingInstances.end());
        action();
}

// Compiles a nest's waiting members before its root's own, in the state their own parse had: the root
// off the scope stack, and the instances its fields queued not yet requested.
void MainListener::CompileWaitingNestMembers(size_t first)
{
        const std::string root = structScopeStack.back();
        structScopeStack.pop_back();
        std::vector<PendingInstantiation> held = std::move(pendingInstantiations);
        pendingInstantiations.clear();
        for (const auto& pending : held)
            if (!pending.staticsOnly) instantiatedGenerics.erase(pending.mangledName);
        auto restore = llvm::make_scope_exit([&]
        {
            for (auto& pending : held)
                if (instantiatedGenerics.insert(pending.mangledName).second || pending.staticsOnly)
                    pendingInstantiations.push_back(std::move(pending));
            structScopeStack.push_back(root);
        });
        ProcessDeferredGenericMemberBodies(first, false, {}, true);
}

void MainListener::CompileDepthDeferredBodies()
{
        if (compilingDepthBodies_ || runningInstanceDrains_ != 0) return;
        llvm::SaveAndRestore compiling(compilingDepthBodies_, true);
        ProcessDeferredGenericMemberBodies(0, false, {}, false, true);
}

void MainListener::ProcessDeferredGenericMemberBodies(size_t first, bool enclosingLayoutReady,
    const std::string& ownerPrefix, bool nestStaticsOnly, bool depthOnly)
{
        std::vector<DeferredGenericMemberBody> pending;
        const std::string nestedPrefix = ownerPrefix + ".";
        auto extractPending = [&]()
        {
            for (size_t i = first; i < deferredGenericMemberBodies_.size();)
            {
                if (!ownerPrefix.empty()
                    && deferredGenericMemberBodies_[i].ownerName != ownerPrefix
                    && !deferredGenericMemberBodies_[i].ownerName.starts_with(nestedPrefix))
                {
                    ++i;
                    continue;
                }
                if (depthOnly && !deferredGenericMemberBodies_[i].forDepth)
                {
                    ++i;
                    continue;
                }
                const bool waitsForNest = deferredGenericMemberBodies_[i].waitForNestStatics;
                if (nestStaticsOnly ? !waitsForNest : enclosingLayoutReady
                    && (waitsForNest || !deferredGenericMemberBodies_[i].waitForEnclosingLayout))
                {
                    ++i;
                    continue;
                }
                pending.push_back(std::move(deferredGenericMemberBodies_[i]));
                deferredGenericMemberBodies_.erase(deferredGenericMemberBodies_.begin() + i);
            }
        };
        extractPending();
        size_t next = 0;
        while (next < pending.size())
        {
            auto deferred = std::move(pending[next++]);
            const bool defaultCtor = deferred.kind == DeferredGenericMemberKind::DefaultConstructor;
            RunInMemberContext(deferred, defaultCtor ? std::nullopt : std::optional<bool>(false), [&]()
            {
                if (defaultCtor)
                    deferred.defaultConstructor();
                else if (deferred.kind == DeferredGenericMemberKind::Constructor)
                    ParseConstructorDefinition(deferred.function, deferred.ownerName,
                        deferred.suppliesNoArgCtor, deferred.cppCtorIndex,
                        deferred.hasExplicitNoArgCtor);
                else if (deferred.kind == DeferredGenericMemberKind::Destructor)
                    ParseDestructorDefinition(deferred.destructor, deferred.ownerName);
                else if (deferred.nameOverride.empty())
                    ParseFunctionDefinition(deferred.function, deferred.ownerName);
                else
                    ParseFunctionDefinition(deferred.function, {}, {}, deferred.nameOverride);
            });
            extractPending();
        }
}

void MainListener::exitTranslationUnit(CFlatParser::TranslationUnitContext*)
{
        // Normally none left: the walk asked for every instance a layout done ahead built.
        while (!pendingInstanceStatics_.empty())
            CreateAheadStatics(std::string(pendingInstanceStatics_.front().first));
        ProcessDeferredGenericMemberBodies();
        compilerLLVM->ResolveProvenBorrowSinks();   // sinks no later block item decided
        compilerLLVM->ResolveUniqueAdoptionFacts();
}

std::string MainListener::FindNontrivialCxxTypeForUnionMember(
    const LLVMBackend::DeclTypeAndValue& field,
    std::unordered_set<std::string>& incompleteTypes)
{
    if (field.Pointer || field.ElemPointer || field.IsArrayView) return {};
    auto* compiler = Compiler();
    std::unordered_set<std::string> seen;
    std::function<std::string(const std::string&)> findNontrivialCxxType;
    findNontrivialCxxType = [&](const std::string& typeName) -> std::string {
        if (compiler->HasNontrivialCxxSpecialMembersForUnion(typeName)) return typeName;
        if (!seen.insert(typeName).second) return {};
        auto data = compiler->dataStructures.find(typeName);
        if (data == compiler->dataStructures.end()) return {};
        if (data->second.StructType == nullptr || data->second.StructType->isOpaque())
        {
            incompleteTypes.insert(typeName);
            return {};
        }
        for (const auto& nested : data->second.StructFields)
        {
            if (nested.Pointer || nested.ElemPointer || nested.IsArrayView
                || nested.IsSimd || nested.IsBitfield || nested.IsPadding)
                continue;
            std::string found = findNontrivialCxxType(nested.TypeName);
            if (!found.empty()) return found;
        }
        return {};
    };
    return findNontrivialCxxType(field.TypeName);
}

void MainListener::RecheckPendingNontrivialCxxUnionMembers(const std::string& completedTypeName)
{
    auto* compiler = Compiler();
    for (size_t i = 0; i < pendingNontrivialCxxUnionMembers_.size();)
    {
        auto& pending = pendingNontrivialCxxUnionMembers_[i];
        if (pending.IncompleteTypes.count(completedTypeName) == 0)
        {
            ++i;
            continue;
        }
        std::unordered_set<std::string> incompleteTypes;
        const std::string nontrivialType = FindNontrivialCxxTypeForUnionMember(
            pending.Field, incompleteTypes);
        if (!nontrivialType.empty())
        {
            const PendingNontrivialCxxUnionMember report = pending;
            pendingNontrivialCxxUnionMembers_.erase(std::remove_if(
                pendingNontrivialCxxUnionMembers_.begin(), pendingNontrivialCxxUnionMembers_.end(),
                [&](const auto& item) {
                    return item.UnionName == report.UnionName
                        && item.UnionContext == report.UnionContext;
                }), pendingNontrivialCxxUnionMembers_.end());
            LogErrorContext(report.Context, std::format(
                "union member '{}' has non-trivial C++ type '{}'; C++ class members with "
                "non-trivial special members in unions are not yet supported",
                report.Field.VariableName,
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = nontrivialType })));
            return;
        }
        if (!incompleteTypes.empty())
        {
            pending.IncompleteTypes = std::move(incompleteTypes);
            ++i;
            continue;
        }
        pendingNontrivialCxxUnionMembers_.erase(pendingNontrivialCxxUnionMembers_.begin() + i);
    }
}

void MainListener::ValidateAnonymousMemberNames(
        const std::vector<CFlatParser::AggregateMemberContext*>& members)
{
        if (std::none_of(members.begin(), members.end(), [](auto* member) {
                return member->anonymousAggregateMember() != nullptr
                    || member->nestedAggregateField() != nullptr;
            }))
            return;

        struct MemberName
        {
            std::string Name;
            bool Promoted = false;
            antlr4::ParserRuleContext* Context = nullptr;
        };

        std::function<void(const std::vector<CFlatParser::AggregateMemberContext*>&)> validateScope;
        validateScope = [&](const std::vector<CFlatParser::AggregateMemberContext*>& scope)
        {
            std::vector<MemberName> names;
            std::function<void(const std::vector<CFlatParser::AggregateMemberContext*>&, bool)> collect;
            collect = [&](const std::vector<CFlatParser::AggregateMemberContext*>& current, bool promoted)
            {
                for (auto* member : current)
                {
                    if (auto* declaration = member->declaration())
                    {
                        if (auto* list = declaration->initDeclaratorList())
                            for (auto* init : list->initDeclarator())
                                if (auto* declarator = init->declarator())
                                    if (const std::string name = getDirectDeclName(
                                            declarator->directDeclarator()); !name.empty())
                                        names.push_back({ name, promoted, member });
                    }
                    else if (auto* anonymous = member->anonymousAggregateMember())
                    {
                        if (auto* field = anonymous->directDeclarator())
                        {
                            const std::string name = getDirectDeclName(field);
                            if (!name.empty()) names.push_back({ name, promoted, member });
                        }
                        else
                        {
                            collect(anonymous->aggregateMember(), true);
                        }
                    }
                    else if (auto* nested = member->nestedAggregateField())
                    {
                        const auto fields = nested->directDeclarator();
                        if (fields.size() > 1)
                        {
                            const std::string name = getDirectDeclName(fields[1]);
                            if (!name.empty()) names.push_back({ name, promoted, member });
                        }
                    }
                }
            };
            collect(scope, false);

            std::unordered_map<std::string, MemberName> seen;
            for (const auto& name : names)
            {
                auto [it, inserted] = seen.emplace(name.Name, name);
                if (!inserted && (it->second.Promoted || name.Promoted))
                    LogErrorContext(name.Context,
                        std::format("duplicate member name '{}'", name.Name));
            }

            for (auto* member : scope)
            {
                if (auto* anonymous = member->anonymousAggregateMember())
                    validateScope(anonymous->aggregateMember());
                else if (auto* nested = member->nestedAggregateField())
                    validateScope(nested->aggregateMember());
                else if (auto* nested = member->structDefinition())
                    validateScope(nested->aggregateMember());
                else if (auto* nested = member->classDefinition())
                    validateScope(nested->aggregateMember());
            }
        };
        validateScope(members);
}

LLVMBackend::DeclTypeAndValue MainListener::ParseInlineAggregateField(
        const std::string& ownerName,
        CFlatParser::AggregateMemberContext* member,
        unsigned& anonymousIndex)
{
        auto* compiler = Compiler(member);
        CFlatParser::DirectDeclaratorContext* fieldDeclarator = nullptr;
        CFlatParser::AlignmentSpecifierContext* alignment = nullptr;
        std::vector<CFlatParser::AggregateMemberContext*> nestedMembers;
        bool isUnion = false;
        bool anonymousMemberBody = false;
        std::string typeName;
        CFlatParser::InitializerContext* fieldInitializer = nullptr;

        if (auto* anonymous = member->anonymousAggregateMember())
        {
            isUnion = anonymous->Union() != nullptr;
            alignment = anonymous->alignmentSpecifier();
            nestedMembers = anonymous->aggregateMember();
            fieldDeclarator = anonymous->directDeclarator();
            fieldInitializer = anonymous->initializer();
            anonymousMemberBody = fieldDeclarator == nullptr;
            const std::string syntheticName = "@inline" + std::to_string(anonymousIndex++);
            typeName = ownerName + "." + syntheticName;
        }
        else if (auto* nested = member->nestedAggregateField())
        {
            isUnion = nested->Union() != nullptr;
            alignment = nested->alignmentSpecifier();
            nestedMembers = nested->aggregateMember();
            fieldInitializer = nested->initializer();
            const auto declarators = nested->directDeclarator();
            typeName = ownerName + "." + declarators[0]->getText();
            fieldDeclarator = declarators[1];
        }
        else
        {
            return {};
        }

        std::string fieldName;
        if (auto* anonymous = member->anonymousAggregateMember(); anonymous != nullptr
            && anonymous->directDeclarator() == nullptr)
            fieldName = "@anon" + std::to_string(anonymousIndex - 1);
        else
            fieldName = fieldDeclarator != nullptr
                ? getDirectDeclName(fieldDeclarator) : std::string();

        ParseInlineAggregateBody(typeName, isUnion, nestedMembers, alignment, anonymousIndex,
                                 anonymousMemberBody);
        LLVMBackend::DeclTypeAndValue field;
        field.TypeName = typeName;
        field.VariableName = fieldName;
        field.Initializer = fieldInitializer;
        field.IsAnonymousMember = anonymousMemberBody;
        field.IsInlineAggregateField = true;
        return field;
}

void MainListener::ParseInlineAggregateBody(
        const std::string& typeName,
        bool isUnion,
        const std::vector<CFlatParser::AggregateMemberContext*>& members,
        CFlatParser::AlignmentSpecifierContext* alignment,
        unsigned& anonymousIndex,
        bool anonymousMemberBody)
{
        auto* compiler = Compiler();
        if (anonymousMemberBody)
        {
            for (auto* member : members)
            {
                if (member->ifConstMember() != nullptr)
                    LogErrorContext(member,
                        "if const is not supported inside an anonymous aggregate");

                if (member->functionDefinition() != nullptr
                    || member->destructorDefinition() != nullptr
                    || member->structDefinition() != nullptr
                    || member->classDefinition() != nullptr
                    || member->usingDeclaration() != nullptr
                    || member->lockFieldGroup() != nullptr)
                    LogErrorContext(member,
                        "anonymous aggregate may contain only non-static data members");

                auto* declaration = member->declaration();
                if (declaration == nullptr) continue;
                bool hasStorageClass = false;
                if (auto* declarationSpecifiers = declaration->declarationSpecifiers())
                    for (auto* specifier : declarationSpecifiers->declarationSpecifier())
                        hasStorageClass = hasStorageClass
                            || specifier->storageClassSpecifier() != nullptr;
                bool hasFunctionDeclarator = false;
                if (auto* list = declaration->initDeclaratorList())
                    for (auto* init : list->initDeclarator())
                        if (auto* declarator = init->declarator())
                            hasFunctionDeclarator = hasFunctionDeclarator
                                || declarator->parameterTypeList() != nullptr
                                || declarator->identifierList() != nullptr
                                || declarator->children.size() > 1;
                if (hasStorageClass || hasFunctionDeclarator
                    || declaration->initDeclaratorList() == nullptr
                    || declaration->initDeclaratorList()->initDeclarator().empty())
                    LogErrorContext(member,
                        "anonymous aggregate may contain only non-static data members");
            }
        }

        std::vector<CFlatParser::AggregateMemberContext*> resolvedMembers;
        AppendResolvedMembers(members, resolvedMembers);
        compiler->CreateStructType(typeName, {});
        if (!structScopeStack.empty())
            aggregateParentScopes_[typeName] = structScopeStack.back();
        AggregateTypeScopeGuard typeScope(structScopeStack, typeName);
        RecordAggregateValueMembers(typeName, resolvedMembers);

        for (auto* member : resolvedMembers)
            if (auto* nested = member->structDefinition())
                ParseStructDefinition(nested, {}, typeName);
            else if (auto* nested = member->classDefinition())
                ParseClassDefinition(nested, {}, typeName);

        std::vector<LLVMBackend::DeclTypeAndValue> fields;
        for (auto* member : resolvedMembers)
        {
            if (auto* usingDecl = member->usingDeclaration())
            {
                ParseUsingDeclaration(usingDecl);
                continue;
            }
            if (auto* declaration = member->declaration())
            {
                for (const auto& field : ParseDeclarationList({ declaration }))
                    fields.push_back(field);
            }
            else if (member->anonymousAggregateMember() != nullptr
                || member->nestedAggregateField() != nullptr)
                fields.push_back(ParseInlineAggregateField(typeName, member, anonymousIndex));
        }

        const uint64_t userAlign = alignment != nullptr
            ? ParseAlignmentSpecifier(alignment) : 0;
        if (!LayOutByValueMembers(fields)) return;
        if (isUnion)
            ValidateUnionMemberDefaultInitializers(fields);
        llvm::StructType* structType = isUnion
            ? compiler->CreateUnionType(typeName, std::move(fields), userAlign)
            : compiler->CreateStructType(typeName, std::move(fields), userAlign);

        InlineAggregateBody body{ typeName, isUnion, std::move(resolvedMembers), structType };
        if (inlineBodies_ != nullptr) inlineBodies_->push_back(std::move(body));
        else EmitInlineAggregateBody(body);
}

static std::vector<CFlatParser::FunctionDefinitionContext*> InlineAggregateFunctions(
    const std::vector<CFlatParser::AggregateMemberContext*>& members)
{
        std::vector<CFlatParser::FunctionDefinitionContext*> functions;
        for (auto* member : members)
            if (auto* function = member->functionDefinition()) functions.push_back(function);
        return functions;
}

// The layout of the enclosing instance is set: what the next drain builds may call these.
void MainListener::DeclareInlineAggregateMembers(const std::vector<InlineAggregateBody>& bodies)
{
        auto* compiler = Compiler();
        for (const auto& body : bodies)
        {
            AggregateTypeScopeGuard typeScope(structScopeStack, body.typeName);
            LLVMBackend::TypeAndValue returnType{ .TypeName = body.typeName };
            compiler->CreateFunctionDeclaration(body.typeName, returnType, {});
            PreDeclareInstantiationMembers(compiler, InlineAggregateFunctions(body.members),
                body.typeName.substr(body.typeName.rfind('.') + 1), body.typeName, returnType, false, false);
        }
}

void MainListener::PreRegisterInlineDestructors(const std::vector<InlineAggregateBody>& bodies)
{
        for (const auto& body : bodies)
            if (std::any_of(body.members.begin(), body.members.end(),
                    [](auto* member) { return member->destructorDefinition() != nullptr; }))
                PreRegisterDestructor(body.typeName);
}

static bool IsNoArgListConstructor(CFlatParser::FunctionDefinitionContext* ctor)
{
    return ctor->constructorInitializerList() != nullptr
        && (ctor->parameterTypeList() == nullptr || AllParametersDefaulted(ctor->parameterTypeList()));
}

// The constructors, methods and destructor of an inline aggregate field. In a generic instance this
// runs after the layout: a layout may be parsed twice, so it must emit nothing.
void MainListener::EmitInlineAggregateBody(const InlineAggregateBody& body)
{
        auto* compiler = Compiler();
        const std::string& typeName = body.typeName;
        const bool isUnion = body.isUnion;
        const auto& resolvedMembers = body.members;
        llvm::StructType* structType = body.structType;
        AggregateTypeScopeGuard typeScope(structScopeStack, typeName);
        LLVMBackend::TypeAndValue returnType{ .TypeName = typeName };
        const std::string baseName = typeName.substr(typeName.rfind('.') == std::string::npos
            ? 0 : typeName.rfind('.') + 1);
        const auto functionDefinitions = InlineAggregateFunctions(resolvedMembers);
        const bool hasExplicitNoArgCtor = std::any_of(functionDefinitions.begin(),
            functionDefinitions.end(), [&](auto* func) {
                return !FunctionDeclaresReturnType(func) && getFunctionName(func) == baseName
                    && (!func->parameterTypeList()
                        || AllParametersDefaulted(func->parameterTypeList()));
            });
        for (auto* func : functionDefinitions)
            if (!FunctionDeclaresReturnType(func) && getFunctionName(func) == baseName)
                compiler->NoteUserConstructor(typeName, hasExplicitNoArgCtor,
                                              func->constructorInitializerList() != nullptr, IsNoArgListConstructor(func));
        if (hasExplicitNoArgCtor)
            explicitNoArgConstructors_.insert(typeName);
        else
        {
            compiler->CreateFunctionDefinition(typeName, returnType, {});
            ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
            auto& storedFields = compiler->dataStructures.at(typeName).StructFields;
            if (isUnion)
                EmitUnionDefaultConstructorBody(nullptr, typeName, structType, storedFields);
            else
            {
                auto namesMember = [&](const std::string& memberName) {
                    return DeclaresBitfieldNamed(compiler, typeName, memberName)
                        || std::any_of(storedFields.begin(), storedFields.end(),
                        [&](const auto& field) { return field.VariableName == memberName; });
                };
                bool usesImplicitMember = FieldDefaultsNameMember(storedFields, namesMember);
                LLVMBackend::UnwindPartialScope partialFields(*compiler);
                const bool inSlot = compiler->currentFunctionAbiRecipe.retSlot.kind
                        == LLVMBackend::AbiSlot::SRetReturn
                    && HasNativeInPlaceField(storedFields);
                if (inSlot)
                {
                    // A member built in its slot: the same field walk as a named struct's ctor.
                    llvm::Value* sretDest = compiler->currentFunction->getArg(
                        compiler->SRetArgIndex(compiler->currentFunctionAbiRecipe));
                    if (usesImplicitMember)
                    {
                        LLVMBackend::TypeAndValue thisTv;
                        thisTv.TypeName = typeName;
                        thisTv.VariableName = typeName + "__";
                        thisTv.Pointer = true;
                        compiler->RegisterThisPointer(thisTv, sretDest, structType);
                    }
                    auto fields = storedFields;
                    EmitAggregateFieldInitialization(typeName, structType, fields, SIZE_MAX,
                                                     sretDest, nullptr, false, usesImplicitMember);
                    partialFields.Release();
                    compiler->CreateReturnCall(nullptr);
                }
                else if (usesImplicitMember)
                {
                    llvm::Value* fieldDefaultsThis = compiler->AllocaAtEntry(
                        structType, nullptr, typeName + "__field_defaults");
                    compiler->builder->CreateStore(llvm::Constant::getNullValue(structType),
                                                   fieldDefaultsThis);
                    LLVMBackend::TypeAndValue thisTv;
                    thisTv.TypeName = typeName;
                    thisTv.VariableName = typeName + "__";
                    thisTv.Pointer = true;
                    compiler->RegisterThisPointer(thisTv, fieldDefaultsThis, structType);
                    for (size_t fieldIndex = 0; fieldIndex < storedFields.size(); ++fieldIndex)
                    {
                        bool fieldSrcUnsigned = false;
                        auto* value = ComputeAggregateFieldDefault(
                            typeName, structType, storedFields, fieldIndex, fieldSrcUnsigned,
                            fieldDefaultsThis);
                        value = ResolveAggregateFieldValue(
                            structType, storedFields, fieldIndex, value, fieldSrcUnsigned);
                        if (value != nullptr)
                            compiler->builder->CreateStore(value,
                                compiler->builder->CreateStructGEP(structType, fieldDefaultsThis,
                                    static_cast<unsigned>(fieldIndex)));
                    }
                    partialFields.Release();
                    compiler->CreateReturnCall(compiler->builder->CreateLoad(
                        structType, fieldDefaultsThis));
                }
                else
                {
                    llvm::Value* structValue = llvm::Constant::getNullValue(structType);
                    const bool ordered = NeedsDeclarationOrderConstruction(typeName);
                    std::vector<llvm::Value*> initializers(storedFields.size(), nullptr);
                    std::vector<char> initializerUnsigned(storedFields.size(), 0);
                    auto compute = [&](size_t fieldIndex) {
                        bool fieldSrcUnsigned = false;
                        initializers[fieldIndex] = ComputeAggregateFieldDefault(
                            typeName, structType, storedFields, fieldIndex, fieldSrcUnsigned);
                        initializerUnsigned[fieldIndex] = fieldSrcUnsigned ? 1 : 0;
                    };
                    for (size_t fieldIndex = 0; !ordered && fieldIndex < storedFields.size(); ++fieldIndex)
                        compute(fieldIndex);
                    for (size_t fieldIndex = 0; fieldIndex < storedFields.size(); ++fieldIndex)
                    {
                        if (ordered) compute(fieldIndex);
                        auto* value = ResolveAggregateFieldValue(structType, storedFields,
                            fieldIndex, initializers[fieldIndex], initializerUnsigned[fieldIndex] != 0);
                        if (value != nullptr)
                            structValue = compiler->CreateInsertValue(
                                structValue, value, static_cast<unsigned>(fieldIndex));
                    }
                    partialFields.Release();
                    compiler->CreateReturnCall(structValue);
                }
            }
            compiler->CreateBlockBreak(nullptr, true);
            if (!isUnion && !hasExplicitNoArgCtor)
                EmitFieldDefaultFunctions(typeName, structType,
                    compiler->dataStructures.at(typeName).StructFields);
        }

        for (auto* func : functionDefinitions)
        {
            if (!FunctionDeclaresReturnType(func) && getFunctionName(func) == baseName)
                ParseConstructorDefinition(func, typeName,
                    !func->parameterTypeList()
                        || AllParametersDefaulted(func->parameterTypeList()), SIZE_MAX,
                    hasExplicitNoArgCtor);
            else
                ParseFunctionDefinition(func, typeName);
        }
        for (auto* member : resolvedMembers)
            if (auto* destructor = member->destructorDefinition())
                ParseDestructorDefinition(destructor, typeName);
        compiler->NoteStructDefinitionWalked(typeName, hasExplicitNoArgCtor);
}

static bool IsUnderIfConst(const antlr4::tree::ParseTree* node)
{
    for (auto* up = node->parent; up != nullptr; up = up->parent)
        if (RuleAs<CFlatParser::IfConstBlockContext>(up) != nullptr)
            return true;
    return false;
}

bool MainListener::IsByValueTypeSpecifier(CFlatParser::DeclarationSpecifierContext* spec)
{
    if (spec == nullptr || spec->pointer() != nullptr || spec->Question() != nullptr
        || ArrayPtrOf(spec) != nullptr)
        return false;
    return !IsArrayViewArg(spec);
}

// The file aggregate (still without a layout) or generic template a type specifier names, else "".
std::string MainListener::NominalAggregateName(CFlatParser::TypeSpecifierContext* type,
                                               const std::string& namespaceName)
{
    if (type == nullptr) return {};
    std::string name;
    bool genericTemplate = false;
    if (auto* qualified = type->qualifiedGenericIdentifier())
    {
        genericTemplate = qualified->genericTypeParameters() != nullptr;
        if (qualified->Identifier() != nullptr) name = qualified->Identifier()->getText();
        for (auto* member : qualified->memberNameToken())
            name += "." + member->getText();
        if (!name.empty())
            name = compilerLLVM->ResolveTypeAlias(name);
    }
    else if (auto* root = type->rootQualifiedTypeName())
    {
        for (auto* id : root->Identifier())
            name += (name.empty() ? "" : ".") + id->getText();
    }
    else if (auto* generic = type->genericIdentifier())
    {
        genericTemplate = generic->genericTypeParameters() != nullptr;
        if (generic->Identifier() == nullptr) return {};
        const std::string bare = generic->Identifier()->getText();
        for (std::string scope = namespaceName; ;)
        {
            const std::string candidate = scope.empty() ? bare : scope + "." + bare;
            if (compilerLLVM->dataStructures.count(candidate) != 0
                || (genericTemplate && compilerLLVM->AnyGenericTypeTemplateNamed(candidate)))
            {
                name = candidate;
                break;
            }
            const auto dot = scope.rfind('.');
            if (dot == std::string::npos)
            {
                name = bare;
                break;
            }
            else scope.resize(dot);
        }
    }
    if (name.empty()) return {};
    if (genericTemplate)
        return compilerLLVM->AnyGenericTypeTemplateNamed(name) ? name : std::string();
    // Nested siblings being ordered have no shell yet.
    if (nestedSiblings_ != nullptr && nestedSiblings_->count(name) != 0) return name;
    name = compilerLLVM->ResolveTypeAlias(name);
    auto found = compilerLLVM->dataStructures.find(name);
    return found != compilerLLVM->dataStructures.end() && found->second.StructType != nullptr
        && found->second.StructType->isOpaque() ? name : std::string();
}

// True when generic template `templateName` stores its type argument `index` inside itself, as
// opposed to only pointing at it (`list<T>`, `unique<T>`).
bool MainListener::TemplateHoldsArgument(const std::string& templateName, size_t index,
                                         std::set<std::pair<std::string, size_t>>& visited)
{
    if (!visited.insert({ templateName, index }).second) return false;
    antlr4::ParserRuleContext* definition = nullptr;
    CFlatParser::GenericTypeParametersContext* parameters = nullptr;
    if (auto file = fileAggregates_.find(templateName); file != fileAggregates_.end())
    {
        definition = file->second.Context();
        parameters = file->second.Struct != nullptr ? file->second.Struct->genericTypeParameters()
                                                    : file->second.Class->genericTypeParameters();
    }
    else
    {
        // A cached core template is parsed on first use: its table entry is null until then.
        definition = compilerLLVM->MaterializeGenericAggregate(templateName);
        if (auto* str = definition != nullptr ? RuleAs<CFlatParser::StructDefinitionContext>(definition) : nullptr)
            parameters = str->genericTypeParameters();
        else if (auto* cls = definition != nullptr ? RuleAs<CFlatParser::ClassDefinitionContext>(definition) : nullptr)
            parameters = cls->genericTypeParameters();
    }
    if (parameters == nullptr || parameters->typeParameterList() == nullptr) return false;
    const auto entries = parameters->typeParameterList()->typeParameterEntry();
    if (index >= entries.size() || entries[index]->typeSpecifier() == nullptr) return false;
    const std::string parameter = entries[index]->typeSpecifier()->getText();

    std::function<bool(CFlatParser::TypeSpecifierContext*)> spells =
        [&](CFlatParser::TypeSpecifierContext* type)
    {
        if (type == nullptr) return false;
        if (type->getText() == parameter) return true;
        if (auto* tuple = type->tupleTypeSpecifier())
        {
            for (auto* entry : tuple->tupleTypeEntry())
                if (entry->pointer() == nullptr && entry->arrayTypeSuffix() == nullptr
                    && spells(entry->typeSpecifier()))
                    return true;
            return false;
        }
        auto* generic = type->genericIdentifier();
        if (generic == nullptr || generic->Identifier() == nullptr
            || generic->genericTypeParameters() == nullptr
            || generic->genericTypeParameters()->typeParameterList() == nullptr)
            return false;
        const auto arguments =
            generic->genericTypeParameters()->typeParameterList()->typeParameterEntry();
        for (size_t i = 0; i < arguments.size(); ++i)
            if (arguments[i]->pointer() == nullptr && arguments[i]->arrayTypeSuffix() == nullptr
                && spells(arguments[i]->typeSpecifier())
                && TemplateHoldsArgument(generic->Identifier()->getText(), i, visited))
                return true;
        return false;
    };

    std::vector<antlr4::tree::ParseTree*> pending{ definition };
    while (!pending.empty())
    {
        auto* node = pending.back();
        pending.pop_back();
        if (!antlr4::RuleContext::is(*node)
            || RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr)
            continue;
        if (auto* spec = RuleAs<CFlatParser::DeclarationSpecifierContext>(node))
            if (IsByValueTypeSpecifier(spec) && spells(spec->typeSpecifier()))
                return true;
        pending.insert(pending.end(), node->children.begin(), node->children.end());
    }
    return false;
}

// The type itself, plus by-value generic arguments and tuple elements. With `heldOnly`, an
// argument the template only points at is left out.
void MainListener::AddAggregateTypeNames(CFlatParser::TypeSpecifierContext* type,
    const std::string& namespaceName, std::vector<std::string>& names, bool heldOnly)
{
    if (type == nullptr) return;
    RequireStackHeadroom(type);
    if (auto* tuple = type->tupleTypeSpecifier())
    {
        for (auto* entry : tuple->tupleTypeEntry())
            if (entry->pointer() == nullptr && entry->arrayTypeSuffix() == nullptr)
                AddAggregateTypeNames(entry->typeSpecifier(), namespaceName, names, heldOnly);
        return;
    }
    const std::string name = NominalAggregateName(type, namespaceName);
    if (!name.empty())
        names.push_back(name);
    CFlatParser::GenericTypeParametersContext* parameters = nullptr;
    if (auto* generic = type->genericIdentifier())
        parameters = generic->genericTypeParameters();
    else if (auto* qualified = type->qualifiedGenericIdentifier())
        parameters = qualified->genericTypeParameters();
    if (parameters == nullptr || parameters->typeParameterList() == nullptr) return;
    const auto entries = parameters->typeParameterList()->typeParameterEntry();
    for (size_t i = 0; i < entries.size(); ++i)
    {
        auto* entry = entries[i];
        if (entry->typeSpecifier() == nullptr || entry->pointer() != nullptr
            || entry->arrayTypeSuffix() != nullptr || entry->Identifier() != nullptr)
            continue;
        std::set<std::pair<std::string, size_t>> visited;
        if (heldOnly && (name.empty() || !TemplateHoldsArgument(name, i, visited)))
            continue;
        AddAggregateTypeNames(entry->typeSpecifier(), namespaceName, names, heldOnly);
    }
}

// By-value field types of an aggregate, nested aggregates and `if const` members included.
// Bodies, statics and default values are compiled at their own position and are not read.
std::vector<std::string> MainListener::CollectHeldAggregates(
    antlr4::ParserRuleContext* root, const std::string& namespaceName)
{
    // Sibling names change the answer, so only the ordinary question is remembered.
    const bool remember = nestedSiblings_ == nullptr;
    if (remember)
        if (auto found = heldAggregates_.find(root); found != heldAggregates_.end())
            return found->second;
    std::vector<std::string> held;
    std::vector<antlr4::tree::ParseTree*> pending{ root };
    while (!pending.empty())
    {
        auto* node = pending.back();
        pending.pop_back();
        if (!antlr4::RuleContext::is(*node)
            || RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr
            || RuleAs<CFlatParser::DestructorDefinitionContext>(node) != nullptr
            || RuleAs<CFlatParser::InitializerContext>(node) != nullptr
            || RuleAs<CFlatParser::InitializerListContext>(node) != nullptr)
            continue;
        if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
        {
            auto* specs = declaration->declarationSpecifiers();
            bool isStatic = false;
            if (specs != nullptr)
                for (auto* spec : specs->declarationSpecifier())
                    if (auto* storage = spec->storageClassSpecifier())
                        isStatic = isStatic || storage->getText() == "static";
            if (isStatic) continue;
        }
        else if (auto* spec = RuleAs<CFlatParser::DeclarationSpecifierContext>(node))
        {
            // The children are walked too: an array size may hold a `sizeof`.
            if (spec->typeSpecifier() != nullptr && IsByValueTypeSpecifier(spec))
                AddAggregateTypeNames(spec->typeSpecifier(), namespaceName, held, true);
        }
        else if (auto* typeName = RuleAs<CFlatParser::TypeNameContext>(node))
        {
            if (typeName->abstractDeclarator() == nullptr && typeName->specifierQualifierList() != nullptr)
                for (auto* type : typeName->specifierQualifierList()->typeSpecifier())
                    AddAggregateTypeNames(type, namespaceName, held);
        }
        for (auto it = node->children.rbegin(); it != node->children.rend(); ++it)
            pending.push_back(*it);
    }
    if (remember) heldAggregates_.emplace(root, held);
    return held;
}

// Registers a generic template, and the file templates it holds (the walk has registered the
// ones declared above the definition it is at, completingHolderStart_).
void MainListener::RegisterFileTemplate(const std::string& typeName)
{
    std::vector<std::string> pending{ typeName };
    std::unordered_set<std::string> seen;
    while (!pending.empty())
    {
        const std::string name = std::move(pending.back());
        pending.pop_back();
        auto definition = fileAggregates_.find(name);
        if (definition == fileAggregates_.end() || !definition->second.IsGeneric()
            || !seen.insert(name).second)
            continue;
        const auto held = CollectHeldAggregates(definition->second.Context(), definition->second.Namespace);
        pending.insert(pending.end(), held.begin(), held.end());
        if (definition->second.SourceIndex < completingHolderStart_
            || !registeredFileTemplates_.insert(name).second)
            continue;
        if (auto* cls = definition->second.Class)
            for (auto* base : cls->baseSpecifier())
                PreparseFileInterface(compilerLLVM->ResolveInterfaceName(BaseSpecifierName(base)));
        LLVMBackend::NamespaceScope scope(Compiler(definition->second.Context()),
                                          definition->second.Namespace);
        if (auto* str = definition->second.Struct)
        {
            if (preparsedAggregateDefinitions_.insert(str).second)
                ParseStructDefinition(str, {}, definition->second.Namespace);
        }
        else if (auto* cls = definition->second.Class)
        {
            if (preparsedAggregateClassDefinitions_.insert(cls).second)
                ParseClassDefinition(cls, {}, definition->second.Namespace);
        }
    }
}

void MainListener::PreparseFileInterface(const std::string& interfaceName)
{
    auto definition = fileInterfaces_.find(interfaceName);
    if (definition == fileInterfaces_.end()
        || preparsedInterfaceDefinitions_.count(definition->second.first) != 0
        || !completingInterfaces_.insert(interfaceName).second)
        return;
    auto* iface = definition->second.first;
    LLVMBackend::NamespaceScope scope(Compiler(iface), definition->second.second);
    for (auto* base : iface->baseSpecifier())
        PreparseFileInterface(compilerLLVM->ResolveInterfaceName(BaseSpecifierName(base)));
    ParseInterfaceDefinition(iface, definition->second.second);
    preparsedInterfaceDefinitions_.insert(iface);
    completingInterfaces_.erase(interfaceName);
}

// Asking whether a condition folds reports nothing: its own turn does.
bool MainListener::FoldsSilently(CFlatParser::ExpressionContext* condition)
{
    llvm::SaveAndRestore<bool> silent(compilerLLVM->suppressErrors_, true);
    try { return FoldCompileTimeIntWide(compilerLLVM, condition).has_value(); }
    catch (const SpeculativeEvalAbort&) { return false; }
}

bool MainListener::MemberIfConstsDecidable(antlr4::ParserRuleContext* definition)
{
    std::vector<antlr4::tree::ParseTree*> pending{ definition };
    while (!pending.empty())
    {
        auto* node = pending.back();
        pending.pop_back();
        if (!antlr4::RuleContext::is(*node)
            || RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr)
            continue;
        CFlatParser::ExpressionContext* condition = nullptr;
        if (auto* ifConst = RuleAs<CFlatParser::IfConstMemberContext>(node))
            condition = ifConst->expression();
        else if (auto* ifConst = RuleAs<CFlatParser::IfConstInterfaceMemberContext>(node))
            condition = ifConst->expression();
        if (condition != nullptr && !FoldsSilently(condition) && EvaluateIfConstForSink(condition) < 0)
            return false;
        pending.insert(pending.end(), node->children.begin(), node->children.end());
    }
    return true;
}

// Source order, except that a nested type with bodies comes after the siblings it needs. Left
// alone when two siblings have statics, so their initialization order never moves.
std::vector<antlr4::ParserRuleContext*> MainListener::OrderNestedDefinitions(
    const std::vector<antlr4::ParserRuleContext*>& definitions, const std::string& ownerName,
    const std::string& namespaceName)
{
    const size_t count = definitions.size();
    if (count < 2) return definitions;
    std::vector<std::string> names;
    std::unordered_map<std::string, size_t> indices;
    for (auto* definition : definitions)
    {
        auto* nestedStruct = RuleAs<CFlatParser::StructDefinitionContext>(definition);
        const std::string name = nestedStruct != nullptr
            ? nestedStruct->directDeclarator()->getText()
            : RuleAs<CFlatParser::ClassDefinitionContext>(definition)->directDeclarator()->getText();
        indices[name] = indices[ownerName + "." + name] = names.size();
        names.push_back(name);
    }

    llvm::SaveAndRestore<const std::unordered_map<std::string, size_t>*> siblings(nestedSiblings_, &indices);
    auto contains = [](antlr4::tree::ParseTree* root, auto&& match)
    {
        std::vector<antlr4::tree::ParseTree*> pending{ root };
        while (!pending.empty())
        {
            auto* node = pending.back();
            pending.pop_back();
            if (!antlr4::RuleContext::is(*node)) continue;
            if (match(node)) return true;
            pending.insert(pending.end(), node->children.begin(), node->children.end());
        }
        return false;
    };

    std::vector<std::vector<size_t>> held(count);
    size_t withStatics = 0;
    for (size_t i = 0; i < count; ++i)
    {
        if (contains(definitions[i], [](antlr4::tree::ParseTree* node)
            {
                auto* storage = RuleAs<CFlatParser::StorageClassSpecifierContext>(node);
                return storage != nullptr && storage->getText() == "static";
            }))
            ++withStatics;
        for (const auto& name : CollectHeldAggregates(definitions[i], namespaceName))
            if (auto it = indices.find(name); it != indices.end() && it->second != i)
                held[i].push_back(it->second);
    }
    if (withStatics > 1) return definitions;

    std::function<bool(size_t, size_t, std::vector<bool>&)> holds =
        [&](size_t from, size_t to, std::vector<bool>& seen)
    {
        if (from == to) return true;
        if (seen[from]) return false;
        seen[from] = true;
        for (size_t next : held[from])
            if (holds(next, to, seen)) return true;
        return false;
    };
    std::vector<antlr4::ParserRuleContext*> ordered;
    std::vector<int> state(count, 0);
    std::function<void(size_t)> visit = [&](size_t index)
    {
        if (state[index] != 0) return;
        state[index] = 1;
        for (size_t next : held[index])
            visit(next);
        state[index] = 2;
        ordered.push_back(definitions[index]);
    };
    for (size_t i = 0; i < count; ++i)
        visit(i);
    // A body naming a sibling parsed after its own type waits, with the rest of the nest.
    std::unordered_set<std::string> later;
    for (size_t i = count; i-- > 0; )
    {
        std::vector<std::pair<antlr4::tree::ParseTree*, bool>> pending{ { ordered[i], false } };
        while (!later.empty() && !pending.empty())
        {
            auto [node, inBody] = pending.back();
            pending.pop_back();
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
            {
                if (inBody && later.count(terminal->getText()) != 0)
                {
                    mutualNests_.insert(OutermostAggregateOf(ordered[i]));
                    return ordered;
                }
                continue;
            }
            inBody = inBody || RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr
                || RuleAs<CFlatParser::DestructorDefinitionContext>(node) != nullptr;
            for (auto* child : node->children)
                pending.push_back({ child, inBody });
        }
        auto* nestedStruct = RuleAs<CFlatParser::StructDefinitionContext>(ordered[i]);
        later.insert(nestedStruct != nullptr
            ? nestedStruct->directDeclarator()->getText()
            : RuleAs<CFlatParser::ClassDefinitionContext>(ordered[i])->directDeclarator()->getText());
    }
    return ordered;
}

// Lays out one file aggregate ahead of the walk, everything it holds by value first.
// Lays out what an aggregate holds. True when a generic instance named through an alias was queued.
bool MainListener::CompleteHeldAggregates(std::vector<std::string> names)
{
    bool aliasedInstance = false;
    std::erase_if(names, [&](const std::string& name)
        { return HasLayout(name) && !compilerLLVM->AnyGenericTypeTemplateNamed(name); });
    for (const auto& name : names)
    {
        // An alias of a generic instance resolves to the instance name: take template and arguments.
        TypeSpelling spelling;
        if (fileAggregates_.count(name) == 0 && DemangleType(*compilerLLVM, name, spelling)
            && fileAggregates_.count(spelling.base) != 0 && !spelling.args.empty())
        {
            aliasedInstance = true;
            std::vector<std::string> parts{ spelling.base };
            std::vector<std::string> arguments;
            for (const auto& arg : spelling.args)
            {
                arguments.push_back(MangleType(*compilerLLVM, arg));
                if (arg.pointerDepth == 0 && !arg.view)
                    parts.push_back(arguments.back());
            }
            CompleteHeldAggregates(std::move(parts));
            QueueGenericInstantiation(spelling.base, arguments, name);
            continue;
        }
        RegisterFileTemplate(name);
        CompleteAggregateLayout(name);
    }
    return aliasedInstance;
}

void MainListener::CompleteAggregateLayout(const std::string& typeName)
{
    auto found = fileAggregates_.find(typeName);
    if (found == fileAggregates_.end()) return;
    const FileAggregate definition = found->second;
    // The walk completes a nested aggregate through its root, which parses it in place.
    if (completingAhead_ && definition.Root != typeName)
    {
        CompleteAggregateLayout(definition.Root);
        return;
    }
    if (!definition.IsGeneric())
    {
        auto existing = compilerLLVM->dataStructures.find(typeName);
        if (existing != compilerLLVM->dataStructures.end()
            && existing->second.StructType != nullptr && !existing->second.StructType->isOpaque())
            return;
    }
    if (!completingAggregates_.insert(typeName).second)
        return;
    auto release = llvm::make_scope_exit([&] { completingAggregates_.erase(typeName); });
    RequireStackHeadroom(definition.Context());
    LLVMBackend::NamespaceScope namespaceScope(Compiler(definition.Context()), definition.Namespace);
    bool aliasedInstance = false;
    // Ahead of the walk (a use above the definition): the direct fields, statics included, first.
    if (!completingAhead_ && !definition.IsGeneric())
    {
        std::vector<std::string> direct;
        const auto members = definition.Struct != nullptr ? definition.Struct->aggregateMember()
                                                          : definition.Class->aggregateMember();
        for (auto* member : members)
            if (auto* field = member->declaration(); field != nullptr
                && field->declarationSpecifiers() != nullptr)
                for (auto* spec : field->declarationSpecifiers()->declarationSpecifier())
                    if (spec->typeSpecifier() != nullptr && IsByValueTypeSpecifier(spec))
                        AddAggregateTypeNames(spec->typeSpecifier(), definition.Namespace, direct);
        aliasedInstance = CompleteHeldAggregates(std::move(direct));
    }
    {
        // What else it holds (nested aggregates, templates) is completed as the walk would.
        llvm::SaveAndRestore<bool> ahead(completingAhead_, true);
        llvm::SaveAndRestore<bool> preparsing(preparsingAggregateLayouts_, true);
        aliasedInstance = CompleteHeldAggregates(
            CollectHeldAggregates(definition.Context(), definition.Namespace)) || aliasedInstance;
    }
    if (definition.IsGeneric()) return;
    // Its `using` is not walked yet, so nothing else would instantiate it before the layout.
    if (aliasedInstance)
    {
        auto savedSubstitutions = activeTypeSubstitutions;
        ProcessPendingInstantiations();
        activeTypeSubstitutions = savedSubstitutions;
    }
    // A member `if const` naming something declared further down cannot be decided here yet.
    if (completingAhead_ && !MemberIfConstsDecidable(definition.Context()))
        return;
    // The file scan declares nothing under `if const`: scan it here, as the walk will.
    if (IsUnderIfConst(definition.Context()))
        for (auto* parent = definition.Context()->parent; parent != nullptr; parent = parent->parent)
            if (auto* declaration = RuleAs<CFlatParser::ExternalDeclarationContext>(parent))
            {
                ForwardRefScanner scanner(Compiler(declaration));
                scanner.SetTokens(GetTokens());
                scanner.PreRegisterAggregateTypeShells(declaration, definition.Namespace);
                scanner.ScanExternalDeclaration(declaration, definition.Namespace);
                break;
            }
    if (auto* str = definition.Struct)
    {
        if (preparsedAggregateDefinitions_.insert(str).second)
            ParseStructDefinition(str, {}, definition.Namespace);
    }
    else if (auto* cls = definition.Class)
    {
        for (auto* base : cls->baseSpecifier())
            PreparseFileInterface(compilerLLVM->ResolveInterfaceName(BaseSpecifierName(base)));
        if (preparsedAggregateClassDefinitions_.insert(cls).second)
            ParseClassDefinition(cls, {}, definition.Namespace);
    }
}

bool MainListener::HasLayout(const std::string& typeName)
{
    auto data = compilerLLVM->dataStructures.find(typeName);
    return data != compilerLLVM->dataStructures.end() && data->second.StructType != nullptr
        && !data->second.StructType->isOpaque();
}

// True when `typeName` can be laid out now: no by-value cycle, every member `if const` decidable,
// and the same for all it holds. `waiting` is the definition the walk is at.
bool MainListener::LayoutReady(const std::string& typeName, size_t position, const std::string& waiting,
                               std::unordered_map<std::string, int>& state)
{
    auto found = fileAggregates_.find(typeName);
    if (found == fileAggregates_.end())
    {
        // An alias of a generic instance: its template and by-value arguments.
        TypeSpelling spelling;
        if (!DemangleType(*compilerLLVM, typeName, spelling) || fileAggregates_.count(spelling.base) == 0)
            return true;
        if (!LayoutReady(spelling.base, position, waiting, state)) return false;
        for (const auto& arg : spelling.args)
            if (arg.pointerDepth == 0 && !arg.view
                && !LayoutReady(MangleType(*compilerLLVM, arg), position, waiting, state))
                return false;
        return true;
    }
    const std::string root = found->second.IsGeneric() ? typeName : found->second.Root;
    if (auto known = state.find(root); known != state.end()) return known->second == 1;
    // A laid-out one may still hold `waiting` by value, through a field left opaque.
    const bool laidOut = !found->second.IsGeneric() && HasLayout(typeName);
    if (root == waiting) return false;
    auto definition = fileAggregates_.find(root);
    if (definition == fileAggregates_.end()) return true;
    auto* context = definition->second.Context();
    state[root] = 0;
    RequireStackHeadroom(context);
    LLVMBackend::NamespaceScope scope(Compiler(context), definition->second.Namespace);
    // A [cpp] struct compiles its constructor with the layout, defaults included.
    const bool cppStruct = definition->second.Struct != nullptr && IsGeneratedCppStruct(definition->second.Struct);
    if (!laidOut) FoldLaterSizeofConsts(context, position, waiting, state);
    // Names first: a condition naming something declared further down is never evaluated.
    // A generic instance laid out ahead compiles its member defaults with it: a name declared below waits.
    bool ready = laidOut
        || (!NamesLaterDeclaration(context, position, cppStruct || definition->second.IsGeneric(),
                                   definition->second.IsGeneric())
            && (definition->second.IsGeneric() || MemberIfConstsDecidable(context)));
    // A class takes its interfaces' members with it.
    if (ready && !laidOut && definition->second.Class != nullptr)
    {
        std::unordered_set<std::string> seen;
        for (auto* base : definition->second.Class->baseSpecifier())
            ready = ready && FileInterfaceReady(
                compilerLLVM->ResolveInterfaceName(BaseSpecifierName(base)), position, seen);
    }
    if (ready)
        for (const auto& held : CollectHeldAggregates(context, definition->second.Namespace))
        {
            auto other = fileAggregates_.find(held);
            if (held != root && other != fileAggregates_.end() && !other->second.IsGeneric()
                && other->second.Root == root)
                continue;
            if (!(ready = LayoutReady(held, position, waiting, state))) break;
        }
    state[root] = ready ? 1 : 2;
    return ready;
}

void MainListener::RecordSizeofConst(CFlatParser::DeclarationContext* declaration,
    CFlatParser::InitDeclaratorContext* init, const std::string& name, const std::string& namespaceName)
{
    auto* specs = declaration->declarationSpecifiers();
    auto* value = init->initializer() != nullptr ? init->initializer()->assignmentExpression() : nullptr;
    if (specs == nullptr || value == nullptr) return;
    bool isConst = false;
    std::string type;
    for (auto* spec : specs->declarationSpecifier())
    {
        if (spec->typeQualifier() != nullptr && spec->typeQualifier()->getText() == "const")
            isConst = true;
        if (spec->typeSpecifier() != nullptr && spec->pointer() == nullptr
            && spec->arrayTypeSuffix() == nullptr && type.empty())
            type = CanonicalPrimitiveTypeName(compilerLLVM->ResolveTypeAlias(spec->typeSpecifier()->getText()));
    }
    if (!isConst || type.empty()) return;
    std::vector<antlr4::tree::ParseTree*> pending{ value };
    while (!pending.empty())
    {
        auto* node = pending.back();
        pending.pop_back();
        // `sizeof(T)` / `alignof(T)`: an operand named as a type. Or a constant already recorded.
        auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
        auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
        if ((unary != nullptr && unary->typeName() != nullptr)
            || (terminal != nullptr && sizeofConstNames_.contains(terminal->getText())))
        {
            sizeofConsts_.emplace(name, SizeofConst{ value, type, namespaceName });
            sizeofConstNames_.insert(name.substr(name.rfind('.') + 1));
            return;
        }
        pending.insert(pending.end(), node->children.begin(), node->children.end());
    }
}

// True when `definition` cannot be read out of order: it names a declaration only the walk makes
// known, or tests an error of its own.
bool MainListener::NamesLaterDeclaration(antlr4::ParserRuleContext* definition, size_t position,
                                         bool defaultsToo, bool signaturesToo)
{
    // Only a name in a type or a constant is looked up here: a member's own name is not.
    enum class Use { None, Folded, Emitted };
    std::vector<std::pair<antlr4::tree::ParseTree*, Use>> pending{ { definition, Use::None } };
    while (!pending.empty())
    {
        auto [node, use] = pending.back();
        pending.pop_back();
        if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
        {
            if (use == Use::None) continue;
            const std::string name = LaterWalkName(terminal, position);
            // A constant integer is already known to the folder; code, a bitfield width and `alignas` are emitted.
            int64_t folded = 0;
            if (!name.empty()
                && (use == Use::Emitted || !compilerLLVM->TryGetConstGlobalInt(name, folded)))
                return true;
            continue;
        }
        auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(node);
        if (function != nullptr && signaturesToo)
        {
            if (function->declarationSpecifiers() != nullptr)
                pending.push_back({ function->declarationSpecifiers(), use });
            if (function->parameterTypeList() != nullptr)
                pending.push_back({ function->parameterTypeList(), use });
            continue;
        }
        if (function != nullptr || RuleAs<CFlatParser::DestructorDefinitionContext>(node) != nullptr
            || (!defaultsToo && RuleAs<CFlatParser::InitializerContext>(node) != nullptr))
            continue;
        if (RuleAs<CFlatParser::ExpectErrorStatementContext>(node) != nullptr)
            return true;
        // A member default is emitted code: a constant it names is read at its own position, not folded.
        if (RuleAs<CFlatParser::InitializerContext>(node) != nullptr) use = Use::Emitted;
        if (use == Use::None && (RuleAs<CFlatParser::TypeSpecifierContext>(node) != nullptr
                || RuleAs<CFlatParser::AssignmentExpressionContext>(node) != nullptr
                || RuleAs<CFlatParser::ConditionalExpressionContext>(node) != nullptr
                || RuleAs<CFlatParser::ConstantExpressionContext>(node) != nullptr))
            use = Use::Folded;
        auto* item = RuleAs<CFlatParser::InitDeclaratorContext>(node);
        const bool alignment = RuleAs<CFlatParser::AlignmentSpecifierContext>(node) != nullptr;
        for (auto* child : node->children)
            pending.push_back({ child, alignment || (item != nullptr && child == item->constantExpression())
                ? Use::Emitted : use });
    }
    return false;
}

// `ns.Name` for a name with its qualifier written before it.
std::string MainListener::QualifiedNameAt(antlr4::tree::TerminalNode* terminal)
{
    std::string name = terminal->getText();
    for (size_t i = terminal->getSymbol()->getTokenIndex(); GetTokens() != nullptr && i >= 2; i -= 2)
    {
        if (GetTokens()->get(i - 1)->getType() != CFlatParser::Dot
            || GetTokens()->get(i - 2)->getType() != CFlatParser::Identifier)
            break;
        name = GetTokens()->get(i - 2)->getText() + "." + name;
    }
    return name;
}

// The walk-only declaration `terminal` names from `position` or further down; empty when none.
std::string MainListener::LaterWalkName(antlr4::tree::TerminalNode* terminal, size_t position)
{
    if (terminal->getSymbol()->getType() != CFlatParser::Identifier
        || fileNamesByLast_.count(terminal->getText()) == 0)
        return {};
    const std::string name = QualifiedNameAt(terminal);
    std::string scope = compilerLLVM->GetCurrentNamespace();
    while (true)
    {
        const std::string key = scope.empty() ? name : scope + "." + name;
        if (auto found = fileNamesByPath_.find(key); found != fileNamesByPath_.end()
            && std::ranges::any_of(found->second, [&](size_t index)
                { return fileNames_[index].Start >= position && fileNames_[index].WalkOnly(); })
            && compilerLLVM->ResolveTypeAlias(key) == key && compilerLLVM->FindFunctionTypeAlias(key) == nullptr)
            return key;
        if (scope.empty()) return {};
        const size_t dot = scope.rfind('.');
        scope.erase(dot == std::string::npos ? 0 : dot);
    }
}

bool MainListener::FileInterfaceReady(const std::string& interfaceName, size_t position,
                                      std::unordered_set<std::string>& seen)
{
    auto found = fileInterfaces_.find(interfaceName);
    if (found == fileInterfaces_.end() || !seen.insert(interfaceName).second) return true;
    auto* iface = found->second.first;
    LLVMBackend::NamespaceScope scope(Compiler(iface), found->second.second);
    if (NamesLaterDeclaration(iface, position) || !MemberIfConstsDecidable(iface)) return false;
    for (auto* base : iface->baseSpecifier())
        if (!FileInterfaceReady(compilerLLVM->ResolveInterfaceName(BaseSpecifierName(base)), position, seen))
            return false;
    return true;
}

/*
 * A `const` integer declared further down and initialized from `sizeof` is a constant as soon as
 * the measured types have a layout: lay them out and record the value the walk will compute.
 */
void MainListener::FoldLaterSizeofConsts(antlr4::ParserRuleContext* definition, size_t position,
                                         const std::string& waiting, std::unordered_map<std::string, int>& state)
{
    if (sizeofConsts_.empty()) return;
    std::vector<antlr4::tree::ParseTree*> pending{ definition };
    while (!pending.empty())
    {
        auto* node = pending.back();
        pending.pop_back();
        if (RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr) continue;
        auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
        if (terminal == nullptr)
        {
            pending.insert(pending.end(), node->children.begin(), node->children.end());
            continue;
        }
        const std::string name = LaterWalkName(terminal, position);
        auto found = sizeofConsts_.find(name);
        int64_t folded = 0;
        if (name.empty() || found == sizeofConsts_.end() || compilerLLVM->TryGetConstGlobalInt(name, folded))
            continue;
        const SizeofConst constant = found->second;
        // Taken out while it is measured, so that a cycle of sizes ends here.
        sizeofConsts_.erase(found);
        auto restore = llvm::make_scope_exit([&] { sizeofConsts_.emplace(name, constant); });
        LLVMBackend::NamespaceScope scope(Compiler(constant.Value), constant.Namespace);
        FoldLaterSizeofConsts(constant.Value, position, waiting, state);
        if (NamesLaterDeclaration(constant.Value, position)) continue;
        bool measured = true;
        for (const auto& held : CollectHeldAggregates(constant.Value, constant.Namespace))
        {
            if (fileAggregates_.count(held) == 0 || HasLayout(held)) continue;
            if (!(measured = LayoutReady(held, position, waiting, state))) break;
            CompleteHeldAggregates({ held });
            if (!(measured = HasLayout(held))) break;
        }
        if (!measured) continue;
        llvm::SaveAndRestore<bool> folding(foldingLaterConst_, true);
        auto value = EvalIfConstConstant(constant.Value, /*forceScratch*/ true, /*suppress*/ true);
        int64_t converted = 0;
        if (value && compilerLLVM->TryGetScanTimeIntegerCast(constant.Type, *value, converted))
            compilerLLVM->SetConstGlobalInt(name, converted, constant.Type);
    }
}

/*
 * What the code of a definition can reach by name in this file: the type, function signature,
 * global or template a name stands for, then what those lead to. A member counts once some code
 * names it; operators and constructors always do. Reads parse trees only, changes nothing.
 */
struct MainListener::FileNameScan
{
    MainListener& listener;
    bool direct = false;   // for FileNameClosed: only what the tree names itself, by any member
    std::vector<size_t> found;
    std::vector<std::pair<CFlatParser::FunctionDefinitionContext*, std::string>> signatures;

    struct Member { antlr4::tree::ParseTree* Tree; std::string Scope; };
    std::unordered_set<size_t> seen;
    std::unordered_set<std::string> names, resolved;
    std::unordered_map<std::string, std::vector<Member>> waiting;
    std::unordered_set<std::string> typeParameters;   // of the template being read: they hide file names
    bool allMembers = false, testsTypeParameter = false;

    explicit FileNameScan(MainListener& owner, bool directOnly = false)
        : listener(owner), direct(directOnly), allMembers(directOnly) {}

    template <class Visit> static void Walk(antlr4::tree::ParseTree* root, Visit&& visit)
    {
        std::vector<antlr4::tree::ParseTree*> pending;
        if (root != nullptr) pending.push_back(root);
        while (!pending.empty())
        {
            auto* node = pending.back();
            pending.pop_back();
            if (visit(node))
                pending.insert(pending.end(), node->children.rbegin(), node->children.rend());
        }
    }

    void Reach(size_t index)
    {
        if (!seen.insert(index).second) return;
        const bool closed = !direct && listener.FileNameClosed(index);
        if (!closed) found.push_back(index);
        // The code of a closed template still names members of its arguments.
        auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(listener.fileNames_[index].Tree);
        if (!direct && (!closed || listener.fileNames_[index].Generic() || (function != nullptr
                && (function->genericTypeParameters() != nullptr || IsReturnBlockFunction(function)))))
            Expand(index);
    }

    void ReachImplementers(const std::string& name)
    {
        auto classes = listener.fileImplementers_.find(name);
        if (classes == listener.fileImplementers_.end()) return;
        for (size_t index : classes->second)
        {
            Reach(index);
            // An instance of a template implements it too: whoever names the template has one.
            if (!direct && listener.fileNames_[index].Generic())
                for (size_t user = 0; user < listener.fileNames_.size(); ++user)
                    if (listener.fileNames_[user].IsAggregate())
                        if (const auto& edges = listener.FileNameEdges(user);
                            std::find(edges.begin(), edges.end(), index) != edges.end())
                            Reach(user);
        }
    }

    enum class Only { Any, Functions, Templates };
    bool ReachPath(const std::string& path, std::string scope, Only only = Only::Any)
    {
        while (true)
        {
            auto entry = listener.fileNamesByPath_.find(scope.empty() ? path : scope + "." + path);
            if (entry != listener.fileNamesByPath_.end())
            {
                for (size_t index : entry->second)
                    if (const FileName& name = listener.fileNames_[index]; only == Only::Any
                        || (only == Only::Functions && RuleAs<CFlatParser::FunctionDefinitionContext>(name.Tree))
                        || (only == Only::Templates && name.Generic()))
                        Reach(index);
                return true;
            }
            if (scope.empty()) return false;
            const size_t dot = scope.rfind('.');
            scope.erase(dot == std::string::npos ? 0 : dot);
        }
    }

    // A name, with the qualifier written before it. `tested`: the operand of `is` / `as` / `case`.
    // False when this file does not declare it.
    bool Resolve(antlr4::tree::TerminalNode* terminal, const std::string& scope, bool tested = false)
    {
        const std::string last = terminal->getText(), path = listener.QualifiedNameAt(terminal);
        const bool parameter = path == last && typeParameters.count(last) != 0;
        if (parameter && !tested) return true;
        const bool member = RuleAs<CFlatParser::MemberNameTokenContext>(terminal->parent) != nullptr;
        const bool file = !parameter && (!member || path != last) && ReachPath(path, scope);
        // The member of a value: a function when it is called that way.
        if (member && !file) ReachPath(last, scope, Only::Functions);
        if (tested && !testsTypeParameter
            && (parameter || (!file && listener.fileImplementers_.count(last) == 0)))
        {
            testsTypeParameter = true;   // `p as T`: any interface named may be the one
            for (const auto& name : std::vector<std::string>(resolved.begin(), resolved.end()))
                ReachImplementers(name);
        }
        if (parameter) return true;
        resolved.insert(last);
        if (tested || testsTypeParameter) ReachImplementers(last);
        return file;
    }

    void AddName(const std::string& name)
    {
        if (allMembers || !names.insert(name).second) return;
        auto entry = waiting.find(name);
        if (entry == waiting.end()) return;
        const std::vector<Member> members = std::move(entry->second);
        waiting.erase(entry);
        for (const auto& member : members) Signature(member);
    }

    void NameAllMembers()
    {
        if (std::exchange(allMembers, true)) return;
        auto members = std::move(waiting);
        waiting.clear();
        for (const auto& [name, list] : members)
            for (const auto& member : list) Signature(member);
    }

    void Code(antlr4::tree::ParseTree* root, const std::string& scope)
    {
        Walk(root, [&](antlr4::tree::ParseTree* node)
        {
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
            {
                const auto type = terminal->getSymbol()->getType();
                if (type == CFlatParser::In) NameAllMembers();
                else if (type == CFlatParser::Identifier)
                {
                    AddName(terminal->getText());
                    // The code of an imported template may name any member of its arguments.
                    if (!Resolve(terminal, scope) && !direct)
                        if (const std::string path = listener.QualifiedNameAt(terminal);
                            listener.genericFunctionTemplates.count(path) != 0
                            || listener.genericStructTemplates.count(path) != 0
                            || listener.genericClassTemplates.count(path) != 0)
                            NameAllMembers();
                }
                else if (RuleAs<CFlatParser::MemberNameTokenContext>(node->parent) != nullptr)
                    AddName(terminal->getText());
                else if (type == CFlatParser::StringLiteral)
                    for (const auto& word : InterpolatedNames(terminal->getText()))
                    {
                        AddName(word);
                        ReachPath(word, scope);
                    }
                return false;
            }
            // A name declared here is not a use.
            if (auto* declarator = RuleAs<CFlatParser::DirectDeclaratorContext>(node);
                declarator != nullptr && declarator->declarator() == nullptr)
            {
                Code(declarator->assignmentExpression(), scope);
                return false;
            }
            // Whatever such a block needs is what it tests.
            if (auto* expected = RuleAs<CFlatParser::ExpectErrorStatementContext>(node))
                return expected->compoundStatement() == nullptr;
            if (auto* test = RuleAs<CFlatParser::TypeCheckExpressionContext>(node))
                for (auto* type : test->typeSpecifier()) Types(type, scope, true);
            if (auto* label = RuleAs<CFlatParser::LabeledStatementContext>(node))
            {
                Types(label->typeSpecifier(), scope, true);
                if (label->FatArrow() != nullptr) Types(label->constantExpression(), scope, true);
            }
            return true;
        });
    }

    static std::vector<std::string> InterpolatedNames(const std::string& text)
    {
        std::vector<std::string> result;
        if (text.find('{') == std::string::npos) return result;
        std::string word, qualified;
        for (char c : text)
        {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') { word += c; continue; }
            if (!word.empty()) result.push_back(word);
            if (!word.empty() && !qualified.empty()) result.push_back(qualified + word);
            qualified = c == '.' && !word.empty() ? qualified + word + "." : std::string();
            word.clear();
        }
        return result;
    }

    // The names a declaration's types use; a default value is code.
    void Types(antlr4::tree::ParseTree* root, const std::string& scope, bool tested = false)
    {
        Walk(root, [&](antlr4::tree::ParseTree* node)
        {
            const bool value = RuleAs<CFlatParser::InitializerContext>(node) != nullptr
                || RuleAs<CFlatParser::AssignmentExpressionContext>(node) != nullptr;
            if (value && !tested)
            {
                Code(node, scope);
                return false;
            }
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
                terminal != nullptr && terminal->getSymbol()->getType() == CFlatParser::Identifier
                && (tested || RuleAs<CFlatParser::DirectDeclaratorContext>(node->parent) == nullptr))
                Resolve(terminal, scope, tested);
            return true;
        });
    }

    // As Types, without what an imported template (`list<B>`) only points at.
    void HeldTypes(antlr4::tree::ParseTree* root, const std::string& scope)
    {
        Walk(root, [&](antlr4::tree::ParseTree* node)
        {
            if (auto* parameters = RuleAs<CFlatParser::GenericTypeParametersContext>(node))
            {
                auto* name = parameters->getStart()->getTokenIndex() > 0
                    ? listener.GetTokens()->get(parameters->getStart()->getTokenIndex() - 1) : nullptr;
                return name != nullptr && listener.fileNamesByLast_.count(name->getText()) != 0;
            }
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
                terminal != nullptr && terminal->getSymbol()->getType() == CFlatParser::Identifier)
                Resolve(terminal, scope);
            return true;
        });
    }

    void Signature(const Member& member)
    {
        auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(member.Tree);
        if (function == nullptr)
        {
            Types(member.Tree, member.Scope);
            return;
        }
        // Compiled, or inlined, where it is called: its body counts.
        if (function->genericTypeParameters() != nullptr || IsReturnBlockFunction(function))
        {
            Template(function, member.Scope);
            return;
        }
        signatures.emplace_back(function, member.Scope);
        Types(function->declarationSpecifiers(), member.Scope);
        Types(function->parameterTypeList(), member.Scope);
    }

    void Template(antlr4::ParserRuleContext* tree, const std::string& scope)
    {
        std::unordered_set<std::string> own;
        Walk(tree, [&](antlr4::tree::ParseTree* node)
        {
            auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(node);
            auto* str = RuleAs<CFlatParser::StructDefinitionContext>(node);
            auto* cls = RuleAs<CFlatParser::ClassDefinitionContext>(node);
            auto* iface = RuleAs<CFlatParser::InterfaceDefinitionContext>(node);
            auto* parameters = function != nullptr ? function->genericTypeParameters()
                : str != nullptr ? str->genericTypeParameters() : cls != nullptr ? cls->genericTypeParameters()
                : iface != nullptr ? iface->genericIdentifier()->genericTypeParameters() : nullptr;
            if (parameters != nullptr && parameters->typeParameterList() != nullptr)
                for (auto* entry : parameters->typeParameterList()->typeParameterEntry())
                    if (entry->typeSpecifier() != nullptr) own.insert(entry->typeSpecifier()->getText());
            return function == nullptr;
        });
        llvm::SaveAndRestore<std::unordered_set<std::string>> hidden(typeParameters, std::move(own));
        Code(tree, scope);
    }

    void AddMember(antlr4::tree::ParseTree* tree, CFlatParser::DirectDeclaratorContext* declarator,
                   const std::string& scope)
    {
        const std::string name = declarator != nullptr && declarator->Identifier() != nullptr
            ? declarator->Identifier()->getText() : std::string();
        // No plain name: an operator. The type's own name: a constructor.
        if (allMembers || name.empty() || names.count(name) != 0
            || name == scope.substr(scope.rfind('.') + 1))
            Signature({ tree, scope });
        else
            waiting[name].push_back({ tree, scope });
    }

    void Members(antlr4::ParserRuleContext* definition, const std::string& scope)
    {
        Walk(definition, [&](antlr4::tree::ParseTree* node)
        {
            if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
                AddMember(function, function->directDeclarator(), scope);
            else if (auto* method = RuleAs<CFlatParser::InterfaceMethodContext>(node))
                AddMember(method, method->directDeclarator(), scope);
            else if (auto* field = RuleAs<CFlatParser::InterfaceFieldContext>(node))
                AddMember(field, field->directDeclarator(), scope);
            else if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
            {
                // Building the holder takes the type of a field held by value and its default.
                for (auto* spec : declaration->declarationSpecifiers()->declarationSpecifier())
                    if (IsByValueTypeSpecifier(spec)) HeldTypes(spec->typeSpecifier(), scope);
                auto* list = declaration->initDeclaratorList();
                if (list != nullptr)
                    for (auto* item : list->initDeclarator()) Code(item->initializer(), scope);
                if (list == nullptr) AddMember(declaration->declarationSpecifiers(), nullptr, scope);
                else for (auto* item : list->initDeclarator())
                    AddMember(declaration->declarationSpecifiers(),
                        item->declarator() != nullptr ? item->declarator()->directDeclarator() : nullptr, scope);
            }
            else if (auto* base = RuleAs<CFlatParser::BaseSpecifierContext>(node))
                Types(base, scope);
            else
                return node == definition
                    || (RuleAs<CFlatParser::StructDefinitionContext>(node) == nullptr
                        && RuleAs<CFlatParser::ClassDefinitionContext>(node) == nullptr
                        && RuleAs<CFlatParser::DestructorDefinitionContext>(node) == nullptr);
            return false;
        });
    }

    void Expand(size_t index)
    {
        const FileName declared = listener.fileNames_[index];
        if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(declared.Tree))
            Signature({ function, declared.Scope });
        else if (auto* global = RuleAs<CFlatParser::DeclarationContext>(declared.Tree))
        {
            Types(global->declarationSpecifiers(), declared.Scope);
            for (auto* item : global->initDeclaratorList()->initDeclarator())
                Types(item->declarator(), declared.Scope);   // a prototype's parameters
        }
        else if (auto* alias = RuleAs<CFlatParser::UsingDeclarationContext>(declared.Tree))
            Types(alias->typeSpecifier(), declared.Scope);
        else if (declared.Generic())
            Template(declared.Tree, declared.Path);
        else
            Members(declared.Tree, declared.Path);
        if (direct && RuleAs<CFlatParser::InterfaceDefinitionContext>(declared.Tree) != nullptr)
            ReachImplementers(declared.Path.substr(declared.Path.rfind('.') + 1));
    }

    static bool IsMemberCode(antlr4::tree::ParseTree* node)
    {
        return RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr
            || RuleAs<CFlatParser::DestructorDefinitionContext>(node) != nullptr
            || RuleAs<CFlatParser::InitializerContext>(node) != nullptr;
    }

    // A definition the walk compiles now: its bodies and field defaults are code, and the
    // templates its members name get an instance, behind a pointer too.
    void Definition(antlr4::ParserRuleContext* definition, const std::string& path)
    {
        if (auto entry = listener.fileNamesByPath_.find(path); entry != listener.fileNamesByPath_.end())
            seen.insert(entry->second.begin(), entry->second.end());
        Members(definition, path);
        Walk(definition, [&](antlr4::tree::ParseTree* node)
        {
            if (IsMemberCode(node))
            {
                Code(node, path);
                return false;
            }
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
                terminal != nullptr && terminal->getSymbol()->getType() == CFlatParser::Identifier)
                ReachPath(listener.QualifiedNameAt(terminal), path, Only::Templates);
            auto* str = RuleAs<CFlatParser::StructDefinitionContext>(node);
            auto* cls = RuleAs<CFlatParser::ClassDefinitionContext>(node);
            if (node == definition || (str == nullptr && cls == nullptr)) return true;
            // A nested template compiles nothing here.
            if ((str != nullptr ? str->genericTypeParameters() : cls->genericTypeParameters()) == nullptr)
                Definition(str != nullptr ? static_cast<antlr4::ParserRuleContext*>(str) : cls,
                    path + "." + (str != nullptr ? str->directDeclarator() : cls->directDeclarator())->getText());
            return false;
        });
    }
};

bool MainListener::FileName::IsAggregate() const
{
    return RuleAs<CFlatParser::StructDefinitionContext>(Tree) != nullptr
        || RuleAs<CFlatParser::ClassDefinitionContext>(Tree) != nullptr;
}

// A global, constant or alias: only the walk makes it known.
bool MainListener::FileName::WalkOnly() const
{
    return RuleAs<CFlatParser::DeclarationContext>(Tree) != nullptr
        || RuleAs<CFlatParser::UsingDeclarationContext>(Tree) != nullptr;
}

bool MainListener::FileName::Generic() const
{
    if (auto* str = RuleAs<CFlatParser::StructDefinitionContext>(Tree)) return str->genericTypeParameters() != nullptr;
    if (auto* cls = RuleAs<CFlatParser::ClassDefinitionContext>(Tree)) return cls->genericTypeParameters() != nullptr;
    if (auto* iface = RuleAs<CFlatParser::InterfaceDefinitionContext>(Tree))
        return iface->genericIdentifier()->genericTypeParameters() != nullptr;
    return false;
}

void MainListener::AddFileName(antlr4::ParserRuleContext* tree, const std::string& name, const std::string& scope)
{
    const std::string path = scope.empty() ? name : scope + "." + name;
    fileNamesByPath_[path].push_back(fileNames_.size());
    fileNamesByLast_[name.substr(name.rfind('.') + 1)].push_back(fileNames_.size());
    FileName entry;
    entry.Tree = tree;
    entry.Path = path;
    entry.Scope = scope;
    entry.Start = tree->getStart()->getStartIndex();
    fileNames_.push_back(std::move(entry));
}

// By interface or base name, the aggregates of the file that implement it, through other bases too.
void MainListener::CollectFileImplementers()
{
    for (size_t index = 0; index < fileNames_.size(); ++index)
    {
        if (!fileNames_[index].IsAggregate()) continue;
        std::vector<size_t> pending{ index };
        std::unordered_set<std::string> seen;
        while (!pending.empty())
        {
            auto* tree = fileNames_[pending.back()].Tree;
            pending.pop_back();
            for (auto* child : tree->children)
            {
                auto* base = RuleAs<CFlatParser::BaseSpecifierContext>(child);
                if (base == nullptr) continue;
                const std::string name = base->Identifier().back()->getText();
                if (!seen.insert(name).second) continue;
                fileImplementers_[name].push_back(index);
                if (auto bases = fileNamesByLast_.find(name); bases != fileNamesByLast_.end())
                    pending.insert(pending.end(), bases->second.begin(), bases->second.end());
            }
        }
    }
}

const std::vector<size_t>& MainListener::FileNameEdges(size_t index)
{
    if (!fileNames_[index].Edges)
    {
        FileNameScan scan(*this, true);
        scan.Expand(index);
        fileNames_[index].Edges = std::move(scan.found);
        fileNames_[index].TestsTypeParameter = scan.testsTypeParameter;
    }
    return *fileNames_[index].Edges;
}

// Nothing is left to do for this declaration before code that names it compiles.
bool MainListener::FileNameDone(const FileName& name)
{
    // A global or alias is declared once the walk is past it: at its own position it is not yet known.
    if (name.WalkOnly() ? name.Start < walkPosition_ : name.Start <= walkPosition_) return true;
    if (name.IsAggregate())
        return name.Generic() ? registeredFileTemplates_.count(name.Path) != 0
                              : HasLayout(name.Path) && aheadComplete_.count(name.Path) != 0;
    if (auto* iface = RuleAs<CFlatParser::InterfaceDefinitionContext>(name.Tree))
        return !name.Generic() || preparsedInterfaceDefinitions_.count(iface) != 0;
    if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(name.Tree))
        return function->genericTypeParameters() != nullptr || aheadSignatures_.count(function) != 0
            || !NamesAheadSignature(function);
    return false;
}

// True when all this declaration leads to, by any path, is done. Once true it stays true.
bool MainListener::FileNameClosed(size_t index)
{
    std::vector<std::pair<size_t, size_t>> path{ { index, 0 } };   // name, next edge
    std::unordered_set<size_t> visited{ index };
    size_t blocked = SIZE_MAX;
    while (!path.empty() && blocked == SIZE_MAX)
    {
        auto [current, next] = path.back();
        FileName& name = fileNames_[current];
        if (next == 0 && !name.Closed)
        {
            // The answer of last time holds until the name that blocked it is done.
            if (name.BlockedBy != SIZE_MAX && (!FileNameDone(fileNames_[name.BlockedBy])
                    || fileNames_[name.BlockedBy].TestsTypeParameter)) blocked = name.BlockedBy;
            else if (!FileNameDone(name)) blocked = current;
            if (blocked != SIZE_MAX) break;
        }
        if (name.Closed || (next >= FileNameEdges(current).size() && !name.TestsTypeParameter))
        {
            path.pop_back();
            continue;
        }
        // `p is T`: what counts is what the caller names, so it is read each time.
        if (name.TestsTypeParameter)
        {
            blocked = current;
            break;
        }
        ++path.back().second;
        if (const size_t edge = (*fileNames_[current].Edges)[next]; visited.insert(edge).second)
            path.emplace_back(edge, 0);
    }
    if (blocked == SIZE_MAX)
        for (size_t name : visited) fileNames_[name].Closed = true;
    else
        for (const auto& entry : path) fileNames_[entry.first].BlockedBy = blocked;
    return blocked == SIZE_MAX;
}

// Whether a definition names anything that leads to a declaration further down. In a file that
// declares its types before their use the answer is no for each, and the walk does nothing more.
bool MainListener::NamesLeadFurtherDown(antlr4::ParserRuleContext* definition)
{
    auto leads = [&](const std::string& name)
    {
        if (closedLastNames_.count(name) != 0) return false;
        for (const auto* index : { &fileNamesByLast_, &fileImplementers_ })
            if (auto entry = index->find(name); entry != index->end()
                && std::ranges::any_of(entry->second, [&](size_t used) { return !FileNameClosed(used); }))
                return true;
        closedLastNames_.insert(name);   // closed stays closed
        return false;
    };
    for (size_t i = definition->getStart()->getTokenIndex(); i <= definition->getStop()->getTokenIndex(); ++i)
    {
        auto* token = GetTokens()->get(i);
        if (token->getType() == CFlatParser::Identifier && leads(token->getText())) return true;
        if (token->getType() == CFlatParser::StringLiteral
            && std::ranges::any_of(FileNameScan::InterpolatedNames(token->getText()), leads))
            return true;
    }
    return false;
}

/*
 * An aggregate whose own members compile before it has a layout: an instance its fields build has
 * a body that names it, or a nested type names a later sibling or a field of what encloses it.
 * It is laid out ahead of them.
 */
bool MainListener::NestNeededFirst(antlr4::ParserRuleContext* definition, const std::string& rootName)
{
    const auto& nest = fileNests_[rootName];
    std::unordered_map<size_t, size_t> own;   // name, position
    for (const auto& path : nest)
        if (auto entry = fileNamesByPath_.find(path); entry != fileNamesByPath_.end())
            for (size_t index : entry->second)
                if (!fileNames_[index].Generic()) own.emplace(index, fileNames_[index].Start);
    auto namesField = [](const FileName& owner, const std::unordered_set<std::string>& names)
    {
        bool found = false;
        FileNameScan::Walk(owner.Tree, [&](antlr4::tree::ParseTree* node)
        {
            if (auto* list = RuleAs<CFlatParser::InitDeclaratorListContext>(node))
                for (auto* item : list->initDeclarator())
                    found = found || (item->declarator() != nullptr && names.count(
                        getDirectDeclName(item->declarator()->directDeclarator())) != 0);
            return node == owner.Tree || (!found && !FileNameScan::IsMemberCode(node)
                && RuleAs<CFlatParser::StructDefinitionContext>(node) == nullptr
                && RuleAs<CFlatParser::ClassDefinitionContext>(node) == nullptr);
        });
        return found;
    };
    std::vector<size_t> templates;
    std::unordered_set<size_t> seen;
    std::function<bool(antlr4::ParserRuleContext*, const std::string&)> visit =
        [&](antlr4::ParserRuleContext* aggregate, const std::string& path)
    {
        const size_t start = aggregate->getStart()->getStartIndex();
        const bool nested = aggregate != definition;
        FileNameScan named(*this, true), code(*this, true);
        code.allMembers = false;
        if (nested) code.Members(aggregate, path);
        bool needed = false;
        FileNameScan::Walk(aggregate, [&](antlr4::tree::ParseTree* node)
        {
            if (FileNameScan::IsMemberCode(node))
            {
                if (nested) code.Code(node, path);
                return false;
            }
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
                terminal != nullptr && terminal->getSymbol()->getType() == CFlatParser::Identifier)
                named.ReachPath(QualifiedNameAt(terminal), path, FileNameScan::Only::Templates);
            auto* str = RuleAs<CFlatParser::StructDefinitionContext>(node);
            auto* cls = RuleAs<CFlatParser::ClassDefinitionContext>(node);
            if (node == aggregate || (str == nullptr && cls == nullptr)) return !needed;
            if ((str != nullptr ? str->genericTypeParameters() : cls->genericTypeParameters()) == nullptr)
                needed = needed || visit(str != nullptr ? static_cast<antlr4::ParserRuleContext*>(str) : cls,
                    path + "." + (str != nullptr ? str->directDeclarator() : cls->directDeclarator())->getText());
            return false;
        });
        templates.insert(templates.end(), named.found.begin(), named.found.end());
        return needed || std::ranges::any_of(code.found, [&](size_t index)
        {
            auto other = own.find(index);
            if (other == own.end()) return false;
            return other->second > start || (other->second < start
                && path.starts_with(fileNames_[index].Path + ".") && namesField(fileNames_[index], code.names));
        });
    };
    if (visit(definition, rootName)) return true;
    // What a template instance compiles: its own code and that of the templates it names.
    while (!templates.empty())
    {
        const size_t index = templates.back();
        templates.pop_back();
        if (!seen.insert(index).second) continue;
        for (size_t edge : FileNameEdges(index))
        {
            if (own.count(edge) != 0) return true;
            if (fileNames_[edge].Generic()) templates.push_back(edge);
        }
    }
    return false;
}

// Creates the storage of a later type's shared statics. False when one still waits for a layout.
bool MainListener::DeclareLaterStatics(const std::string& owner)
{
    auto* compiler = compilerLLVM;
    auto scanned = compiler->scannedAggregates_.find(owner);
    if (scanned == compiler->scannedAggregates_.end()) return true;
    bool complete = true;
    for (auto type : scanned->second.Statics)
    {
        const std::string name = owner + "." + type.VariableName;
        // A const static stays undeclared: a folder would read the early zero as its value.
        if (type.IsArrayView || type.ConstMask != 0 || compiler->GlobalVariableStorage(name) != nullptr)
            continue;
        const std::string typeName = compiler->ResolveTypeAlias(type.TypeName);
        if (auto held = fileAggregates_.find(typeName); !type.Pointer && held != fileAggregates_.end()
            && !held->second.IsGeneric() && !HasLayout(typeName))
        {
            complete = false;
            continue;
        }
        llvm::Type* storage = compiler->GetType(type);
        if (storage == nullptr || !storage->isSized()) continue;
        type.VariableName = name;
        auto* global = compiler->CreateGlobalVariable(type, nullptr, false, type.UserAlignValue);
        for (const char* mark : { "cflat.forward_definition", "cflat.early_static" })
            global->setMetadata(mark, llvm::MDNode::get(*compiler->context, {}));
        compiler->globalVariableTypes[name] = type;
    }
    return complete;
}

// Lays out what `definition` reaches further down (`needed`, in source order), and makes its
// templates, static members and `unique` signatures known.
void MainListener::LayOutLaterAggregates(antlr4::ParserRuleContext* definition, const std::string& rootName,
    bool rootFirst, const std::vector<size_t>& needed,
    const std::vector<std::pair<CFlatParser::FunctionDefinitionContext*, std::string>>& signatures)
{
    const size_t start = definition->getStart()->getStartIndex();
    std::vector<std::string> roots;
    llvm::SaveAndRestore<size_t> holder(completingHolderStart_, start);
    llvm::SaveAndRestore<bool> ahead(completingAhead_, true);
    llvm::SaveAndRestore<bool> layingOut(layingOutAhead_, true);
    llvm::SaveAndRestore<bool> preparsing(preparsingAggregateLayouts_, true);
    llvm::SaveAndRestore<bool> fileScope(global_scope, true);
    // Records still queued from before are the walk's next drain: their statics belong to it.
    std::vector<PendingInstantiation> queuedBefore = pendingInstantiations;
    auto owedStatics = llvm::make_scope_exit([&]
    {
        for (auto& record : queuedBefore)
            if (HasPendingInstanceStatics(record.mangledName))
            {
                record.staticsOnly = true;
                pendingInstantiations.insert(pendingInstantiations.begin(), std::move(record));
            }
    });
    for (size_t index : needed)
    {
        const std::string path = fileNames_[index].Path;
        if (fileInterfaces_.count(path) != 0) PreparseFileInterface(path);
        else if (fileNames_[index].Generic()) RegisterFileTemplate(path);
        else if (auto found = fileAggregates_.find(path); found != fileAggregates_.end()
                 && found->second.Root != rootName
                 && std::find(roots.begin(), roots.end(), found->second.Root) == roots.end())
            roots.push_back(found->second.Root);
    }
    auto declareStatics = [&]
    {
        for (const auto& root : roots)
            for (const auto& name : fileNests_[root])
                if (DeclareLaterStatics(name) && HasLayout(name)) aheadComplete_.insert(name);
    };
    declareStatics();
    std::unordered_map<std::string, int> state;
    auto layOut = [&](const std::string& name, const std::string& waiting)
    {
        const size_t deferred = deferredGenericMemberBodies_.size();
        if (LayoutReady(name, start, waiting, state))
            CompleteAggregateLayout(name);
        QueueWaitingInstances(deferred, fileAggregates_.at(name).SourceIndex);
    };
    // The definition the walk is at keeps its ordinary parse, unless a later aggregate holds it:
    // its bodies may need that one.
    std::string waiting = rootName;
    std::vector<std::string> holders = roots;
    std::unordered_set<std::string> seen;
    while (!rootName.empty() && !rootFirst && !holders.empty())
    {
        auto holder = fileAggregates_.find(holders.back());
        holders.pop_back();
        if (holder == fileAggregates_.end() || !seen.insert(holder->first).second) continue;
        for (const auto& held : CollectHeldAggregates(holder->second.Context(), holder->second.Namespace))
        {
            rootFirst = rootFirst || held == rootName;
            holders.push_back(held);
        }
    }
    if (rootFirst)
    {
        layOut(rootName, {});
        state.clear();
        waiting.clear();
    }
    for (const auto& name : roots)
        if (!HasLayout(name)) layOut(name, waiting);
    // What the walked aggregate holds through an instance or a template is built before it too.
    size_t deferred = deferredGenericMemberBodies_.size();
    if (!rootName.empty() && !HasLayout(rootName))
    {
        const FileAggregate& root = fileAggregates_.at(rootName);
        std::unordered_map<std::string, int> held;
        std::vector<std::string> ready;
        for (const auto& name : CollectHeldAggregates(root.Context(), root.Namespace))
            if (name != rootName && LayoutReady(name, start, rootName, held))
                ready.push_back(name);
        if (CompleteHeldAggregates(std::move(ready)))
        {
            auto savedSubstitutions = activeTypeSubstitutions;
            ProcessPendingInstantiations();
            activeTypeSubstitutions = savedSubstitutions;
        }
    }
    QueueWaitingInstances(deferred, start);
    declareStatics();   // those of a type that waited for a layout above
    deferred = deferredGenericMemberBodies_.size();
    InstantiateLaterSignatures(signatures, start, state);
    QueueWaitingInstances(deferred, SIZE_MAX);
}

// Queues the member bodies of the instances a layout done ahead made. `due` is where the walk
// would have made them.
void MainListener::QueueWaitingInstances(size_t from, size_t due)
{
    for (size_t i = from; i < deferredGenericMemberBodies_.size(); ++i)
    {
        const std::string& owner = deferredGenericMemberBodies_[i].ownerName;
        if (owner.find('$') == std::string::npos) continue;
        auto queued = std::find_if(waitingInstances_.begin(), waitingInstances_.end(),
            [&](const auto& entry) { return entry.first == owner; });
        if (queued == waitingInstances_.end())
            waitingInstances_.emplace_back(owner, due);
        else
            queued->second = std::min(queued->second, due);
    }
}

// `unique` is a soft keyword, matched by text as ParseDeclarationSpecifiers does.
bool MainListener::NamesUnique(CFlatParser::FunctionDefinitionContext* function)
{
    bool unique = false;
    for (antlr4::tree::ParseTree* part : { static_cast<antlr4::tree::ParseTree*>(function->declarationSpecifiers()),
                                           static_cast<antlr4::tree::ParseTree*>(function->parameterTypeList()) })
        FileNameScan::Walk(part, [&](antlr4::tree::ParseTree* node)
        {
            unique = unique || (TreeAs<antlr4::tree::TerminalNode>(node) != nullptr && node->getText() == "unique");
            return !unique;
        });
    return unique;
}

// A signature that names a tuple or a generic instance is built ahead too: a call above it
// reaches that instance before its own parse. Same path as `unique`.
bool MainListener::NamesAheadSignature(CFlatParser::FunctionDefinitionContext* function)
{
    if (NamesUnique(function)) return true;
    bool instance = false;
    for (antlr4::tree::ParseTree* part : { static_cast<antlr4::tree::ParseTree*>(function->declarationSpecifiers()),
                                           static_cast<antlr4::tree::ParseTree*>(function->parameterTypeList()) })
        FileNameScan::Walk(part, [&](antlr4::tree::ParseTree* node)
        {
            instance = instance || RuleAs<CFlatParser::TupleTypeSpecifierContext>(node) != nullptr
                || RuleAs<CFlatParser::GenericTypeParametersContext>(node) != nullptr;
            return !instance;
        });
    return instance;
}

// A call above a function returning or taking `unique T*`, a tuple or a generic instance needs that
// instance built, or the value is refused (or never freed) there. A generic `unique` signature waits.
void MainListener::InstantiateLaterSignatures(
    const std::vector<std::pair<CFlatParser::FunctionDefinitionContext*, std::string>>& signatures,
    size_t position, std::unordered_map<std::string, int>& state)
{
    const size_t queued = pendingInstantiations.size();
    for (const auto& [func, scopeName] : signatures)
    {
        if (func->getStart()->getStartIndex() < position || aheadSignatures_.count(func) != 0
            || !NamesAheadSignature(func))
            continue;
        LLVMBackend::NamespaceScope scope(Compiler(func), scopeName);
        std::vector<std::string> names;
        std::vector<antlr4::ParserRuleContext*> parts;
        if (func->declarationSpecifiers() != nullptr) parts.push_back(func->declarationSpecifiers());
        if (func->parameterTypeList() != nullptr) parts.push_back(func->parameterTypeList());
        bool ready = true;
        for (auto* part : parts)
        {
            ready = ready && !NamesLaterDeclaration(part, position);
            FileNameScan::Walk(part, [&](antlr4::tree::ParseTree* node)
            {
                if (auto* type = RuleAs<CFlatParser::TypeSpecifierContext>(node))
                    AddAggregateTypeNames(type, scopeName, names);
                return true;
            });
        }
        for (const auto& name : names)
            ready = ready && LayoutReady(name, position, {}, state);
        if (!ready) continue;
        for (auto* part : parts)
            ScanAndQueueGenericTypeUses(part);
        if (FunctionDeclaresReturnType(func)) getFunctionReturnType(func);
        ParseParameterTypeList(func->parameterTypeList());
        aheadSignatures_.insert(func);
    }
    if (pendingInstantiations.size() == queued) return;
    auto savedSubstitutions = activeTypeSubstitutions;
    ProcessPendingInstantiations();
    activeTypeSubstitutions = savedSubstitutions;
}

/*
 * Members of an instance made by a layout done ahead have no walk position: a body below may need
 * them compiled. Those that lead to something declared further down wait for it.
 */
void MainListener::CompileWaitingInstances(size_t position)
{
    if (waitingInstances_.empty()) return;
    std::vector<std::pair<std::string, size_t>> waiting;
    waiting.swap(waitingInstances_);
    for (const auto& [owner, due] : waiting)
    {
        const std::string templateName = owner.substr(0, owner.find('$'));
        auto later = fileAggregates_.find(templateName);
        // A template nested in a type, or one with a nest of its own, keeps the walk's order.
        const bool nest = (later != fileAggregates_.end() && later->second.Root != later->first)
            || std::any_of(deferredGenericMemberBodies_.begin(), deferredGenericMemberBodies_.end(),
                   [&](const DeferredGenericMemberBody& body)
                   {
                       return (body.waitForNestStatics || body.waitForEnclosingLayout)
                           && (body.ownerName == owner || body.ownerName.starts_with(owner + "."));
                   });
        if (nest) continue;
        // Before `due`, only a body with nothing still to come is compiled; none before its statics.
        std::function<bool(const TypeSpelling&)> closed = [&](const TypeSpelling& type)
        {
            if (auto entry = fileNamesByPath_.find(type.base); entry != fileNamesByPath_.end())
                for (size_t index : entry->second)
                    if (!FileNameClosed(index)
                        || (!fileNames_[index].Generic() && fileNames_[index].Start >= position))
                        return false;
            return std::ranges::all_of(type.args, closed);
        };
        // A by-value type argument is laid out first, also after `due`.
        std::function<bool(const TypeSpelling&)> laidOut = [&](const TypeSpelling& type)
        {
            return std::ranges::all_of(type.args, [&](const TypeSpelling& arg)
                { return arg.pointerDepth != 0 || arg.view
                    || ((fileAggregates_.count(arg.base) == 0 || !arg.args.empty() || HasLayout(arg.base))
                        && laidOut(arg)); });
        };
        TypeSpelling spelling;
        const bool known = DemangleType(*compilerLLVM, owner, spelling);
        if (HasPendingInstanceStatics(owner) || (known && !laidOut(spelling))
            || (position < due && (!pendingInstanceStatics_.empty() || !known || !closed(spelling))))
            waitingInstances_.emplace_back(owner, due);
        else
            ProcessDeferredGenericMemberBodies(0, false, owner);
    }
}

void MainListener::CompleteBeforeDefinition(CFlatParser::ExternalDeclarationContext* ctx,
                                            const std::string& namespaceName)
{
    const size_t start = ctx->getStart()->getStartIndex();
    walkPosition_ = start;
    std::string rootName;
    auto layOut = [&]
    {
        // Files that declare their aggregates first pay nothing.
        if (start > lastLaterNeedStart_) return;
        // The file scan does not look inside `expect_error` blocks, so nothing there completes ahead.
        for (auto* parent = ctx->parent; parent != nullptr; parent = parent->parent)
            if (RuleAs<CFlatParser::ExpectErrorDeclarationContext>(parent) != nullptr) return;
        antlr4::ParserRuleContext* definition = nullptr;
        auto qualified = [&](const std::string& name)
        { return namespaceName.empty() ? name : namespaceName + "." + name; };
        // A template compiles nothing where it is written.
        if (auto* str = ctx->structDefinition(); str != nullptr && str->genericTypeParameters() == nullptr)
        {
            definition = str;
            rootName = qualified(str->directDeclarator()->getText());
        }
        else if (auto* cls = ctx->classDefinition(); cls != nullptr && cls->genericTypeParameters() == nullptr)
        {
            definition = cls;
            rootName = qualified(cls->directDeclarator()->getText());
        }
        else if (auto* func = ctx->functionDefinition(); func != nullptr && func->genericTypeParameters() == nullptr)
            definition = func;
        else if (auto* program = ctx->programDefinition())
            definition = program;
        else if (auto* declaration = ctx->declaration())
        {
            // A list of prototypes needs no layout.
            auto* list = declaration->initDeclaratorList();
            if (list != nullptr && !std::ranges::all_of(list->initDeclarator(), [](auto* init)
                    { return init->declarator() != nullptr && init->declarator()->children.size() > 1; }))
                definition = declaration;
        }
        if (definition == nullptr) return;
        if (!rootName.empty())
        {
            auto found = fileAggregates_.find(rootName);
            if (found == fileAggregates_.end() || found->second.Context() != definition
                || found->second.IsGeneric())
                rootName.clear();
        }
        if (std::unordered_map<std::string, int> state; !rootName.empty())
            FoldLaterSizeofConsts(definition, start, rootName, state);
        const bool rootFirst = !rootName.empty() && NestNeededFirst(definition, rootName);
        if (!rootFirst && !NamesLeadFurtherDown(definition)) return;
        FileNameScan scan(*this);
        if (!rootName.empty())
        {
            scan.Definition(definition, rootName);
            for (const auto& name : CollectHeldAggregates(definition, namespaceName))
                scan.ReachPath(name, {});
        }
        else if (auto* global = ctx->declaration())
        {
            // A pointer needs no layout, only what its value names.
            for (auto* spec : global->declarationSpecifiers()->declarationSpecifier())
                if (IsByValueTypeSpecifier(spec)) scan.Types(spec, namespaceName);
            scan.Code(global->initDeclaratorList(), namespaceName);
        }
        else
            scan.Code(definition, namespaceName);
        // An operator names no declaration at its use, so every operator below this point whose result or
        // parameters name a tuple or instance is taken as reached: its layout and signature come ahead.
        for (const auto& [op, opScope] : aheadOperators_)
            if (op->getStart()->getStartIndex() > start && aheadSignatures_.count(op) == 0)
            {
                scan.signatures.emplace_back(op, opScope);
                scan.Types(op->declarationSpecifiers(), opScope);
                scan.Types(op->parameterTypeList(), opScope);
            }
        std::vector<size_t> needed;
        for (size_t index : scan.found)
        {
            const FileName& name = fileNames_[index];
            auto own = fileAggregates_.find(name.Path);
            if (!name.WalkOnly() && !FileNameDone(name)
                && (rootName.empty() || own == fileAggregates_.end() || own->second.Root != rootName))
                needed.push_back(index);
        }
        if (needed.empty() && !rootFirst) return;
        std::ranges::sort(needed);
        LayOutLaterAggregates(definition, rootName, rootFirst, needed, scan.signatures);
    };
    layOut();
    // A definition not laid out yet may be a type argument: its own parse comes first.
    if (rootName.empty() || HasLayout(rootName))
        CompileWaitingInstances(start);
}

void MainListener::PreparseAggregateDefinitions(
    CFlatParser::TranslationUnitContext* ctx,
    const std::vector<CFlatParser::FunctionDefinitionContext*>& deferredFunctions)
{
        if (ctx == nullptr) return;
        undeclaredMethods_.insert(deferredFunctions.begin(), deferredFunctions.end());
        auto declared = llvm::make_scope_exit([&] { undeclaredMethods_.clear(); });
        std::unordered_map<std::string, std::vector<size_t>> earlierAggregateUses;
        std::unordered_set<std::string> genericTemplateUses;
        struct PointerAccessMember
        {
            std::string Name;
            size_t OperatorToken = 0;
            bool Called = false;
        };
        struct PointerFieldAccessPath
        {
            std::string RootType;
            std::vector<PointerAccessMember> Members;
        };
        std::vector<PointerFieldAccessPath> pointerFieldAccessPaths;
        auto nominalTypeName = [&](CFlatParser::TypeSpecifierContext* type,
                                   const std::string& namespaceName) -> std::string {
            return NominalAggregateName(type, namespaceName);
        };
        auto isByValueTypeSpecifier = [](CFlatParser::DeclarationSpecifierContext* spec) {
            return IsByValueTypeSpecifier(spec);
        };
        auto genericTemplateName = [&](CFlatParser::TypeSpecifierContext* type,
                                       const std::string& namespaceName) -> std::string {
            const bool generic = (type != nullptr
                    && type->genericIdentifier() != nullptr
                    && type->genericIdentifier()->genericTypeParameters() != nullptr)
                || (type != nullptr && type->qualifiedGenericIdentifier() != nullptr
                    && type->qualifiedGenericIdentifier()->genericTypeParameters() != nullptr);
            return generic ? nominalTypeName(type, namespaceName) : std::string();
        };
        std::unordered_set<std::string> deferredAggregateTypes;
        auto recordGenericArgumentUses = [&](auto&& self, CFlatParser::TypeSpecifierContext* type,
                                             const std::string& namespaceName, size_t sourceIndex,
                                             bool deferred) -> void {
            if (type == nullptr) return;
            auto recordArguments = [&](CFlatParser::GenericTypeParametersContext* parameters) {
                if (parameters == nullptr || parameters->typeParameterList() == nullptr) return;
                for (auto* entry : parameters->typeParameterList()->typeParameterEntry())
                {
                    if (entry->typeSpecifier() == nullptr || entry->pointer() != nullptr
                        || entry->arrayTypeSuffix() != nullptr || entry->Identifier() != nullptr)
                        continue;
                    auto* argumentType = entry->typeSpecifier();
                    if (std::string generic = genericTemplateName(argumentType, namespaceName);
                        !generic.empty())
                        genericTemplateUses.insert(generic);
                    if (std::string name = nominalTypeName(argumentType, namespaceName); !name.empty())
                    {
                        if (deferred) deferredAggregateTypes.insert(name);
                        else earlierAggregateUses[name].push_back(sourceIndex);
                    }
                    self(self, argumentType, namespaceName, sourceIndex, deferred);
                }
            };
            if (auto* generic = type->genericIdentifier(); generic != nullptr)
                recordArguments(generic->genericTypeParameters());
            if (auto* qualified = type->qualifiedGenericIdentifier(); qualified != nullptr)
                recordArguments(qualified->genericTypeParameters());
        };
        auto recordDeclarationTypes = [&](CFlatParser::DeclarationSpecifiersContext* specs,
                                          const std::string& namespaceName, size_t sourceIndex) {
            if (specs == nullptr) return;
            for (auto* spec : specs->declarationSpecifier())
                if (auto* type = spec->typeSpecifier())
                {
                    const std::string generic = genericTemplateName(type, namespaceName);
                    if (!generic.empty())
                        genericTemplateUses.insert(generic);
                    if (isByValueTypeSpecifier(spec))
                    {
                        if (std::string name = nominalTypeName(type, namespaceName); !name.empty())
                            earlierAggregateUses[name].push_back(sourceIndex);
                        if (!generic.empty())
                            recordGenericArgumentUses(recordGenericArgumentUses, type,
                                namespaceName, sourceIndex, false);
                    }
                }
        };
        auto recordDeferredTypes = [&](CFlatParser::DeclarationSpecifiersContext* specs,
                                       const std::string& namespaceName) {
            if (specs == nullptr) return;
            for (auto* spec : specs->declarationSpecifier())
                if (auto* type = spec->typeSpecifier())
                {
                    const std::string generic = genericTemplateName(type, namespaceName);
                    if (!generic.empty())
                        genericTemplateUses.insert(generic);
                    if (isByValueTypeSpecifier(spec))
                    {
                        if (std::string name = nominalTypeName(type, namespaceName); !name.empty())
                            deferredAggregateTypes.insert(name);
                        if (!generic.empty())
                            recordGenericArgumentUses(recordGenericArgumentUses, type,
                                namespaceName, 0, true);
                    }
                }
        };
        for (auto* func : deferredFunctions)
        {
            const std::string namespaceName = NamespaceNameFromContext(Compiler(func), func);
            recordDeferredTypes(func->declarationSpecifiers(), namespaceName);
            if (auto* parameters = func->parameterTypeList(); parameters != nullptr
                && parameters->parameterList() != nullptr)
                for (auto* parameter : parameters->parameterList()->parameterDeclaration())
                    recordDeferredTypes(parameter->declarationSpecifiers(), namespaceName);
        }
        std::function<void(CFlatParser::ExternalDeclarationContext*, const std::string&)> collectUses;
        std::function<void(CFlatParser::IfConstDeclarationContext*, const std::string&)> collectIfConstUses;
        collectIfConstUses = [&](CFlatParser::IfConstDeclarationContext* ifConst,
                                 const std::string& namespaceName) {
            RequireStackHeadroom(ifConst);
            auto recorded = compilerLLVM->GetSourceOrderedIfConstDecision(ifConst);
            if (!recorded) return;
            const int decision = *recorded;
            auto blocks = ifConst->ifConstBlock();
            if (blocks.empty() || decision < 0) return;
            if (decision == 0 && ifConst->ifConstDeclaration() != nullptr)
            {
                collectIfConstUses(ifConst->ifConstDeclaration(), namespaceName);
                return;
            }
            const size_t index = decision != 0 ? 0 : 1;
            if (index < blocks.size())
                for (auto* child : blocks[index]->externalDeclaration()) collectUses(child, namespaceName);
        };
        collectUses = [&](CFlatParser::ExternalDeclarationContext* ext, const std::string& namespaceName) {
            RequireStackHeadroom(ext);
            if (auto* ns = ext->namespaceDefinition())
            {
                std::string nested;
                for (auto* id : ns->Identifier())
                    nested += (nested.empty() ? "" : ".") + id->getText();
                if (!namespaceName.empty()) nested = namespaceName + "." + nested;
                LLVMBackend::NamespaceScope scope(Compiler(ns), nested);
                for (auto* child : ns->externalDeclaration()) collectUses(child, nested);
                return;
            }
            if (auto* func = ext->functionDefinition())
            {
                const size_t sourceIndex = func->getStart()->getStartIndex();
                std::unordered_set<std::string> localNames;
                std::unordered_map<std::string, std::string> localPointerAggregateTypes;
                if (auto* parameters = func->parameterTypeList(); parameters != nullptr
                    && parameters->parameterList() != nullptr)
                    for (auto* parameter : parameters->parameterList()->parameterDeclaration())
                    {
                        recordDeclarationTypes(parameter->declarationSpecifiers(), namespaceName, sourceIndex);
                        if (parameter->declarator() != nullptr)
                            if (std::string name = getDirectDeclName(parameter->declarator()->directDeclarator());
                                !name.empty())
                            {
                                localNames.insert(name);
                                if (parameter->declarationSpecifiers() != nullptr)
                                    for (auto* spec : parameter->declarationSpecifiers()->declarationSpecifier())
                                        if ((spec->pointer() != nullptr || IsArrayViewArg(spec))
                                            && spec->typeSpecifier() != nullptr)
                                            if (std::string typeName = nominalTypeName(
                                                    spec->typeSpecifier(), namespaceName);
                                                !typeName.empty())
                                                localPointerAggregateTypes[name] = typeName;
                            }
                    }
                auto getMemberAccesses = [](CFlatParser::PostfixExpressionContext* postfix) {
                    std::vector<PointerAccessMember> result;
                    auto members = postfix->memberNameToken();
                    auto calls = postfix->LeftParen();
                    for (size_t i = 0; i < members.size(); ++i)
                    {
                        const size_t memberIndex = members[i]->getStart()->getTokenIndex();
                        const size_t nextMemberIndex = i + 1 < members.size()
                            ? members[i + 1]->getStart()->getTokenIndex()
                            : std::numeric_limits<size_t>::max();
                        const bool called = std::any_of(calls.begin(), calls.end(), [&](auto* call) {
                            const size_t callIndex = call->getSymbol()->getTokenIndex();
                            return memberIndex < callIndex && callIndex < nextMemberIndex;
                        });
                        size_t operatorToken = 0;
                        for (size_t childIndex = 1; childIndex < postfix->children.size(); ++childIndex)
                            if (postfix->children[childIndex] == members[i])
                                if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(
                                        postfix->children[childIndex - 1]))
                                    operatorToken = terminal->getSymbol()->getType();
                        result.push_back({ members[i]->getText(), operatorToken, called });
                    }
                    return result;
                };
                auto scanFunction = [&](antlr4::tree::ParseTree* root) {
                    std::vector<antlr4::tree::ParseTree*> pending;
                    if (root != nullptr) pending.push_back(root);
                    while (!pending.empty())
                    {
                        antlr4::tree::ParseTree* node = pending.back();
                        pending.pop_back();
                        // A declaration and a postfix chain with a member both span two tokens at least.
                        if (!antlr4::RuleContext::is(*node) || SpansOneToken(node)) continue;
                        if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
                        {
                            if (declaration->declarationSpecifiers() != nullptr)
                                recordDeclarationTypes(declaration->declarationSpecifiers(), namespaceName, sourceIndex);
                            if (declaration->initDeclaratorList() != nullptr)
                                for (auto* item : declaration->initDeclaratorList()->initDeclarator())
                                    if (item->declarator() != nullptr)
                                        if (std::string name = getDirectDeclName(
                                                item->declarator()->directDeclarator()); !name.empty())
                                        {
                                            localNames.insert(name);
                                            if (declaration->declarationSpecifiers() != nullptr)
                                                for (auto* spec : declaration->declarationSpecifiers()->declarationSpecifier())
                                                    if ((spec->pointer() != nullptr || IsArrayViewArg(spec))
                                                        && spec->typeSpecifier() != nullptr)
                                                        if (std::string typeName = nominalTypeName(
                                                                spec->typeSpecifier(), namespaceName);
                                                            !typeName.empty())
                                                            localPointerAggregateTypes[name] = typeName;
                                        }
                        }
                        // A bare primary (one child) has no member: all three checks need one.
                        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
                            postfix != nullptr && postfix->children.size() > 1)
                        {
                            auto* primary = postfix->primaryExpression();
                            auto* base = primary != nullptr ? primary->genericIdentifier() : nullptr;
                            const auto members = getMemberAccesses(postfix);
                            if (base != nullptr && base->Identifier() != nullptr)
                                if (auto pointerType = localPointerAggregateTypes.find(
                                        base->Identifier()->getText());
                                    pointerType != localPointerAggregateTypes.end())
                                {
                                    if (std::any_of(members.begin(), members.end(), [](const auto& member) {
                                            return !member.Called;
                                        }))
                                    {
                                        earlierAggregateUses[pointerType->second].push_back(sourceIndex);
                                        pointerFieldAccessPaths.push_back({ pointerType->second,
                                            std::move(members) });
                                    }
                                }
                            if (base != nullptr && base->Identifier() != nullptr
                                && base->genericTypeParameters() == nullptr
                                && localNames.count(base->Identifier()->getText()) == 0
                                && !members.empty() && members.front().OperatorToken == CFlatParser::Arrow)
                            {
                                const std::string bare = base->Identifier()->getText();
                                const std::string qualified = compilerLLVM->ResolveQualifiedName(bare);
                                auto global = compilerLLVM->GetGlobalVariableNV(qualified);
                                if (global.Storage == nullptr && qualified != bare)
                                    global = compilerLLVM->GetGlobalVariableNV(bare);
                                if (global.Storage != nullptr && global.TypeAndValue.PointerDepth > 0)
                                {
                                    const std::string typeName = compilerLLVM->ResolveTypeAlias(
                                        global.TypeAndValue.TypeName);
                                    auto type = compilerLLVM->dataStructures.find(typeName);
                                    if (type != compilerLLVM->dataStructures.end()
                                        && type->second.StructType != nullptr && type->second.StructType->isOpaque())
                                    {
                                        earlierAggregateUses[typeName].push_back(sourceIndex);
                                        pointerFieldAccessPaths.push_back({ typeName, members });
                                    }
                                }
                            }
                            if (base != nullptr && base->Identifier() != nullptr
                                && base->genericTypeParameters() == nullptr
                                && localNames.count(base->Identifier()->getText()) == 0)
                            {
                                std::string candidate = base->Identifier()->getText();
                                for (auto* member : postfix->memberNameToken())
                                {
                                    candidate += "." + member->getText();
                                    auto global = compilerLLVM->GetGlobalVariableNV(candidate);
                                    if (global.Storage == nullptr) continue;
                                    const std::string typeName = compilerLLVM->ResolveTypeAlias(
                                        global.TypeAndValue.TypeName);
                                    auto type = compilerLLVM->dataStructures.find(typeName);
                                    if (type != compilerLLVM->dataStructures.end()
                                        && type->second.StructType != nullptr && type->second.StructType->isOpaque())
                                        earlierAggregateUses[typeName].push_back(sourceIndex);
                                    break;
                                }
                            }
                        }
                        for (auto it = node->children.rbegin(); it != node->children.rend(); ++it)
                            pending.push_back(*it);
                    }
                };
                LLVMBackend::NamespaceScope scope(Compiler(func), namespaceName);
                recordDeclarationTypes(func->declarationSpecifiers(), namespaceName, sourceIndex);
                scanFunction(func->parameterTypeList());
                scanFunction(func->compoundStatement());
                return;
            }
            if (auto* decl = ext->declaration())
            {
                const size_t sourceIndex = decl->getStart()->getStartIndex();
                LLVMBackend::NamespaceScope scope(Compiler(decl), namespaceName);
                recordDeclarationTypes(decl->declarationSpecifiers(), namespaceName, sourceIndex);
                return;
            }
            if (auto* ifConst = ext->ifConstDeclaration())
                collectIfConstUses(ifConst, namespaceName);
        };
        std::function<void(CFlatParser::ExternalDeclarationContext*, const std::string&)> collectSelectedUses;
        collectSelectedUses = [&](CFlatParser::ExternalDeclarationContext* ext,
                                  const std::string& namespaceName) { collectUses(ext, namespaceName); };
        for (auto* ext : ctx->externalDeclaration()) collectSelectedUses(ext, {});
        struct PreparingAggregateLayoutsScope
        {
            bool& flag;
            bool previous;
            explicit PreparingAggregateLayoutsScope(bool& value) : flag(value), previous(value)
            {
                flag = true;
            }
            ~PreparingAggregateLayoutsScope() { flag = previous; }
        } preparingScope(preparsingAggregateLayouts_);
        auto recordAggregate = [&](const std::string& typeName, CFlatParser::StructDefinitionContext* str,
                                   CFlatParser::ClassDefinitionContext* cls,
                                   const std::string& namespaceName, antlr4::ParserRuleContext* node) {
            auto outer = fileAggregates_.find(namespaceName);
            const std::string root = outer == fileAggregates_.end() ? typeName : outer->second.Root;
            const size_t start = node->getStart()->getStartIndex();
            if (fileAggregates_.count(typeName) == 0) fileNests_[root].push_back(typeName);
            AddFileName(node, typeName.substr(namespaceName.empty() ? 0 : namespaceName.size() + 1), namespaceName);
            fileAggregates_[typeName] = { str, cls, namespaceName, start, root };
            lastLaterNeedStart_ = std::max(lastLaterNeedStart_, start);
        };
        std::function<void(CFlatParser::StructDefinitionContext*, const std::string&)> collectStructDefinition;
        std::function<void(CFlatParser::ClassDefinitionContext*, const std::string&)> collectClassDefinition;
        std::function<void(CFlatParser::ExternalDeclarationContext*, const std::string&)> collectDefinitions;
        std::function<void(CFlatParser::IfConstDeclarationContext*, const std::string&)> collectIfConstDefinitions;
        collectIfConstDefinitions = [&](CFlatParser::IfConstDeclarationContext* ifConst,
                                        const std::string& namespaceName) {
            RequireStackHeadroom(ifConst);
            auto recorded = compilerLLVM->GetSourceOrderedIfConstDecision(ifConst);
            if (!recorded) return;
            const int decision = *recorded;
            auto blocks = ifConst->ifConstBlock();
            if (blocks.empty() || decision < 0) return;
            if (decision == 0 && ifConst->ifConstDeclaration() != nullptr)
            {
                collectIfConstDefinitions(ifConst->ifConstDeclaration(), namespaceName);
                return;
            }
            const size_t index = decision != 0 ? 0 : 1;
            if (index < blocks.size())
                for (auto* child : blocks[index]->externalDeclaration())
                    collectDefinitions(child, namespaceName);
        };
        collectDefinitions = [&](CFlatParser::ExternalDeclarationContext* ext,
                                 const std::string& namespaceName) {
            RequireStackHeadroom(ext);
            if (auto* ns = ext->namespaceDefinition())
            {
                std::string nested;
                for (auto* id : ns->Identifier())
                    nested += (nested.empty() ? "" : ".") + id->getText();
                if (!namespaceName.empty()) nested = namespaceName + "." + nested;
                LLVMBackend::NamespaceScope scope(Compiler(ns), nested);
                for (auto* child : ns->externalDeclaration())
                    collectDefinitions(child, nested);
                return;
            }
            if (auto* str = ext->structDefinition())
                collectStructDefinition(str, namespaceName);
            else if (auto* cls = ext->classDefinition())
                collectClassDefinition(cls, namespaceName);
            else if (auto* iface = ext->interfaceDefinition())
            {
                auto* generic = iface->genericIdentifier();
                if (generic != nullptr && generic->Identifier() != nullptr)
                {
                    const std::string typeName = namespaceName.empty()
                        ? generic->Identifier()->getText()
                        : namespaceName + "." + generic->Identifier()->getText();
                    fileInterfaces_[typeName] = { iface, namespaceName };
                    // A template only registers: a use further up must know that the name is an interface.
                    if (generic->genericTypeParameters() != nullptr) PreparseFileInterface(typeName);
                    AddFileName(iface, generic->Identifier()->getText(), namespaceName);
                }
            }
            if (auto* func = ext->functionDefinition(); func != nullptr && func->directDeclarator() != nullptr)
            {
                AddFileName(func, getDirectDeclName(func->directDeclarator()), namespaceName);
                if (NamesAheadSignature(func)) lastLaterNeedStart_ = std::max(lastLaterNeedStart_, fileNames_.back().Start);
            }
            else if (auto* op = ext->functionDefinition(); op != nullptr && NamesAheadSignature(op))
            {
                aheadOperators_.emplace_back(op, namespaceName);
                lastLaterNeedStart_ = std::max(lastLaterNeedStart_, op->getStart()->getStartIndex());
            }
            if (auto* alias = ext->usingDeclaration(); alias != nullptr && alias->Identifier() != nullptr)
                AddFileName(alias, alias->Identifier()->getText(), namespaceName);
            if (auto* global = ext->declaration(); global != nullptr && global->initDeclaratorList() != nullptr)
                for (auto* init : global->initDeclaratorList()->initDeclarator())
                    if (init->declarator() != nullptr && init->declarator()->directDeclarator() != nullptr)
                    {
                        const std::string name = getDirectDeclName(init->declarator()->directDeclarator());
                        AddFileName(global, name, namespaceName);
                        RecordSizeofConst(global, init, namespaceName.empty() ? name : namespaceName + "." + name,
                                          namespaceName);
                    }
            if (auto* ifConst = ext->ifConstDeclaration())
                collectIfConstDefinitions(ifConst, namespaceName);
        };
        collectStructDefinition = [&](CFlatParser::StructDefinitionContext* str,
                                      const std::string& namespaceName) {
            RequireStackHeadroom(str);
            const std::string typeName = namespaceName.empty()
                ? str->directDeclarator()->getText()
                : namespaceName + "." + str->directDeclarator()->getText();
            recordAggregate(typeName, str, nullptr, namespaceName, str);
            if (str->genericTypeParameters() == nullptr)
            {
                for (auto* member : str->aggregateMember())
                {
                    if (member->ifConstMember() != nullptr) continue;
                    if (auto* nested = member->structDefinition()) collectStructDefinition(nested, typeName);
                    if (auto* nested = member->classDefinition()) collectClassDefinition(nested, typeName);
                }
            }
        };
        collectClassDefinition = [&](CFlatParser::ClassDefinitionContext* cls,
                                     const std::string& namespaceName) {
            RequireStackHeadroom(cls);
            const std::string typeName = namespaceName.empty()
                ? cls->directDeclarator()->getText()
                : namespaceName + "." + cls->directDeclarator()->getText();
            recordAggregate(typeName, nullptr, cls, namespaceName, cls);
            if (cls->genericTypeParameters() == nullptr)
            {
                for (auto* member : cls->aggregateMember())
                {
                    if (member->ifConstMember() != nullptr) continue;
                    if (auto* nested = member->structDefinition()) collectStructDefinition(nested, typeName);
                    if (auto* nested = member->classDefinition()) collectClassDefinition(nested, typeName);
                }
            }
        };
        for (auto* ext : ctx->externalDeclaration())
            collectDefinitions(ext, {});
        CollectFileImplementers();

        // A shared static is a global of its type, created with its owner: parse a later type first.
        // The scan already decided every member; an if const condition cannot be evaluated here.
        auto recordStaticMemberTypes = [&](auto* owner, const auto& definition) {
            if (owner == nullptr || owner->genericTypeParameters() != nullptr) return;
            LLVMBackend::NamespaceScope scope(Compiler(owner), definition.Namespace);
            const auto& decisions = compilerLLVM->sharedStaticDecisions_;
            std::vector<CFlatParser::AggregateMemberContext*> pending(owner->aggregateMember());
            while (!pending.empty())
            {
                auto* member = pending.back();
                pending.pop_back();
                for (auto* ifConst = member->ifConstMember(); ifConst != nullptr; ifConst = ifConst->ifConstMember())
                    for (auto* block : ifConst->ifConstMemberBlock())
                        for (auto* child : block->aggregateMember())
                            pending.push_back(child);
                auto* decl = member->declaration();
                auto found = decisions.lower_bound({ decl, std::string{} });
                if (found != decisions.end() && found->first.first == decl
                    && found->second == static_cast<int>(SharedStaticDecision::Shared))
                    recordDeclarationTypes(decl->declarationSpecifiers(), definition.Namespace, definition.SourceIndex);
            }
        };
        for (const auto& [typeName, definition] : fileAggregates_)
        {
            recordStaticMemberTypes(definition.Struct, definition);
            recordStaticMemberTypes(definition.Class, definition);
        }

        for (const auto& typeName : genericTemplateUses)
            RegisterFileTemplate(typeName);

        for (const auto& [typeName, uses] : earlierAggregateUses)
        {
            auto definition = fileAggregates_.find(typeName);
            if (definition != fileAggregates_.end()
                && std::any_of(uses.begin(), uses.end(), [&](size_t useIndex) {
                    return useIndex < definition->second.SourceIndex;
                }))
            {
                // Its array sizes may be constants the walk has not reached: measure those first.
                std::unordered_map<std::string, int> state;
                if (!sizeofConsts_.empty()) LayoutReady(typeName, 0, {}, state);
                CompleteAggregateLayout(typeName);
            }
        }
        for (const auto& path : pointerFieldAccessPaths)
        {
            std::string currentType = compilerLLVM->ResolveTypeAlias(path.RootType);
            for (size_t i = 0; i < path.Members.size(); ++i)
            {
                const auto& access = path.Members[i];
                if (access.Called) break;
                auto owner = compilerLLVM->dataStructures.find(currentType);
                if (owner == compilerLLVM->dataStructures.end()
                    || owner->second.StructType == nullptr || owner->second.StructType->isOpaque())
                    break;
                auto field = std::find_if(owner->second.StructFields.begin(),
                    owner->second.StructFields.end(), [&](const auto& candidate) {
                        return candidate.VariableName == access.Name;
                    });
                if (field == owner->second.StructFields.end() || i + 1 == path.Members.size())
                    break;
                const auto& next = path.Members[i + 1];
                if (next.Called) break;
                const int pointerDepth = field->ValuePointerDepth();
                if (next.OperatorToken == CFlatParser::Arrow)
                {
                    if (pointerDepth != 1) break;
                    currentType = compilerLLVM->ResolveTypeAlias(field->TypeName);
                    CompleteAggregateLayout(currentType);
                }
                else
                {
                    if (pointerDepth != 0) break;
                    currentType = compilerLLVM->ResolveTypeAlias(field->TypeName);
                    CompleteAggregateLayout(currentType);
                }
            }
        }
        for (const auto& typeName : deferredAggregateTypes)
            CompleteAggregateLayout(typeName);
}

void MainListener::PrepareDeferredFunctionDefinitions(
    const std::vector<CFlatParser::FunctionDefinitionContext*>& functions)
{
        for (auto* func : functions)
        {
            const auto& localEnums = FunctionLocalEnumNames(func);
            ScanAndQueueGenericTypeUses(func->declarationSpecifiers(), true, &localEnums);
            if (func->parameterTypeList() != nullptr)
                ScanAndQueueGenericTypeUses(func->parameterTypeList(), true, &localEnums);
        }
        ProcessPendingInstantiations();
}

static bool AggregateMembersNeedInPlace(const std::vector<CFlatParser::AggregateMemberContext*>& members,
                                       const std::string& baseName);

static bool IfConstMemberNeedsInPlace(CFlatParser::IfConstMemberContext* ifConst, const std::string& baseName)
{
        for (auto* block : ifConst->ifConstMemberBlock())
            if (AggregateMembersNeedInPlace(block->aggregateMember(), baseName)) return true;
        auto* elseIf = ifConst->ifConstMember();
        return elseIf != nullptr && IfConstMemberNeedsInPlace(elseIf, baseName);
}

static bool AggregateMembersNeedInPlace(const std::vector<CFlatParser::AggregateMemberContext*>& members,
                                       const std::string& baseName)
{
        for (auto* member : members)
        {
            if (member->destructorDefinition() != nullptr) return true;
            if (auto* func = member->functionDefinition(); func != nullptr)
            {
                if (!FunctionDeclaresReturnType(func) && getFunctionName(func) == baseName) return true;
                continue;
            }
            if (auto* ifConst = member->ifConstMember(); ifConst != nullptr)
            {
                if (IfConstMemberNeedsInPlace(ifConst, baseName)) return true;
                continue;
            }
            if (member->structDefinition() == nullptr && member->classDefinition() == nullptr
                && SubtreeTakesAddress(member))
                return true;
        }
        return false;
}

bool TemplateStructNeedsInPlace(CFlatParser::StructDefinitionContext* ctx)
{
        if (ctx == nullptr || IsGeneratedCppStruct(ctx)) return false;
        return AggregateMembersNeedInPlace(ctx->aggregateMember(), ctx->directDeclarator()->getText());
}

static bool AggregateTakesSharedStatics(antlr4::ParserRuleContext* owner);

// True when every ancestor of `owner` is file scope, a namespace, a file-scope `if const`, or an
// enclosing struct/class that itself takes shared statics (a nested struct's storage is a file-scope
// global too). A local aggregate never qualifies.
static bool IsAtFileScope(antlr4::tree::ParseTree* owner)
{
        for (auto* up = owner->parent; up != nullptr; up = up->parent)
        {
            if (RuleAs<CFlatParser::AggregateMemberContext>(up) != nullptr) continue;
            if (auto* outerStruct = RuleAs<CFlatParser::StructDefinitionContext>(up))
            {
                if (!AggregateTakesSharedStatics(outerStruct)) return false;
                continue;
            }
            if (auto* outerClass = RuleAs<CFlatParser::ClassDefinitionContext>(up))
            {
                if (!AggregateTakesSharedStatics(outerClass)) return false;
                continue;
            }
            if (RuleAs<CFlatParser::ExternalDeclarationContext>(up) == nullptr
                && RuleAs<CFlatParser::TranslationUnitContext>(up) == nullptr
                && RuleAs<CFlatParser::NamespaceDefinitionContext>(up) == nullptr
                && RuleAs<CFlatParser::IfConstDeclarationContext>(up) == nullptr
                && RuleAs<CFlatParser::IfConstBlockContext>(up) == nullptr
                && RuleAs<CFlatParser::ExpectErrorDeclarationContext>(up) == nullptr
                && RuleAs<CFlatParser::CompilationUnitContext>(up) == nullptr)
                return false;
        }
        return true;
}

// [cpp] and winrt aggregates keep master's per-instance fields (open question). A generic owner's
// statics are decided per instantiation: each `Box<T>` instance owns its own storage.
static bool AggregateTakesSharedStatics(antlr4::ParserRuleContext* owner)
{
        if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(owner))
            return !IsGeneratedCppStruct(structure) && IsAtFileScope(owner);
        if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(owner))
        {
            const auto annotations = ExtractAnnotations(classDefinition->annotationList());
            return IsAtFileScope(owner)
                && std::none_of(annotations.begin(), annotations.end(),
                    [](const auto& ann) { return ann.Name == "winrt"; });
        }
        return false;
}

// Everything below reads only the parse tree, the file-scope source index, imports and pre-registered
// facts, so a static member's decision is the same in whichever pass first asks for it.
namespace
{
// The written shape of one member or global declaration.
struct StaticTypeFacts
{
    bool Static = false;
    bool ThreadLocal = false;
    bool Const = false;          // 'const' written anywhere before the declarator
    bool ConstObject = false;
    bool Simd = false;
    bool Bool = false;
    bool Floating = false;
    bool Integer = false;
    bool Alias = false;          // 'alias' borrow
    bool Unique = false;
    bool Pointer = false;
    bool View = false;
    bool FixedArray = false;
    bool FunctionPointer = false;
    bool Closure = false;        // a 'Lambda<>' field owns its captures
    bool Opaque = false;         // a spelling this walk cannot prove anything about
    std::string Name;            // nominal type name; empty for a keyword primitive
    CFlatParser::GenericTypeParametersContext* Arguments = nullptr;   // 'Box<int>' as written
    std::string Keyword;   // a type spelled with keywords, which leaves Name empty
};

void ReadStaticTypeSpecifier(CFlatParser::TypeSpecifierContext* type, StaticTypeFacts& facts)
{
    if (auto* function = type->functionPointerSpecifier())
    {
        facts.FunctionPointer = true;
        facts.Closure = function->Function() == nullptr;
    }
    else if (type->structClassUnion() != nullptr || type->tupleTypeSpecifier() != nullptr
        || type->memberTypeSpecifier() != nullptr || type->typeName() != nullptr)
        facts.Opaque = true;
    else if (auto* identifier = type->genericIdentifier())
    {
        if (identifier->Identifier() != nullptr) facts.Name = identifier->Identifier()->getText();
        else facts.Opaque = true;
        facts.Arguments = identifier->genericTypeParameters();
    }
    else if (auto* qualified = type->qualifiedGenericIdentifier())
    {
        if (qualified->Identifier() != nullptr) facts.Name = qualified->Identifier()->getText();
        for (auto* member : qualified->memberNameToken()) facts.Name += "." + member->getText();
        facts.Arguments = qualified->genericTypeParameters();
    }
    else if (auto* root = type->rootQualifiedTypeName())
        for (auto* id : root->Identifier())
            facts.Name += (facts.Name.empty() ? "" : ".") + id->getText();
    else if (type->simdTypeSpecifier() != nullptr) facts.Simd = true;
    else if (type->getStart() != nullptr)
    {
        const std::string word = type->getStart()->getText();
        facts.Keyword += (facts.Keyword.empty() ? "" : " ") + word;
        if (word == "string") facts.Name = word;
        else if (word == "bool") facts.Bool = true;
        else if (word == "float" || word == "double") facts.Floating = true;
        else facts.Integer = word != "auto" && word != "void" && word != "va_list" && word != "move";
    }
}

StaticTypeFacts ReadStaticTypeFacts(CFlatParser::DeclarationSpecifiersContext* specifiers)
{
    StaticTypeFacts facts;
    if (specifiers == nullptr) return facts;
    bool isConst = false, constPointer = false;
    for (auto* spec : specifiers->declarationSpecifier())
    {
        if (auto* storage = spec->storageClassSpecifier())
        {
            const std::string text = storage->getStart()->getText();
            if (text == "static") facts.Static = true;
            else if (storage->ThreadLocal() != nullptr) facts.ThreadLocal = true;
        }
        if (spec->typeQualifier() != nullptr) isConst = true;
        auto* type = spec->typeSpecifier();
        if (type == nullptr) continue;
        if (auto* identifier = type->genericIdentifier();
            identifier != nullptr && identifier->genericTypeParameters() == nullptr
            && identifier->Identifier() != nullptr && spec->pointer() == nullptr)
        {
            const std::string word = identifier->Identifier()->getText();
            if (word == "unique") { facts.Unique = true; continue; }
            if (word == "alias") { facts.Alias = true; continue; }
        }
        ReadStaticTypeSpecifier(type, facts);
        if (auto* pointer = spec->pointer())
        {
            facts.Pointer = true;
            constPointer = pointer->getStop() != nullptr && pointer->getStop()->getText() == "const";
        }
        if (spec->Question() != nullptr) facts.Pointer = true;
        if (IsArrayViewArg(spec)) facts.View = true;
        else if (spec->arrayTypeSuffix() != nullptr) facts.FixedArray = true;
    }
    facts.Const = isConst;
    facts.ConstObject = isConst && (!facts.Pointer || constPointer);
    return facts;
}

LLVMBackend::StaticSourceIndex& SourceIndexOf(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
    antlr4::tree::ParseTree* root = node;
    while (root->parent != nullptr && RuleAs<CFlatParser::TranslationUnitContext>(root) == nullptr)
        root = root->parent;
    auto [found, inserted] = compiler->staticSourceIndexes_.try_emplace(root);
    LLVMBackend::StaticSourceIndex& index = found->second;
    auto* unit = RuleAs<CFlatParser::TranslationUnitContext>(root);
    if (!inserted || unit == nullptr) return index;

    auto qualify = [](const std::string& scope, const std::string& name) {
        return scope.empty() ? name : scope + "." + name;
    };
    auto addAggregate = [&](auto&& self, auto* aggregate, const std::string& scope) -> void {
        const std::string name = qualify(scope, aggregate->directDeclarator()->getText());
        index.Aggregates.try_emplace(name, aggregate);
        for (auto* member : aggregate->aggregateMember())
        {
            if (auto* nested = member->structDefinition()) self(self, nested, name);
            if (auto* nested = member->classDefinition()) self(self, nested, name);
        }
    };
    std::function<void(CFlatParser::ExternalDeclarationContext*, const std::string&)> visit;
    std::function<void(CFlatParser::IfConstDeclarationContext*, const std::string&)> visitIfConst;
    visitIfConst = [&](CFlatParser::IfConstDeclarationContext* ifConst, const std::string& scope) {
        const auto decision = compiler->GetSourceOrderedIfConstDecision(ifConst);
        const auto blocks = ifConst->ifConstBlock();
        for (size_t i = 0; i < blocks.size(); ++i)
            if (!decision || (*decision >= 0 && i == (*decision != 0 ? 0u : 1u)))
                for (auto* child : blocks[i]->externalDeclaration()) visit(child, scope);
        if ((!decision || *decision == 0) && ifConst->ifConstDeclaration() != nullptr)
            visitIfConst(ifConst->ifConstDeclaration(), scope);
    };
    visit = [&](CFlatParser::ExternalDeclarationContext* ext, const std::string& scope) {
        if (StackBytesRemaining() < kMinStackHeadroomBytes)
            MainListener::LogErrorContext(compiler, ext,
                "expression or statement is nested too deeply; split it into named temporaries",
                compiler->GetSourceFilePath());
        if (auto* ns = ext->namespaceDefinition())
        {
            std::string nested = scope;
            for (auto* id : ns->Identifier()) nested = qualify(nested, id->getText());
            for (auto* child : ns->externalDeclaration()) visit(child, nested);
        }
        else if (auto* ifConst = ext->ifConstDeclaration()) visitIfConst(ifConst, scope);
        else if (auto* expected = ext->expectErrorDeclaration())
            for (auto* child : expected->externalDeclaration()) visit(child, scope);
        else if (auto* structure = ext->structDefinition()) addAggregate(addAggregate, structure, scope);
        else if (auto* classDefinition = ext->classDefinition()) addAggregate(addAggregate, classDefinition, scope);
        else if (auto* interface_ = ext->interfaceDefinition())
        {
            if (auto* name = interface_->genericIdentifier(); name != nullptr && name->Identifier() != nullptr)
                index.Interfaces.try_emplace(qualify(scope, name->Identifier()->getText()), interface_);
        }
        else if (auto* func = ext->functionDefinition())
        {
            index.Functions.insert(qualify(scope, getFunctionName(func)));
            index.FunctionReturns[qualify(scope, getFunctionName(func))].push_back(func->declarationSpecifiers());
        }
        else if (auto* decl = ext->declaration(); decl != nullptr && decl->initDeclaratorList() != nullptr)
            for (auto* item : decl->initDeclaratorList()->initDeclarator())
            {
                auto* declarator = item->declarator();
                if (declarator == nullptr || declarator->directDeclarator() == nullptr) continue;
                const std::string name = getDirectDeclName(declarator->directDeclarator());
                if (declarator->LeftParen() != nullptr)
                {
                    index.Functions.insert(qualify(scope, name));
                    index.FunctionReturns[qualify(scope, name)].push_back(decl->declarationSpecifiers());
                }
                else index.Globals.try_emplace(qualify(scope, name), LLVMBackend::StaticSourceGlobal{ decl, item, scope });
            }
    };
    for (auto* ext : unit->externalDeclaration()) visit(ext, {});
    return index;
}

// The plain name a cast or sizeof type position spells: with no `*`, `[]`, qualifier or generic arguments
// it may as well be a value (`(v) * x`). Empty for every other spelling.
static std::string BareTypeName(antlr4::tree::ParseTree* node)
{
    CFlatParser::TypeSpecifierContext* spec = nullptr;
    if (auto* cast = RuleAs<CFlatParser::CastTypeNameContext>(node))
    {
        if (cast->typeQualifier() == nullptr && cast->abstractDeclarator() == nullptr && cast->typeSpecifier().size() == 1)
            spec = cast->typeSpecifier(0);
    }
    else if (auto* type = RuleAs<CFlatParser::TypeNameContext>(node))
    {
        auto* list = type->specifierQualifierList();
        if (type->abstractDeclarator() == nullptr && list != nullptr && list->typeQualifier() == nullptr
            && list->typeSpecifier().size() == 1)
            spec = list->typeSpecifier(0);
    }
    if (spec == nullptr) return {};
    if (auto* generic = spec->genericIdentifier(); generic != nullptr && generic->genericTypeParameters() == nullptr)
        return generic->getText();
    if (auto* qualified = spec->qualifiedGenericIdentifier();
        qualified != nullptr && qualified->genericTypeParameters() == nullptr)
        return qualified->getText();
    return {};
}

// `scope` and each enclosing scope of it, innermost first, joined to `name`.
template <typename Map>
auto FindInScopes(Map& map, std::string scope, const std::string& name) -> decltype(map.find(name))
{
    while (true)
    {
        if (auto found = map.find(scope.empty() ? name : scope + "." + name); found != map.end())
            return found;
        if (scope.empty()) return map.end();
        const auto dot = scope.rfind('.');
        scope.resize(dot == std::string::npos ? 0 : dot);
    }
}

// The shapes the file-scope-global path is known to build. Anything else is Unproven and keeps the
// per-instance field, so a new form must be added here (with a value leg) before it is shared.
enum class StaticShape { Unproven, Integer, Bool, Floating, Pointer, Simd, Interface, Aggregate, CRecord };

// Which constant forms a destination admits: a scalar member all of them, the others only what folds there.
struct StaticConstantForms
{
    bool Names = true;       // const globals, earlier const statics, sizeof / countof / offsetof, casts, ?:
    bool FloatNames = true;  // a const floating global by name
    bool Enumerators = true;
    bool Logical = true;     // && and ||
};

// Proves that a static member's initializer builds the same value as a file-scope global.
struct StaticGlobalProof
{
    LLVMBackend* compiler;
    LLVMBackend::StaticSourceIndex& index;
    const std::string scope;                    // the owner, or the global's namespace
    const size_t position;                      // names must be declared before this source index
    const std::vector<CFlatParser::DeclarationContext*>* members = nullptr;   // the owner's
    CFlatParser::DeclarationContext* current = nullptr;
    std::function<bool(CFlatParser::DeclarationContext*)> isShared{};
    std::vector<LLVMBackend::StaticSourceGlobal*>* pending = nullptr;   // see ProveConst
    size_t* nesting = nullptr;   // deepest aggregate named so far, for the type that holds it
    const std::unordered_map<std::string, std::string>* values = nullptr;   // a generic instance's value arguments
    static constexpr size_t kMaxNesting = 32;   // what the constant fold of a default is sure to reach

    static bool IsScalar(StaticShape shape)
    {
        return shape == StaticShape::Integer || shape == StaticShape::Bool || shape == StaticShape::Floating;
    }

    // The shape of one value of the type; a fixed array's is its element's.
    StaticShape Shape(const StaticTypeFacts& facts) const
    {
        if (facts.Alias || facts.Unique || facts.View || facts.FunctionPointer) return StaticShape::Unproven;
        if (facts.Pointer) return StaticShape::Pointer;
        if (facts.Opaque) return StaticShape::Unproven;
        if (facts.Simd) return StaticShape::Simd;
        if (facts.Name.empty())
            return facts.Floating ? StaticShape::Floating : facts.Bool ? StaticShape::Bool
                : facts.Integer ? StaticShape::Integer : StaticShape::Unproven;
        // `uint` is u32 (CanonicalPrimitiveTypeName); IsPrimitiveTypeName does not list it.
        const std::string resolved = CanonicalPrimitiveTypeName(compiler->ResolveTypeAlias(facts.Name));
        if (auto found = FindInScopes(index.Aggregates, scope, resolved); found != index.Aggregates.end())
            return IsFoldableAggregate(found->second, found->first) ? StaticShape::Aggregate : StaticShape::Unproven;
        if (resolved.ends_with("*")) return StaticShape::Pointer;
        if (LLVMBackend::IsPrimitiveTypeName(resolved))
        {
            const LLVMBackend::TypeAndValue type{ .TypeName = resolved };
            return resolved == "void" ? StaticShape::Unproven : resolved == "bool" ? StaticShape::Bool
                : type.IsFloatingPoint() >= 0 ? StaticShape::Floating : StaticShape::Integer;
        }
        for (std::string outer = scope;;)
        {
            const std::string candidate = outer.empty() ? resolved : outer + "." + resolved;
            if (!compiler->ResolveEnumTypeName(candidate).empty()) return StaticShape::Integer;
            if (compiler->IsInterfaceType(candidate)) return StaticShape::Interface;
            if (compiler->IsCRecord(candidate)) return StaticShape::CRecord;
            if (outer.empty()) return StaticShape::Unproven;
            const auto dot = outer.rfind('.');
            outer.resize(dot == std::string::npos ? 0 : dot);
        }
    }

    // Default construction folds: no written constructor and only literal or empty field defaults.
    bool IsFoldableAggregate(antlr4::ParserRuleContext* definition, const std::string& name) const
    {
        auto [memo, inserted] = index.FoldableAggregates.try_emplace(definition, 0);
        size_t depth = memo->second;
        if (inserted)
        {
            size_t inside = 0;
            bool foldable = false;
            if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(definition))
                foldable = HasFoldableMembers(structure, name, inside);
            else if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(definition))
                foldable = HasFoldableMembers(classDefinition, name, inside);
            depth = foldable && inside < kMaxNesting ? inside + 1 : 0;
            index.FoldableAggregates[definition] = depth;
        }
        if (nesting != nullptr) *nesting = std::max(*nesting, depth);
        return depth != 0;
    }

    template <typename TCtx>
    bool HasFoldableMembers(TCtx* aggregate, const std::string& name, size_t& inside) const
    {
        // A file-scope function of the type's name is a constructor too.
        if (aggregate->genericTypeParameters() != nullptr || aggregate->annotationList() != nullptr
            || index.Functions.count(name) != 0)
            return false;
        const StaticGlobalProof inner{ compiler, index, name, position, nullptr, nullptr, {}, nullptr, &inside };
        const std::string constructor = aggregate->directDeclarator()->getText();
        for (auto* member : aggregate->aggregateMember())
        {
            if (auto* function = member->functionDefinition())
            {
                if (getFunctionName(function) == constructor) return false;
            }
            else if (auto* decl = member->declaration())
            {
                if (!inner.IsFoldableField(decl)) return false;
            }
            else if (member->usingDeclaration() == nullptr && member->structDefinition() == nullptr
                && member->classDefinition() == nullptr)
                return false;
        }
        return true;
    }

    bool IsFoldableField(CFlatParser::DeclarationContext* decl) const
    {
        const auto facts = ReadStaticTypeFacts(decl->declarationSpecifiers());
        const StaticShape shape = Shape(facts);
        auto* list = decl->initDeclaratorList();
        if (list == nullptr || facts.ThreadLocal || shape == StaticShape::Unproven || shape == StaticShape::CRecord
            || (facts.FixedArray && FixedArrayRank(decl) != 1))
            return false;
        for (auto* item : list->initDeclarator())
        {
            auto* direct = item->declarator() != nullptr ? item->declarator()->directDeclarator() : nullptr;
            auto* initializer = item->initializer();
            if (direct == nullptr || direct->assignmentExpression() != nullptr || item->LeftBrace() != nullptr
                || (initializer == nullptr && facts.Const))
                return false;
            if (initializer == nullptr || initializer->Default() != nullptr) continue;
            auto* value = initializer->assignmentExpression();
            if (value == nullptr || facts.FixedArray) return false;
            const StaticConstantForms literals{ false, false, false, false };
            if (IsScalar(shape) ? !Scalar(value, shape, literals)
                    : shape == StaticShape::Pointer ? !IsNullOrString(value)
                    : shape != StaticShape::Interface || !IsNull(value))
                return false;
        }
        return true;
    }

    static size_t FixedArrayRank(CFlatParser::DeclarationContext* decl)
    {
        size_t rank = 0;
        for (auto* spec : decl->declarationSpecifiers()->declarationSpecifier())
            if (auto* suffix = spec->arrayTypeSuffix())
                if (auto* dimensions = suffix->arrayDimSpec()) rank += dimensions->LeftBracket().size();
        return rank;
    }

    // The one primary expression `tree` spells, through parentheses and single-child rules.
    static CFlatParser::PrimaryExpressionContext* SolePrimary(antlr4::tree::ParseTree* tree)
    {
        while (tree != nullptr)
        {
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(tree))
            {
                if (primary->children.size() != 3 || primary->expression() == nullptr) return primary;
                tree = primary->expression();
            }
            else if (tree->children.size() == 1) tree = tree->children.front();
            else return nullptr;
        }
        return nullptr;
    }
    static bool IsNull(antlr4::tree::ParseTree* tree)
    {
        auto* primary = SolePrimary(tree);
        return primary != nullptr && primary->NullPtrConstant() != nullptr;
    }
    static bool IsString(antlr4::tree::ParseTree* tree)
    {
        auto* primary = SolePrimary(tree);
        return primary != nullptr && !primary->StringLiteral().empty();
    }
    static bool IsNullOrString(antlr4::tree::ParseTree* tree)
    {
        auto* primary = SolePrimary(tree);
        return primary != nullptr && (primary->NullPtrConstant() != nullptr || !primary->StringLiteral().empty());
    }

    enum class NameUse { Scalar, Address, Pointer };

    // The owner's declaration of `name`, or null.
    CFlatParser::DeclarationContext* OwnMember(const std::string& name) const
    {
        if (members != nullptr)
            for (auto* decl : *members)
                if (auto* list = decl->initDeclaratorList())
                    for (auto* item : list->initDeclarator())
                        if (item->declarator() != nullptr && item->declarator()->directDeclarator() != nullptr
                            && getDirectDeclName(item->declarator()->directDeclarator()) == name)
                            return decl;
        return nullptr;
    }

    // The owner's method of this name hides every outer one from a member's initializer.
    bool OwnMethod(const std::string& name) const
    {
        auto found = index.Aggregates.find(scope);
        if (members == nullptr || found == index.Aggregates.end()) return false;
        auto declares = [&](auto* aggregate) {
            const auto all = aggregate->aggregateMember();
            return std::any_of(all.begin(), all.end(), [&](auto* member) {
                return member->functionDefinition() != nullptr && getFunctionName(member->functionDefinition()) == name; });
        };
        if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(found->second)) return declares(structure);
        auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(found->second);
        return classDefinition != nullptr && declares(classDefinition);
    }

    // A const global counts only when its own initializer is proven. The names an initializer uses are
    // proven first from a work list: a generated chain of globals is too long for one stack frame per link.
    bool ProveConst(LLVMBackend::StaticSourceGlobal& global) const
    {
        if (global.ProvenConst) return *global.ProvenConst;
        if (pending != nullptr)
        {
            pending->push_back(&global);
            return false;
        }
        std::vector<LLVMBackend::StaticSourceGlobal*> work{ &global };
        while (!work.empty())
        {
            auto* next = work.back();
            const size_t before = work.size();
            auto* decl = static_cast<CFlatParser::DeclarationContext*>(next->Declaration);
            const StaticGlobalProof inner{ compiler, index, next->Namespace, decl->getStart()->getStartIndex(),
                nullptr, nullptr, {}, &work };
            const auto facts = ReadStaticTypeFacts(decl->declarationSpecifiers());
            const bool proven = inner.Builds(facts, inner.Shape(facts),
                static_cast<CFlatParser::InitDeclaratorContext*>(next->Item));
            if (work.size() != before) continue;
            next->ProvenConst = proven;
            work.pop_back();
        }
        return *global.ProvenConst;
    }

    // Whether a name, or a dotted path, is proven: as a scalar constant, as the operand of '&', or as a
    // pointer value (a fixed array, or a const pointer unless `arraysOnly`).
    bool Name(const std::vector<std::string>& path, NameUse use, const StaticConstantForms& forms,
        bool arraysOnly = false) const
    {
        // A generic instance's value parameter is a compile-time constant of that instance.
        if (use == NameUse::Scalar && path.size() == 1 && values != nullptr && values->contains(path[0]))
            return forms.Names;
        auto admits = [&](const StaticTypeFacts& facts, bool cStyleArray, auto&& constantValue) {
            if (use == NameUse::Address) return true;
            if (cStyleArray || (facts.FixedArray && !facts.View)) return use == NameUse::Pointer;
            const StaticShape shape = Shape(facts);
            if (use == NameUse::Pointer ? arraysOnly || shape != StaticShape::Pointer : !IsScalar(shape)) return false;
            return facts.ConstObject && (forms.FloatNames || shape != StaticShape::Floating) && constantValue();
        };
        std::string qualifier;
        for (size_t i = 0; i + 1 < path.size(); ++i) qualifier += (i == 0 ? "" : ".") + path[i];
        if (members != nullptr && (qualifier.empty() || qualifier == scope || scope.ends_with("." + qualifier)))
            if (auto* decl = OwnMember(path.back()))
            {
                const auto facts = ReadStaticTypeFacts(decl->declarationSpecifiers());
                return facts.Static && decl->getStart()->getStartIndex() < current->getStart()->getStartIndex()
                    && isShared(decl) && admits(facts, false, [] { return true; });
            }
        if (path.size() == 1 && OwnMethod(path[0])) return false;
        const std::string spelled = qualifier.empty() ? path.back() : qualifier + "." + path.back();
        if (auto found = FindInScopes(index.Globals, scope, spelled); found != index.Globals.end())
        {
            LLVMBackend::StaticSourceGlobal& global = found->second;
            auto* decl = static_cast<CFlatParser::DeclarationContext*>(global.Declaration);
            if (decl->getStart()->getStartIndex() >= position) return false;
            const auto facts = ReadStaticTypeFacts(decl->declarationSpecifiers());
            auto* item = static_cast<CFlatParser::InitDeclaratorContext*>(global.Item);
            return !facts.ThreadLocal
                && admits(facts, item->declarator()->directDeclarator()->assignmentExpression() != nullptr,
                    [&] { return ProveConst(global); });
        }
        // Not this file's: an imported global or an enumerator. A C macro is not known yet and is not proven.
        auto global = compiler->GetGlobalVariableNV(compiler->ResolveQualifiedName(spelled));
        if (global.Storage == nullptr) global = compiler->GetGlobalVariableNV(spelled);
        if (auto* variable = llvm::dyn_cast_or_null<llvm::GlobalVariable>(global.Storage))
        {
            if (variable->isThreadLocal()) return false;
            if (compiler->IsEnumMemberStorage(variable)) return use == NameUse::Scalar && forms.Enumerators;
            if (use == NameUse::Address) return true;
            auto* type = variable->getValueType();
            if (type->isArrayTy()) return use == NameUse::Pointer;
            if (!global.TypeAndValue.IsConstObject() || LLVMBackend::GlobalConstantValue(variable) == nullptr)
                return false;
            return use == NameUse::Pointer ? !arraysOnly && type->isPointerTy()
                : type->isIntegerTy() || (type->isFloatingPointTy() && forms.FloatNames);
        }
        return false;
    }

    // The dotted path a postfix expression spells, or empty when it calls, subscripts or steps.
    static std::vector<std::string> Path(CFlatParser::PostfixExpressionContext* postfix)
    {
        auto* primary = postfix->primaryExpression();
        if (primary == nullptr || primary->children.size() != 1 || primary->genericIdentifier() == nullptr
            || primary->genericIdentifier()->genericTypeParameters() != nullptr
            || primary->genericIdentifier()->Identifier() == nullptr)
            return {};
        std::vector<std::string> path{ primary->genericIdentifier()->Identifier()->getText() };
        for (size_t i = 1; i < postfix->children.size(); i += 2)
        {
            auto* dot = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
            auto* member = i + 1 < postfix->children.size()
                ? RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i + 1]) : nullptr;
            if (dot == nullptr || dot->getSymbol()->getType() != CFlatParser::Dot || member == nullptr)
                return {};
            path.push_back(member->getText());
        }
        return path;
    }
    static std::vector<std::string> SolePath(antlr4::tree::ParseTree* tree)
    {
        while (tree != nullptr)
        {
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(tree);
                postfix != nullptr && postfix->children.size() > 1)
                return Path(postfix);
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(tree))
            {
                if (primary->children.size() == 3 && primary->expression() != nullptr) tree = primary->expression();
                else if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(primary->parent);
                    postfix != nullptr && postfix->children.size() == 1)
                    return Path(postfix);
                else return {};
            }
            else if (tree->children.size() == 1) tree = tree->children.front();
            else return {};
        }
        return {};
    }

    // True when an operand names a member of the owner, which file scope cannot see.
    bool NamesOwnMember(antlr4::tree::ParseTree* tree) const
    {
        if (auto* terminal = dynamic_cast<antlr4::tree::TerminalNode*>(tree))
            return terminal->getSymbol()->getType() == CFlatParser::Identifier
                && OwnMember(terminal->getText()) != nullptr;
        return std::any_of(tree->children.begin(), tree->children.end(),
            [&](auto* child) { return NamesOwnMember(child); });
    }

    // `offsetof(T, f)` and `countof(array)`: builtins unless the file declares the name.
    bool BuiltinCall(CFlatParser::PostfixExpressionContext* postfix) const
    {
        auto* primary = postfix->primaryExpression();
        if (primary == nullptr || primary->genericIdentifier() == nullptr
            || primary->genericIdentifier()->Identifier() == nullptr || postfix->children.size() != 4
            || postfix->argumentExpressionList().size() != 1)
            return false;
        const std::string name = primary->genericIdentifier()->Identifier()->getText();
        if ((name != "offsetof" && name != "countof")
            || FindInScopes(index.Functions, scope, name) != index.Functions.end()
            || FindInScopes(index.Globals, scope, name) != index.Globals.end())
            return false;
        const auto arguments = postfix->argumentExpressionList(0)->argumentNamedExpression();
        if (name == "countof")
        {
            const auto path = arguments.size() == 1 ? SolePath(arguments[0]) : std::vector<std::string>{};
            return !path.empty() && !NamesOwnMember(arguments[0]) && Name(path, NameUse::Pointer, {}, true);
        }
        return arguments.size() == 2 && OwnMember(name) == nullptr && !SolePath(arguments[0]).empty()
            && !SolePath(arguments[1]).empty() && !NamesOwnMember(arguments[0]);
    }

    // sizeof / alignof of a type or of a plain name.
    bool SizeOperand(CFlatParser::UnaryExpressionContext* unary) const
    {
        if (NamesOwnMember(unary)) return false;
        if (unary->typeName() != nullptr) return true;
        return unary->children.size() == 2 && unary->postfixExpression() != nullptr
            && !SolePath(unary->postfixExpression()).empty();
    }

    // A cast to a keyword primitive, a primitive alias or an enum.
    bool ScalarCast(CFlatParser::CastTypeNameContext* type) const
    {
        if (type->abstractDeclarator() != nullptr || type->typeQualifier() != nullptr) return false;
        StaticTypeFacts facts;
        for (auto* spec : type->typeSpecifier()) ReadStaticTypeSpecifier(spec, facts);
        return IsScalar(Shape(facts));
    }

    bool Scalar(antlr4::tree::ParseTree* tree, StaticShape shape, const StaticConstantForms& forms) const
    {
        if (!ScalarConstant(tree, forms)) return false;
        // An integer constant outside 32 bits does not always reach a floating destination.
        if (shape != StaticShape::Floating) return true;
        const auto integer = FoldCompileTimeIntWide(compiler, tree);
        return !integer || (*integer > std::numeric_limits<int32_t>::min()
            && *integer <= std::numeric_limits<int32_t>::max());
    }

    // A scalar constant expression built from the forms the destination admits.
    bool ScalarConstant(antlr4::tree::ParseTree* tree, const StaticConstantForms& forms) const
    {
        while (tree->children.size() == 1 && RuleAs<CFlatParser::PostfixExpressionContext>(tree) == nullptr
            && RuleAs<CFlatParser::PrimaryExpressionContext>(tree) == nullptr)
            tree = tree->children.front();
        auto operands = [&] {
            return std::all_of(tree->children.begin(), tree->children.end(), [&](auto* child) {
                return dynamic_cast<antlr4::tree::TerminalNode*>(child) != nullptr || ScalarConstant(child, forms); });
        };
        if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(tree))
            return forms.Names && conditional->QuestionQuestion() == nullptr && operands();
        if (RuleAs<CFlatParser::LogicalOrExpressionContext>(tree) != nullptr
            || RuleAs<CFlatParser::LogicalAndExpressionContext>(tree) != nullptr)
            return forms.Logical && operands();
        if (RuleAs<CFlatParser::InclusiveOrExpressionContext>(tree) != nullptr
            || RuleAs<CFlatParser::ExclusiveOrExpressionContext>(tree) != nullptr
            || RuleAs<CFlatParser::AndExpressionContext>(tree) != nullptr
            || RuleAs<CFlatParser::EqualityExpressionContext>(tree) != nullptr
            || RuleAs<CFlatParser::RelationalExpressionContext>(tree) != nullptr
            || RuleAs<CFlatParser::ShiftExpressionContext>(tree) != nullptr
            || RuleAs<CFlatParser::AdditiveExpressionContext>(tree) != nullptr
            || RuleAs<CFlatParser::MultiplicativeExpressionContext>(tree) != nullptr)
            return operands();
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(tree))
            return forms.Names && cast->castTypeName() != nullptr && ScalarCast(cast->castTypeName())
                && ScalarConstant(cast->castExpression(), forms);
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(tree))
        {
            if (unary->unaryOperator() == nullptr) return forms.Names && SizeOperand(unary);
            const auto op = unary->unaryOperator()->getStart()->getType();
            return op != CFlatParser::Star && op != CFlatParser::And && !unary->children.empty()
                && unary->children.front() == unary->unaryOperator() && ScalarConstant(unary->castExpression(), forms);
        }
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(tree))
        {
            if (postfix->children.size() == 1) return ScalarConstant(postfix->primaryExpression(), forms);
            if (!forms.Names) return false;
            const auto path = Path(postfix);
            return path.empty() ? BuiltinCall(postfix) : Name(path, NameUse::Scalar, forms);
        }
        auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(tree);
        if (primary == nullptr) return false;
        if (primary->Constant() != nullptr) return true;
        if (primary->children.size() == 3 && primary->expression() != nullptr)
            return ScalarConstant(primary->expression(), forms);
        auto* generic = primary->genericIdentifier();
        return forms.Names && generic != nullptr && primary->children.size() == 1
            && generic->genericTypeParameters() == nullptr && generic->Identifier() != nullptr
            && Name({ generic->Identifier()->getText() }, NameUse::Scalar, forms);
    }

    // nullptr, a string literal, `&name`, a fixed array's name, a const pointer, or a pointer cast of one.
    bool PointerConstant(antlr4::tree::ParseTree* tree, bool element) const
    {
        if (IsNullOrString(tree)) return true;
        if (const auto path = SolePath(tree); !path.empty()) return Name(path, NameUse::Pointer, {}, element);
        while (tree->children.size() == 1) tree = tree->children.front();
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(tree))
            return primary->children.size() == 3 && primary->expression() != nullptr
                && PointerConstant(primary->expression(), element);
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(tree))
        {
            auto* type = cast->castTypeName();
            if (type == nullptr || type->abstractDeclarator() == nullptr || type->abstractDeclarator()->pointer() == nullptr
                || type->abstractDeclarator()->arrayTypeSuffix() != nullptr)
                return false;
            auto* operand = cast->castExpression();
            if (IsNull(operand)) return true;
            auto* zero = SolePrimary(operand);
            if (zero != nullptr) return !element && zero->Constant() != nullptr;
            while (operand->children.size() == 1 && operand->unaryExpression() == nullptr)
                operand = RuleAs<CFlatParser::CastExpressionContext>(operand->children.front());
            return operand->unaryExpression() != nullptr && AddressOf(operand->unaryExpression());
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(tree)) return AddressOf(unary);
        return false;
    }
    bool AddressOf(CFlatParser::UnaryExpressionContext* unary) const
    {
        if (unary->unaryOperator() == nullptr || unary->children.front() != unary->unaryOperator()
            || unary->unaryOperator()->getStart()->getType() != CFlatParser::And)
            return false;
        const auto path = SolePath(unary->castExpression());
        return !path.empty() && Name(path, NameUse::Address, {});
    }

    // One positional element of a fixed array's brace list, or a nested row of them.
    bool Elements(CFlatParser::InitializerListContext* list, StaticShape shape) const
    {
        for (auto* field : list->fieldInit())
        {
            const auto values = field->assignmentExpression();
            if (field->Identifier() != nullptr || values.size() > 1) return false;
            if (values.empty())
            {
                if (field->initializerList() != nullptr && !Elements(field->initializerList(), shape)) return false;
                continue;
            }
            if (shape == StaticShape::Pointer)
            {
                if (!PointerConstant(values[0], true)) return false;
            }
            else if (shape == StaticShape::Bool)
            {
                auto* literal = SolePrimary(values[0]);
                if (literal == nullptr || literal->Constant() == nullptr
                    || (literal->getText() != "true" && literal->getText() != "false"))
                    return false;
            }
            else if (!Scalar(values[0], shape, { true, false, false, false })) return false;
        }
        return true;
    }

    // Whether the file-scope-global path builds this declarator to the value the field would get.
    bool Builds(const StaticTypeFacts& facts, StaticShape shape, CFlatParser::InitDeclaratorContext* item) const
    {
        if (shape == StaticShape::Unproven || item->constantExpression() != nullptr) return false;
        auto* initializer = item->initializer();
        const bool bareBrace = item->LeftBrace() != nullptr;
        const bool isArray = facts.FixedArray;
        if (initializer == nullptr && !bareBrace)
        {
            // `static const int K;` is refused, as in C++; other const shapes keep the field.
            if (facts.Const) return IsScalar(shape) && !isArray;
            return shape != StaticShape::CRecord || isArray;
        }
        if (initializer != nullptr && initializer->Default() != nullptr)
            return shape != StaticShape::CRecord || !isArray;
        if (auto* value = initializer != nullptr ? initializer->assignmentExpression() : nullptr)
        {
            if (isArray) return false;
            if (shape == StaticShape::Pointer) return PointerConstant(value, false);
            if (shape == StaticShape::Interface) return IsNull(value) || NamesGlobalStorage(value, false);
            StaticConstantForms forms;
            // The global path truncates an imported enumerator to the bool's one bit.
            forms.Enumerators = shape != StaticShape::Bool;
            forms.Logical = shape != StaticShape::Floating;
            return IsScalar(shape) && Scalar(value, shape, forms);
        }
        auto* list = bareBrace ? item->initializerList() : initializer->initializerList();
        // An empty brace list is ambiguous on a pointer, and a bare `T x {}` is not proven beyond arrays.
        if (list == nullptr)
            return shape != StaticShape::Pointer && (!bareBrace || (isArray && IsScalar(shape)));
        return isArray && (IsScalar(shape) || shape == StaticShape::Pointer) && Elements(list, shape);
    }

    // A file-scope object ('ga', '&ga') or fixed array ('src'), which a global interface or view takes.
    bool NamesGlobalStorage(antlr4::tree::ParseTree* tree, bool array) const
    {
        auto path = SolePath(tree);
        while (path.empty() && !array && tree != nullptr)
        {
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(tree);
                unary != nullptr && unary->unaryOperator() != nullptr
                && unary->unaryOperator()->getStart()->getType() == CFlatParser::And)
                path = SolePath(unary->castExpression());
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(tree);
                primary != nullptr && primary->children.size() == 3 && primary->expression() != nullptr)
                tree = primary->expression();
            else tree = tree->children.size() == 1 ? tree->children.front() : nullptr;
        }
        if (path.empty()) return false;
        std::string spelled = path[0];
        for (size_t i = 1; i < path.size(); ++i) spelled += "." + path[i];
        if (auto found = FindInScopes(index.Globals, scope, spelled); found != index.Globals.end())
        {
            auto* decl = static_cast<CFlatParser::DeclarationContext*>(found->second.Declaration);
            const auto facts = ReadStaticTypeFacts(decl->declarationSpecifiers());
            if (decl->getStart()->getStartIndex() >= position || facts.ThreadLocal) return false;
            if (array) return facts.FixedArray && !facts.View;
            return !facts.Pointer && !facts.FixedArray && !facts.View && !facts.Name.empty()
                && !compiler->IsInterfaceType(facts.Name);
        }
        auto global = compiler->GetGlobalVariableNV(compiler->ResolveQualifiedName(spelled));
        if (global.Storage == nullptr) global = compiler->GetGlobalVariableNV(spelled);
        auto* variable = llvm::dyn_cast_or_null<llvm::GlobalVariable>(global.Storage);
        if (variable == nullptr || variable->isThreadLocal()) return false;
        return array ? variable->getValueType()->isArrayTy()
            : variable->getValueType()->isStructTy() && !global.TypeAndValue.IsInterface;
    }

    // Whether the value can only be computed at run time: it calls, allocates or reads a variable.
    // A constant expression Builds() does not prove may convert differently at file scope.
    bool RunTime(antlr4::tree::ParseTree* tree) const
    {
        if (tree == nullptr) return false;
        if (auto* terminal = dynamic_cast<antlr4::tree::TerminalNode*>(tree))
            return terminal->getSymbol()->getType() == CFlatParser::New;
        if (RuleAs<CFlatParser::TypeNameContext>(tree) != nullptr
            || RuleAs<CFlatParser::CastTypeNameContext>(tree) != nullptr)
            return false;
        // `(name) op x` parses as a cast: a name that is no type is a variable or a function there.
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(tree); cast != nullptr && cast->castTypeName() != nullptr)
            if (const auto name = BareTypeName(cast->castTypeName()); !name.empty() && !compiler->IsKnownTypeName(name))
            {
                // `(gp.k) * 2`: a field path whose head is a variable reads that variable.
                if (const auto dot = name.find('.'); dot != std::string::npos)
                {
                    const auto head = name.substr(0, dot);
                    if ((FindInScopes(index.Globals, scope, head) != index.Globals.end()
                            || compiler->GetGlobalVariableNV(head).Storage != nullptr)
                        && ReadsVariable({ head, name.substr(dot + 1) }))
                        return true;
                }
                const bool function = FindInScopes(index.Functions, scope, name) != index.Functions.end()
                    || compiler->GetFunction(name) != nullptr;
                const bool variable = FindInScopes(index.Globals, scope, name) != index.Globals.end()
                    || OwnMember(name) != nullptr || compiler->GetGlobalVariableNV(name).Storage != nullptr;
                if (function || (variable && ReadsVariable({ name }))) return true;
            }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(tree))
            if (unary->unaryOperator() != nullptr
                && unary->unaryOperator()->getStart()->getType() == CFlatParser::And)
                return false;
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(tree);
            postfix != nullptr && postfix->children.size() > 1)
        {
            const auto path = Path(postfix);
            if (!path.empty()) return ReadsVariable(path);
            return !BuiltinCall(postfix);
        }
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(tree);
            primary != nullptr && primary->genericIdentifier() != nullptr && primary->children.size() == 1)
            return primary->genericIdentifier()->Identifier() != nullptr
                && ReadsVariable({ primary->genericIdentifier()->Identifier()->getText() });
        return std::any_of(tree->children.begin(), tree->children.end(),
            [&](auto* child) { return RunTime(child); });
    }

    // A name that is not a function, an array, an enumerator or a const object.
    bool ReadsVariable(const std::vector<std::string>& path) const
    {
        std::string spelled = path[0];
        for (size_t i = 1; i < path.size(); ++i) spelled += "." + path[i];
        if (auto* decl = OwnMember(path.back()); decl != nullptr && path.size() == 1)
            return !ReadStaticTypeFacts(decl->declarationSpecifiers()).ConstObject;
        if (values != nullptr && path.size() == 1 && values->contains(path[0])) return false;
        if (FindInScopes(index.Functions, scope, spelled) != index.Functions.end()) return false;
        if (auto found = FindInScopes(index.Globals, scope, spelled); found != index.Globals.end())
        {
            auto* decl = static_cast<CFlatParser::DeclarationContext*>(found->second.Declaration);
            const auto facts = ReadStaticTypeFacts(decl->declarationSpecifiers());
            return !facts.ConstObject && !(facts.FixedArray && !facts.View);
        }
        auto global = compiler->GetGlobalVariableNV(compiler->ResolveQualifiedName(spelled));
        if (global.Storage == nullptr) global = compiler->GetGlobalVariableNV(spelled);
        if (auto* variable = llvm::dyn_cast_or_null<llvm::GlobalVariable>(global.Storage))
            return !compiler->IsEnumMemberStorage(variable) && !variable->getValueType()->isArrayTy()
                && !global.TypeAndValue.IsConstObject();
        return compiler->GetFunction(spelled) == nullptr;
    }

    // The type a written type spells, as ValueType() compares it; empty for a shape a struct cannot take.
    std::string TypeKey(const StaticTypeFacts& facts) const
    {
        const std::string& name = facts.Name.empty() ? facts.Keyword : facts.Name;
        if (facts.Pointer || facts.View || facts.FixedArray || facts.FunctionPointer || facts.Opaque || name.empty())
            return {};
        return compiler->ResolveTypeAlias(name) + (facts.Arguments != nullptr ? facts.Arguments->getText() : "");
    }

    static bool IsIntegerTypeName(const std::string& name)
    {
        static const std::unordered_set<std::string> names{ "i8", "u8", "char", "short", "i16", "u16", "int", "i32",
            "u32", "uint", "long", "ulong", "i64", "u64", "longlong", "ulonglong" };
        return names.contains(name);
    }

    static bool IsNumericTypeName(const std::string& name)
    {
        return IsIntegerTypeName(name) || name == "float" || name == "double" || name == "#int" || name == "#float";
    }

    // The declared type of a variable a path names, or empty. A const object counts only when it
    // folds to a non-zero integer: a zero stays untyped like the literal 0, which a constructor
    // may take at a copy-init position (a null pointer constant for a pointer-taking one).
    std::string VariableType(const std::vector<std::string>& path, bool nonZeroConstant = false) const
    {
        std::string spelled = path[0];
        for (size_t i = 1; i < path.size(); ++i) spelled += "." + path[i];
        const auto typeOf = [&](CFlatParser::DeclarationContext* declaration) {
            const auto facts = ReadStaticTypeFacts(declaration->declarationSpecifiers());
            return facts.ConstObject && !nonZeroConstant ? std::string() : TypeKey(facts);
        };
        if (auto* member = OwnMember(path.back()); member != nullptr && path.size() == 1) return typeOf(member);
        if (auto found = FindInScopes(index.Globals, scope, spelled); found != index.Globals.end())
        {
            auto* decl = static_cast<CFlatParser::DeclarationContext*>(found->second.Declaration);
            auto* item = static_cast<CFlatParser::InitDeclaratorContext*>(found->second.Item);
            if (decl->getStart()->getStartIndex() >= position
                || item->declarator()->directDeclarator()->assignmentExpression() != nullptr)
                return {};
            return typeOf(decl);
        }
        auto global = compiler->GetGlobalVariableNV(compiler->ResolveQualifiedName(spelled));
        if (global.Storage == nullptr) global = compiler->GetGlobalVariableNV(spelled);
        auto* variable = llvm::dyn_cast_or_null<llvm::GlobalVariable>(global.Storage);
        if (variable == nullptr || variable->getValueType()->isArrayTy() || global.TypeAndValue.Pointer
            || (global.TypeAndValue.IsConstObject() && !nonZeroConstant))
            return {};
        return compiler->ResolveTypeAlias(global.TypeAndValue.TypeName);
    }

    // The type every overload of a function (or a constructor call of `target`) returns, or empty.
    std::string CallType(CFlatParser::PostfixExpressionContext* postfix, const std::string& target) const
    {
        auto* primary = postfix->primaryExpression();
        if (primary == nullptr || primary->genericIdentifier() == nullptr
            || primary->genericIdentifier()->Identifier() == nullptr
            || TreeAs<antlr4::tree::TerminalNode>(postfix->children.back()) == nullptr
            || TreeAs<antlr4::tree::TerminalNode>(postfix->children.back())->getSymbol()->getType() != CFlatParser::RightParen)
            return {};
        std::string spelled = primary->genericIdentifier()->Identifier()->getText();
        auto* arguments = primary->genericIdentifier()->genericTypeParameters();
        size_t i = 1;
        for (; i + 1 < postfix->children.size(); i += 2)
        {
            auto* dot = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
            auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i + 1]);
            if (dot == nullptr || dot->getSymbol()->getType() != CFlatParser::Dot || member == nullptr) break;
            spelled += "." + member->getText();
        }
        auto* open = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
        if (open == nullptr || open->getSymbol()->getType() != CFlatParser::LeftParen) return {};
        for (size_t at = i + 1; at < postfix->children.size(); ++at)
            if (auto* next = TreeAs<antlr4::tree::TerminalNode>(postfix->children[at]);
                next != nullptr && next->getSymbol()->getType() == CFlatParser::LeftParen)
                return {};
        if (compiler->ResolveTypeAlias(spelled) + (arguments != nullptr ? arguments->getText() : "") == target) return target;
        if (arguments != nullptr) return {};
        std::string common;
        auto agrees = [&](const std::string& type) {
            if (type.empty() || (!common.empty() && common != type)) return false;
            common = type;
            return true;
        };
        if (auto found = FindInScopes(index.FunctionReturns, scope, spelled); found != index.FunctionReturns.end())
        {
            for (auto* specifiers : found->second)
                if (!agrees(TypeKey(ReadStaticTypeFacts(
                        static_cast<CFlatParser::DeclarationSpecifiersContext*>(specifiers))))) return {};
            return common;
        }
        for (const auto& type : compiler->FunctionReturnTypes(compiler->ResolveQualifiedName(spelled)))
            if (type.Pointer || !agrees(compiler->ResolveTypeAlias(type.TypeName))) return {};
        return common;
    }

    // The type a run-time value is sure to have; "#int" / "#big" / "#float" for a non-zero literal; empty when unproven.
    std::string ValueType(antlr4::tree::ParseTree* tree, const std::string& target) const
    {
        while (tree->children.size() == 1 && RuleAs<CFlatParser::PrimaryExpressionContext>(tree) == nullptr)
            tree = tree->children.front();
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(tree))
        {
            const auto path = Path(postfix);
            return path.empty() ? CallType(postfix, target) : VariableType(path);
        }
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(tree))
        {
            if (primary->Constant() != nullptr)
            {
                if (const auto value = FoldCompileTimeIntWide(compiler, primary))
                {
                    if (*value == 0) return {};
                    return *value > 0 && *value <= std::numeric_limits<int32_t>::max() ? "#int" : "#big";
                }
                return std::strtod(primary->Constant()->getText().c_str(), nullptr) != 0 ? "#float" : "";
            }
            if (primary->children.size() == 3 && primary->expression() != nullptr)
                return ValueType(primary->expression(), target);
            if (auto* generic = primary->genericIdentifier(); generic != nullptr && primary->children.size() == 1
                && generic->genericTypeParameters() == nullptr && generic->Identifier() != nullptr)
            {
                const auto value = FoldCompileTimeIntWide(compiler, primary);
                return VariableType({ generic->Identifier()->getText() }, value && *value != 0);
            }
            return {};
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(tree))
        {
            if (unary->unaryOperator() == nullptr || unary->children.front() != unary->unaryOperator()
                || unary->unaryOperator()->getStart()->getType() != CFlatParser::Minus)
                return {};
            const auto operand = ValueType(unary->castExpression(), target);
            return IsNumericTypeName(operand) ? operand : "";
        }
        if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(tree))
        {
            if (conditional->expression() == nullptr || conditional->conditionalExpression() == nullptr) return {};
            const auto first = ValueType(conditional->expression(), target);
            return first == ValueType(conditional->conditionalExpression(), target) ? first : "";
        }
        if (RuleAs<CFlatParser::AdditiveExpressionContext>(tree) == nullptr
            && RuleAs<CFlatParser::MultiplicativeExpressionContext>(tree) == nullptr)
            return {};
        std::string common;
        for (size_t i = 0; i < tree->children.size(); i += 2)
        {
            const auto operand = ValueType(tree->children[i], target);
            if (!IsNumericTypeName(operand)) return {};
            if (common.empty() || common == operand) common = operand;
            else if (operand == "#int" && IsIntegerTypeName(common)) continue;
            else if (common == "#int" && IsIntegerTypeName(operand)) common = operand;
            else if (operand == "#float" && (common == "float" || common == "double")) continue;
            else if (common == "#float" && (operand == "float" || operand == "double")) common = operand;
            else return {};
        }
        // Literals alone fold: a zero result is a null pointer constant, which no struct takes.
        if (common == "#int")
            if (const auto value = FoldCompileTimeIntWide(compiler, tree); !value || *value == 0) return {};
        return common == "#float" ? "" : common;
    }

    // Whether a file-scope global takes this run-time value into the struct: its own type, or one a
    // one-argument constructor takes as it is. Unproven values keep the per-instance field.
    bool GlobalConverts(antlr4::tree::ParseTree* value, const StaticTypeFacts& facts) const
    {
        const auto target = TypeKey(facts);
        const auto type = ValueType(value, target);
        if (type.empty()) return false;
        if (type == target) return true;
        if (facts.Arguments != nullptr) return false;
        std::vector<std::string> parameters;
        if (auto found = FindInScopes(index.Aggregates, scope, facts.Name); found != index.Aggregates.end())
        {
            auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(found->second);
            auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(found->second);
            if (structure == nullptr && classDefinition == nullptr) return false;
            const auto members = structure != nullptr ? structure->aggregateMember() : classDefinition->aggregateMember();
            const std::string name = (structure != nullptr ? structure->directDeclarator()
                : classDefinition->directDeclarator())->getText();
            for (auto* member : members)
                if (auto* function = member->functionDefinition(); function != nullptr && getFunctionName(function) == name)
                    if (auto* types = function->parameterTypeList();
                        types != nullptr && types->parameterList()->parameterDeclaration().size() == 1)
                        parameters.push_back(TypeKey(ReadStaticTypeFacts(
                            types->parameterList()->parameterDeclaration(0)->declarationSpecifiers())));
        }
        else
            for (const auto& parameter : compiler->SingleParameterConstructors(target))
                parameters.push_back(parameter.Pointer ? "" : compiler->ResolveTypeAlias(parameter.TypeName));
        if (std::find(parameters.begin(), parameters.end(), type) != parameters.end()) return true;
        // A literal converts only when one constructor can take it.
        if (parameters.size() != 1) return false;
        const auto& parameter = parameters.front();
        if (type == "#int") return IsIntegerTypeName(parameter) || parameter == "bool";
        if (type == "#big") return parameter == "i64" || parameter == "u64" || parameter == "bool";
        return type == "#float" && (parameter == "float" || parameter == "double");
    }

    // `T x = { a = 5 }` / `T x { a = 5 }` with constant values, which a file-scope global refuses.
    bool IsConstantFieldList(const StaticTypeFacts& facts, CFlatParser::InitDeclaratorContext* item) const
    {
        auto* list = item->LeftBrace() != nullptr ? item->initializerList()
            : item->initializer() != nullptr ? item->initializer()->initializerList() : nullptr;
        if (list == nullptr || facts.Pointer || facts.FixedArray) return false;
        const auto fields = list->fieldInit();
        return std::all_of(fields.begin(), fields.end(), [&](auto* field) {
            const auto values = field->assignmentExpression();
            return field->Identifier() != nullptr && values.size() == 1
                && (ScalarConstant(values[0], {}) || PointerConstant(values[0], false)); });
    }
};
}

static bool AnyIdentifierUnder(antlr4::tree::ParseTree* node, const std::function<bool(const std::string&)>& named);
static bool AnyMemberUnder(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
    const std::unordered_set<std::string>& names);
static std::unordered_set<std::string> InstanceMemberNames(antlr4::ParserRuleContext* owner);

// What a by-value type needs to be a shared static: StaticTrait bits, from the written definitions.
namespace
{
struct StaticTraitWalk
{
    using Bindings = std::map<std::string, StaticTypeFacts>;
    static constexpr size_t kMaxDepth = 64;
    // An unknown name may own and may have a constructor: it never becomes a new refusal.
    static constexpr uint8_t kUnknown = LLVMBackend::TraitOwning | LLVMBackend::TraitUnproven
        | LLVMBackend::TraitHasCtor;
    LLVMBackend* compiler;
    size_t depth = 0;

    // A type argument that is only spelled (a generic owner's substitution, a mangled instance).
    static StaticTypeFacts Spelled(std::string name)
    {
        StaticTypeFacts facts;
        if (name.ends_with("*")) facts.Pointer = true;
        else if (name.ends_with("[]")) facts.View = true;
        else if (name == "bool") facts.Bool = true;
        else if (name == "float" || name == "double") facts.Floating = true;
        else facts.Name = std::move(name);
        return facts;
    }

    // A field or argument written as a bound type parameter becomes the argument.
    static StaticTypeFacts Bound(const StaticTypeFacts& facts, const Bindings& bindings)
    {
        if (facts.Name.empty() || facts.Arguments != nullptr) return facts;
        const auto found = bindings.find(facts.Name);
        if (found == bindings.end()) return facts;
        StaticTypeFacts bound = found->second;
        bound.Pointer = bound.Pointer || facts.Pointer;
        bound.View = bound.View || facts.View;
        bound.FixedArray = bound.FixedArray || facts.FixedArray;
        bound.Alias = bound.Alias || facts.Alias;
        bound.Unique = bound.Unique || facts.Unique;
        return bound;
    }

    static StaticTypeFacts Argument(CFlatParser::TypeParameterEntryContext* entry, const Bindings& bindings)
    {
        StaticTypeFacts facts;
        if (auto* type = entry->typeSpecifier())
        {
            ReadStaticTypeSpecifier(type, facts);
            if (entry->pointer() != nullptr) facts.Pointer = true;
            if (entry->arrayTypeSuffix() != nullptr) facts.View = true;
            if (entry->Identifier() != nullptr && entry->Identifier()->getText() == "unique") facts.Unique = true;
        }
        else if (entry->functionTypeArgument() != nullptr) facts.FunctionPointer = facts.Closure = true;
        return Bound(facts, bindings);
    }

    // Spelled into the memo key: the same template with other arguments is another type.
    static std::string Key(const std::vector<StaticTypeFacts>& arguments)
    {
        std::string key;
        for (const auto& a : arguments)
            key += a.Name + (a.Pointer ? "*" : "") + (a.View ? "[]" : "") + (a.Unique ? "!" : "")
                + (a.Closure ? "^" : "") + (a.Arguments != nullptr ? a.Arguments->getText() : "") + ",";
        return key;
    }

    static std::vector<StaticTypeFacts> Arguments(const StaticTypeFacts& facts, const Bindings& bindings)
    {
        std::vector<StaticTypeFacts> arguments;
        if (facts.Arguments != nullptr && facts.Arguments->typeParameterList() != nullptr)
            for (auto* entry : facts.Arguments->typeParameterList()->typeParameterEntry())
                arguments.push_back(Argument(entry, bindings));
        return arguments;
    }

    // Traits of one by-value object of the type; a pointer, view or alias has none.
    uint8_t Type(LLVMBackend::StaticSourceIndex& index, const StaticTypeFacts& written,
        const std::string& scope, const Bindings& bindings)
    {
        const StaticTypeFacts facts = Bound(written, bindings);
        if (facts.Alias) return 0;
        if (facts.Unique) return LLVMBackend::TraitOwning;
        if (facts.Pointer || facts.View) return 0;
        if (facts.FunctionPointer) return facts.Closure ? LLVMBackend::TraitOwning : 0;
        if (facts.Opaque) return kUnknown;
        if (facts.Name.empty()) return 0;                 // keyword primitive or simd
        const std::string resolved = compiler->ResolveTypeAlias(facts.Name);
        if (resolved == "string" || resolved == "unique" || compiler->IsCoreUniqueType(resolved))
            return LLVMBackend::TraitOwning;
        if (LLVMBackend::IsPrimitiveTypeName(resolved) || resolved.ends_with("*")) return 0;
        if (const auto* function = compiler->FindFunctionTypeAlias(resolved))
            return function->TypeName == "__closure_fat_ptr" ? LLVMBackend::TraitOwning : 0;
        std::vector<StaticTypeFacts> arguments = Arguments(facts, bindings);
        std::string base = resolved;
        if (resolved.find('$') != std::string::npos)
        {
            base = std::string(MangledBase(resolved));
            arguments.clear();
            for (size_t i = 0;; ++i)
            {
                const std::string argument = MangledGenericArgument(*compiler, resolved, i);
                if (argument.empty()) break;
                arguments.push_back(Spelled(argument));
            }
        }
        if (FindInScopes(index.Interfaces, scope, base) != index.Interfaces.end()) return 0;
        if (auto found = FindInScopes(index.Aggregates, scope, base); found != index.Aggregates.end())
            return Definition(found->second, found->first, arguments);
        for (std::string outer = scope;;)
        {
            const std::string candidate = outer.empty() ? base : outer + "." + base;
            if (auto* generic = compiler->MaterializeGenericAggregate(candidate))
                return Definition(generic, candidate, arguments);
            if (const auto declared = compiler->DeclaredStaticTraits(candidate)) return *declared;
            if (!compiler->ResolveEnumTypeName(candidate).empty() || compiler->IsInterfaceType(candidate))
                return 0;
            if (outer.empty()) return kUnknown;
            const auto dot = outer.rfind('.');
            outer.resize(dot == std::string::npos ? 0 : dot);
        }
    }

    // Whether a by-value field of this written type is itself a struct or class.
    bool IsAggregate(const StaticGlobalProof& proof, const StaticTypeFacts& facts) const
    {
        if (facts.Alias || facts.Unique || facts.Pointer || facts.View || facts.FunctionPointer || facts.Simd
            || facts.Name.empty())
            return false;
        if (facts.Arguments != nullptr) return true;
        const StaticShape shape = proof.Shape(facts);
        return shape == StaticShape::Unproven || shape == StaticShape::Aggregate || shape == StaticShape::CRecord;
    }

    uint8_t Definition(antlr4::ParserRuleContext* definition, const std::string& name,
        const std::vector<StaticTypeFacts>& arguments)
    {
        if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(definition))
            return Definition(structure, name, arguments);
        if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(definition))
            return Definition(classDefinition, name, arguments);
        return kUnknown;
    }

    // A constructor default construction runs: callable with no argument and not empty.
    static bool RunsByDefault(CFlatParser::FunctionDefinitionContext* constructor)
    {
        if (auto* types = constructor->parameterTypeList())
            for (auto* parameter : types->parameterList()->parameterDeclaration())
                if (parameter->initializer() == nullptr
                    && !(parameter->declarator() == nullptr && parameter->declarationSpecifiers()->getText() == "void"))
                    return false;
        auto* body = constructor->compoundStatement();
        return constructor->constructorInitializerList() != nullptr
            || (body != nullptr && body->blockItemList() != nullptr);
    }

    // Whether the file-scope fold is known to reproduce this field default.
    bool FoldsDefault(const StaticGlobalProof& proof, const StaticTypeFacts& facts,
        CFlatParser::InitDeclaratorContext* item, const std::unordered_set<std::string>& siblings) const
    {
        auto* direct = item->declarator() != nullptr ? item->declarator()->directDeclarator() : nullptr;
        auto* initializer = item->initializer();
        if (direct == nullptr || direct->assignmentExpression() != nullptr || item->LeftBrace() != nullptr)
            return false;
        if (initializer == nullptr) return !facts.Const;
        if (initializer->Default() != nullptr) return true;
        auto* value = initializer->assignmentExpression();
        if (value == nullptr || facts.FixedArray
            || AnyMemberUnder(compiler, value, siblings))
            return false;
        const StaticShape shape = proof.Shape(facts);
        if (shape == StaticShape::Pointer)
            return StaticGlobalProof::IsNullOrString(value)
                || (StaticGlobalProof::SolePath(value).empty() && proof.PointerConstant(value, false));
        if (shape == StaticShape::Interface) return StaticGlobalProof::IsNull(value);
        // A const floating global by name does not fold here, and '&&' / '||' does not either.
        StaticConstantForms forms;
        forms.FloatNames = false;
        forms.Enumerators = shape != StaticShape::Bool;
        forms.Logical = false;
        return StaticGlobalProof::IsScalar(shape) && proof.Scalar(value, shape, forms);
    }

    template <typename TCtx>
    uint8_t Definition(TCtx* aggregate, const std::string& name, const std::vector<StaticTypeFacts>& arguments)
    {
        auto& index = SourceIndexOf(compiler, aggregate);
        const auto key = std::pair<const antlr4::ParserRuleContext*, std::string>{ aggregate, Key(arguments) };
        if (auto found = index.Traits.find(key); found != index.Traits.end()) return found->second;
        if (depth >= kMaxDepth) return LLVMBackend::TraitUnproven;
        index.Traits[key] = 0;                            // a cycle adds nothing
        ++depth;
        uint8_t traits = 0;
        bool isUnion = false;
        if constexpr (std::is_same_v<TCtx, CFlatParser::StructDefinitionContext>)
        {
            isUnion = aggregate->Union() != nullptr;
            if (IsGeneratedCppStruct(aggregate))
                traits |= kUnknown;                               // a C++ base may have a destructor
        }
        for (const auto& annotation : ExtractAnnotations(aggregate->annotationList()))
            if (annotation.Name == "unique") traits |= LLVMBackend::TraitOwning;
        if (!BaseClauseIdentifiers(aggregate).empty()) traits |= LLVMBackend::TraitVTable;

        Bindings bindings;
        std::unordered_map<std::string, std::string> values;
        if (auto* generic = aggregate->genericTypeParameters(); generic != nullptr && generic->typeParameterList())
        {
            size_t at = 0;
            for (auto* entry : generic->typeParameterList()->typeParameterEntry())
            {
                if (auto* value = entry->valueParameterDeclaration())
                    values[value->Identifier()->getText()] = "";
                else if (auto* type = entry->typeSpecifier())
                {
                    StaticTypeFacts unbound;
                    unbound.Opaque = true;
                    bindings[type->getText()] = at < arguments.size() ? arguments[at] : unbound;
                }
                ++at;
            }
        }
        const std::string constructor = aggregate->directDeclarator()->getText();
        // A file-scope function of the type's name is a constructor too.
        if (index.Functions.count(name) != 0)
            traits |= LLVMBackend::TraitHasCtor | LLVMBackend::TraitUnproven;
        const auto siblings = InstanceMemberNames(aggregate);
        StaticGlobalProof proof{ compiler, index, name, aggregate->getStart()->getStartIndex() };
        proof.values = &values;

        bool ownsAlways = (traits & LLVMBackend::TraitOwning) != 0;
        bool structArray = false;
        std::vector<std::pair<CFlatParser::AggregateMemberContext*, bool>> pending;   // member, in an `if const` arm
        for (auto* member : aggregate->aggregateMember()) pending.push_back({ member, false });
        while (!pending.empty())
        {
            auto [member, inArm] = pending.back();
            pending.pop_back();
            if (auto* function = member->functionDefinition())
            {
                if (getFunctionName(function) == constructor && !FunctionDeclaresReturnType(function))
                    traits |= LLVMBackend::TraitHasCtor
                        | (RunsByDefault(function) ? LLVMBackend::TraitConstructed : 0);
                continue;
            }
            if (member->destructorDefinition() != nullptr)
            {
                traits |= LLVMBackend::TraitOwning;
                ownsAlways = ownsAlways || !inArm;
            }
            for (auto* ifConst = member->ifConstMember(); ifConst != nullptr; ifConst = ifConst->ifConstMember())
                for (auto* block : ifConst->ifConstMemberBlock())
                    for (auto* child : block->aggregateMember()) pending.push_back({ child, true });
            if (auto* anonymous = member->anonymousAggregateMember())
            {
                if (anonymous->initializer() != nullptr) traits |= LLVMBackend::TraitUnproven;
                for (auto* child : anonymous->aggregateMember()) pending.push_back({ child, inArm });
            }
            if (auto* nested = member->nestedAggregateField())
            {
                if (nested->initializer() != nullptr) traits |= LLVMBackend::TraitUnproven;
                for (auto* child : nested->aggregateMember()) pending.push_back({ child, inArm });
            }
            std::vector<CFlatParser::DeclarationContext*> declarations;
            if (auto* decl = member->declaration()) declarations.push_back(decl);
            if (auto* group = member->lockFieldGroup())
                for (auto* decl : group->declaration()) declarations.push_back(decl);
            for (auto* decl : declarations)
            {
                const auto written = ReadStaticTypeFacts(decl->declarationSpecifiers());
                auto* list = decl->initDeclaratorList();
                if (written.Static || list == nullptr) continue;
                const auto facts = Bound(written, bindings);
                uint8_t field = Type(index, written, name, bindings);
                if (isUnion) field &= ~LLVMBackend::TraitOwning;  // a union destroys no member
                traits |= field & ~LLVMBackend::TraitConditional;
                ownsAlways = ownsAlways || (!inArm && (field & LLVMBackend::TraitOwning) != 0
                    && (field & LLVMBackend::TraitConditional) == 0);
                for (auto* item : list->initDeclarator())
                {
                    if (!FoldsDefault(proof, facts, item, siblings)) traits |= LLVMBackend::TraitUnproven;
                    auto* direct = item->declarator() != nullptr ? item->declarator()->directDeclarator() : nullptr;
                    const bool array = facts.FixedArray || (direct != nullptr && direct->assignmentExpression() != nullptr);
                    if (array && IsAggregate(proof, facts))
                    {
                        structArray = true;
                        if (item->initializer() != nullptr && item->initializer()->assignmentExpression() == nullptr)
                            traits |= LLVMBackend::TraitAggregateArray;
                    }
                }
            }
        }
        --depth;
        // A non-owning type may never become a new refusal: any struct array counts, whatever its defaults.
        if (structArray && (traits & LLVMBackend::TraitOwning) == 0) traits |= LLVMBackend::TraitAggregateArray;
        if ((traits & LLVMBackend::TraitOwning) != 0 && !ownsAlways) traits |= LLVMBackend::TraitConditional;
        index.Traits[key] = traits;
        return traits;
    }
};
}

// The bits a definition records, so a file that imports the type decides as its own file does.
static uint8_t ComputeStaticTraits(LLVMBackend* compiler, antlr4::ParserRuleContext* definition,
    const std::string& name)
{
    StaticTraitWalk walk{ compiler };
    return LLVMBackend::TraitRecorded | walk.Definition(definition, name, {});
}

// Whether the interface, or one it extends, may declare a field `name`; every if const arm counts.
bool InterfaceMayDeclareField(LLVMBackend* compiler, const LLVMBackend::StaticSourceIndex& index,
    CFlatParser::BaseSpecifierContext* base, const std::string& scope, const std::string& name,
    std::unordered_set<CFlatParser::InterfaceDefinitionContext*>& visited)
{
    auto inDefinition = [&](CFlatParser::InterfaceDefinitionContext* definition, const std::string& definitionScope) {
        if (definition == nullptr) return true;
        if (!visited.insert(definition).second) return false;
        std::vector<CFlatParser::InterfaceMemberContext*> pending = definition->interfaceMember();
        while (!pending.empty())
        {
            auto* member = pending.back();
            pending.pop_back();
            if (auto* field = member->interfaceField(); field != nullptr && field->directDeclarator()->getText() == name)
                return true;
            for (auto* ifConst = member->ifConstInterfaceMember(); ifConst != nullptr;
                ifConst = ifConst->ifConstInterfaceMember())
                for (auto* block : ifConst->ifConstInterfaceBlock())
                    for (auto* child : block->interfaceMember()) pending.push_back(child);
        }
        const auto bases = definition->baseSpecifier();
        return std::any_of(bases.begin(), bases.end(), [&](auto* parent) {
            return InterfaceMayDeclareField(compiler, index, parent, definitionScope, name, visited); });
    };
    const std::string spelled = BaseSpecifierName(base);
    for (std::string outer = scope;;)
    {
        const std::string candidate = outer.empty() ? spelled : outer + "." + spelled;
        if (auto found = index.Interfaces.find(candidate); found != index.Interfaces.end())
            return inDefinition(found->second, candidate);
        if (compiler->IsGenericInterfaceTemplateName(candidate))
            return inDefinition(compiler->MaterializeGenericInterface(candidate), candidate);
        if (compiler->IsInterfaceType(candidate))
        {
            const std::string resolved = compiler->ResolveInterfaceName(candidate);
            if (auto found = index.Interfaces.find(resolved); found != index.Interfaces.end())
                return inDefinition(found->second, resolved);
            // An imported interface lists its parents' fields too.
            const auto* fields = compiler->GetInterfaceFields(resolved);
            return fields != nullptr && std::any_of(fields->begin(), fields->end(),
                [&](const auto& field) { return field.VariableName == name; });
        }
        // A name this file does not know: nothing is proven about its fields.
        if (outer.empty()) return true;
        const auto dot = outer.rfind('.');
        outer.resize(dot == std::string::npos ? 0 : dot);
    }
}

// A static whose name the owner needs for something else keeps the per-instance field: an interface
// field's vtable slot holds an offset in the object, and a nested type is already named Owner.name.
template <typename TCtx>
bool OwnerNeedsInstanceName(LLVMBackend* compiler, const LLVMBackend::StaticSourceIndex& index, TCtx* owner,
    const std::string& ownerName, const std::string& name)
{
    std::vector<CFlatParser::AggregateMemberContext*> pending = owner->aggregateMember();
    while (!pending.empty())
    {
        auto* member = pending.back();
        pending.pop_back();
        if (auto* nested = member->structDefinition(); nested != nullptr && nested->directDeclarator()->getText() == name)
            return true;
        if (auto* nested = member->classDefinition(); nested != nullptr && nested->directDeclarator()->getText() == name)
            return true;
        for (auto* ifConst = member->ifConstMember(); ifConst != nullptr; ifConst = ifConst->ifConstMember())
            for (auto* block : ifConst->ifConstMemberBlock())
                for (auto* child : block->aggregateMember()) pending.push_back(child);
    }
    std::unordered_set<CFlatParser::InterfaceDefinitionContext*> visited;
    const auto bases = BaseClauseIdentifiers(owner);
    return std::any_of(bases.begin(), bases.end(), [&](auto* base) {
        return InterfaceMayDeclareField(compiler, index, base, ownerName, name, visited); });
}

// A generic owner's type parameter names its argument: `static T last` is `static int last` in Box<int>.
static void SubstituteStaticTypeFacts(StaticTypeFacts& facts, const TypeSubstitutionMap& substitutions)
{
        const auto found = facts.Name.empty() ? substitutions.end() : substitutions.find(facts.Name);
        if (found == substitutions.end()) return;
        const std::string& spelled = found->second;
        facts.Name.clear();
        if (spelled == "bool") facts.Bool = true;
        else if (spelled == "float" || spelled == "double") facts.Floating = true;
        else if (LLVMBackend::IsPrimitiveTypeName(spelled)) facts.Integer = spelled != "void";
        else if (spelled.ends_with("*")) facts.Pointer = true;
        else facts.Name = spelled;
}

// Identifiers under `node` that may read the owner. Not references: a member name after '.', '->' or '?.',
// a named argument or field label, a type name, and a lambda's own parameters and earlier locals.
// `bare` judges a cast / sizeof name that may be a value (head, whole spelling, in a cast); without it, it is a type.
using BareNameTest = std::function<bool(const std::string&, const std::string&, bool)>;
static bool ReferenceUnder(antlr4::tree::ParseTree* node, const std::function<bool(const std::string&)>& named,
    std::unordered_set<std::string>& locals, bool inLambda, const BareNameTest* bare)
{
    if (auto* terminal = dynamic_cast<antlr4::tree::TerminalNode*>(node))
    {
        if (terminal->getSymbol()->getType() != CFlatParser::Identifier) return false;
        auto* parent = terminal->parent;
        if (dynamic_cast<CFlatParser::MemberNameTokenContext*>(parent) != nullptr
            || dynamic_cast<CFlatParser::ArgumentNamedExpressionContext*>(parent) != nullptr
            || dynamic_cast<CFlatParser::FieldInitContext*>(parent) != nullptr)
            return false;
        const std::string name = terminal->getText();
        return !locals.contains(name) && named(name);
    }
    if (RuleAs<CFlatParser::TypeSpecifierContext>(node) != nullptr
        || RuleAs<CFlatParser::TypeNameContext>(node) != nullptr
        || RuleAs<CFlatParser::CastTypeNameContext>(node) != nullptr)
    {
        const std::string name = bare != nullptr ? BareTypeName(node) : std::string();
        if (name.empty()) return false;
        const std::string head = name.substr(0, name.find('.'));
        return !locals.contains(head) && (*bare)(head, name, RuleAs<CFlatParser::CastTypeNameContext>(node) != nullptr);
    }
    const auto walk = [&](antlr4::tree::ParseTree* child) {
        return ReferenceUnder(child, named, locals, inLambda, bare); };
    const auto children = [&] {
        return std::any_of(node->children.begin(), node->children.end(), walk); };
    if (auto* lambda = dynamic_cast<CFlatParser::LambdaExpressionContext*>(node))
    {
        const auto outer = locals;
        if (auto* list = lambda->lambdaParamList())
            for (auto* param : list->lambdaParam())
                if (param->Identifier() != nullptr) locals.insert(param->Identifier()->getText());
        const bool found = std::any_of(lambda->children.begin(), lambda->children.end(),
            [&](antlr4::tree::ParseTree* child) { return ReferenceUnder(child, named, locals, true, bare); });
        locals = outer;
        return found;
    }
    if (!inLambda) return children();
    if (RuleAs<CFlatParser::CompoundStatementContext>(node) != nullptr
        || RuleAs<CFlatParser::IterationStatementContext>(node) != nullptr)
    {
        const auto outer = locals;
        auto* loop = RuleAs<CFlatParser::IterationStatementContext>(node);
        if (loop != nullptr && loop->In() != nullptr && loop->Identifier() != nullptr)
            locals.insert(loop->Identifier()->getText());
        const bool found = children();
        locals = outer;
        return found;
    }
    if (auto* declarator = RuleAs<CFlatParser::InitDeclaratorContext>(node);
        declarator != nullptr && declarator->declarator() != nullptr
        && declarator->declarator()->directDeclarator() != nullptr)
    {
        auto* direct = declarator->declarator()->directDeclarator();
        bool found = direct->assignmentExpression() != nullptr && walk(direct->assignmentExpression());
        if (declarator->initializer() != nullptr) found = walk(declarator->initializer()) || found;
        if (declarator->initializerList() != nullptr) found = walk(declarator->initializerList()) || found;
        locals.insert(getDirectDeclName(direct));
        return found;
    }
    if (auto* entry = RuleAs<CFlatParser::DestructuringEntryContext>(node))
    {
        if (entry->Identifier() != nullptr) locals.insert(entry->Identifier()->getText());
        return false;
    }
    return children();
}

static bool AnyIdentifierUnder(antlr4::tree::ParseTree* node, const std::function<bool(const std::string&)>& named)
{
    std::unordered_set<std::string> locals;
    return ReferenceUnder(node, named, locals, false, nullptr);
}

// Whether `node` reads one of `names`, in cast or sizeof position too (`(v) * x`). In a cast a member counts even
// when a type has its name: the per-instance path then reports the clash. In sizeof the type wins.
static bool AnyMemberUnder(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
    const std::unordered_set<std::string>& names)
{
    std::unordered_set<std::string> locals;
    const BareNameTest bare = [&](const std::string& head, const std::string& whole, bool inCast) {
        return names.contains(head) && (inCast || !compiler->IsKnownTypeName(whole)); };
    return ReferenceUnder(node, [&](const std::string& name) { return names.contains(name); }, locals, false, &bare);
}

// The owner's members an initializer reads per instance: its fields, its non-static member functions and `this`.
// Both `if const` arms and `lock` groups count.
static std::unordered_set<std::string> InstanceMemberNames(antlr4::ParserRuleContext* owner)
{
    std::unordered_set<std::string> names{ "this" };
    std::vector<CFlatParser::AggregateMemberContext*> pending;
    if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(owner)) pending = structure->aggregateMember();
    else if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(owner))
        pending = classDefinition->aggregateMember();
    auto addDeclaration = [&](CFlatParser::DeclarationContext* decl) {
        if (ReadStaticTypeFacts(decl->declarationSpecifiers()).Static) return;
        if (auto* list = decl->initDeclaratorList())
            for (auto* item : list->initDeclarator())
                if (item->declarator() != nullptr && item->declarator()->directDeclarator() != nullptr)
                    names.insert(getDirectDeclName(item->declarator()->directDeclarator()));
    };
    auto addFunction = [&](CFlatParser::FunctionDefinitionContext* function) {
        if (!ReadStaticTypeFacts(function->declarationSpecifiers()).Static) names.insert(getFunctionName(function));
    };
    while (!pending.empty())
    {
        auto* member = pending.back();
        pending.pop_back();
        for (auto* ifConst = member->ifConstMember(); ifConst != nullptr; ifConst = ifConst->ifConstMember())
            for (auto* block : ifConst->ifConstMemberBlock())
                for (auto* child : block->aggregateMember()) pending.push_back(child);
        if (auto* decl = member->declaration()) addDeclaration(decl);
        if (auto* function = member->functionDefinition()) addFunction(function);
        if (auto* group = member->lockFieldGroup())
        {
            for (auto* decl : group->declaration()) addDeclaration(decl);
            for (auto* function : group->functionDefinition()) addFunction(function);
        }
        if (auto* anonymous = member->anonymousAggregateMember())
        {
            if (anonymous->directDeclarator() != nullptr) names.insert(anonymous->directDeclarator()->getText());
            else
                for (auto* child : anonymous->aggregateMember()) pending.push_back(child);
        }
        if (auto* nested = member->nestedAggregateField())
            names.insert(nested->directDeclarator(1)->getText());
    }
    return names;
}

SharedStaticDecision DecideSharedStatic(LLVMBackend* compiler, antlr4::ParserRuleContext* owner,
    CFlatParser::DeclarationContext* decl, const std::vector<CFlatParser::DeclarationContext*>& members,
    const std::string& ownerName, const TypeSubstitutionMap* substitutions,
    const std::unordered_map<std::string, std::string>* values)
{
        const auto decisionKey = std::make_pair(static_cast<const antlr4::tree::ParseTree*>(decl), ownerName);
        if (auto found = compiler->sharedStaticDecisions_.find(decisionKey);
            found != compiler->sharedStaticDecisions_.end())
            return static_cast<SharedStaticDecision>(found->second);
        auto decide = [&]() -> SharedStaticDecision {
            auto facts = ReadStaticTypeFacts(decl->declarationSpecifiers());
            if (substitutions != nullptr) SubstituteStaticTypeFacts(facts, *substitutions);
            if (!facts.Static || facts.ThreadLocal || !AggregateTakesSharedStatics(owner))
                return SharedStaticDecision::Instance;
            // Function values and spellings this walk cannot name keep the per-instance field.
            if (facts.FunctionPointer || facts.Opaque) return SharedStaticDecision::Instance;
            LLVMBackend::StaticSourceIndex& index = SourceIndexOf(compiler, owner);
            StaticTraitWalk traitWalk{ compiler };
            StaticTraitWalk::Bindings bindings;
            if (substitutions != nullptr)
                for (const auto& [parameter, argument] : *substitutions)
                    bindings[parameter] = StaticTraitWalk::Spelled(argument);
            // An owning type is shared too: the file-scope globals ruling decides what it accepts.
            const uint8_t traits = traitWalk.Type(index, facts, ownerName, bindings);
            const bool owning = (traits & LLVMBackend::TraitOwning) != 0;
            auto* initDecl = decl->initDeclaratorList();
            if (initDecl == nullptr) return SharedStaticDecision::Instance;
            const auto instanceNames = InstanceMemberNames(owner);
            const auto namesInstance = [&](antlr4::tree::ParseTree* node) {
                return AnyMemberUnder(compiler, node, instanceNames);
            };
            for (auto* init : initDecl->initDeclarator())
            {
                if (init->declarator() == nullptr || init->declarator()->directDeclarator() == nullptr) continue;
                const std::string name = getDirectDeclName(init->declarator()->directDeclarator());
                auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(owner);
                if (structure != nullptr ? OwnerNeedsInstanceName(compiler, index, structure, ownerName, name)
                        : OwnerNeedsInstanceName(compiler, index,
                            RuleAs<CFlatParser::ClassDefinitionContext>(owner), ownerName, name))
                    return SharedStaticDecision::Instance;
                // An initializer reading the owner's own fields, methods or `this` has no value outside an instance.
                if (init->initializer() != nullptr && namesInstance(init->initializer())) return SharedStaticDecision::Instance;
                if (init->LeftBrace() != nullptr && namesInstance(init)) return SharedStaticDecision::Instance;
            }
            StaticGlobalProof proofOfOwner{ compiler, index, ownerName, owner->getStart()->getStartIndex(),
                &members, decl, [&](CFlatParser::DeclarationContext* earlier) {
                    return DecideSharedStatic(compiler, owner, earlier, members, ownerName, substitutions, values)
                        == SharedStaticDecision::Shared;
                } };
            proofOfOwner.values = values;
            const StaticGlobalProof& proof = proofOfOwner;
            const StaticShape shape = proof.Shape(facts);
            // A by-value struct or class (or an array of them): its own definition decides.
            const bool structValue = !facts.Alias && !facts.Unique && !facts.Pointer && !facts.View && !facts.Simd
                && !facts.Name.empty() && (facts.Arguments != nullptr || traitWalk.IsAggregate(proof, facts))
                && shape != StaticShape::CRecord && !compiler->IsCxxRecord(compiler->ResolveTypeAlias(facts.Name));
            const bool unproven = (traits & LLVMBackend::TraitUnproven) != 0
                || ((traits & LLVMBackend::TraitVTable) != 0
                    && (facts.FixedArray || (traits & LLVMBackend::TraitAggregateArray) != 0));
            // Owning with no written constructor: the globals ruling, refusals included.
            const bool globalRules = owning && (traits & LLVMBackend::TraitHasCtor) == 0
                && !(unproven && (traits & LLVMBackend::TraitConditional) != 0);
            bool fieldList = false;
            for (auto* init : initDecl->initDeclarator())
            {
                // Like a file-scope global, the C-style size form is refused; the type-first form works.
                if (init->declarator() != nullptr && init->declarator()->directDeclarator() != nullptr
                    && init->declarator()->directDeclarator()->assignmentExpression() != nullptr)
                    return SharedStaticDecision::RefusedCStyleArray;
                auto* initializer = init->initializer();
                auto* value = initializer != nullptr ? initializer->assignmentExpression() : nullptr;
                auto* list = init->LeftBrace() != nullptr ? init->initializerList()
                    : initializer != nullptr ? initializer->initializerList() : nullptr;
                // No initializer, 'default' or '{}': the type's default construction.
                const bool byDefault = value == nullptr && list == nullptr;
                if (proof.IsConstantFieldList(facts, init))
                {
                    // An owning type shares only under the globals ruling; a plain one (generic or not) shares
                    // as its file-scope global does.
                    if (owning && (!globalRules || (traits & LLVMBackend::TraitConditional) != 0))
                        return SharedStaticDecision::Instance;
                    fieldList = true;
                }
                // A const object needs an initializer, as a file-scope global does.
                else if (facts.Const && initializer == nullptr && init->LeftBrace() == nullptr)
                    return SharedStaticDecision::Instance;
                else if (proof.Builds(facts, shape, init)) continue;
                // A run-time field list of a plain struct is lowered by the file-scope global (GLOBFOLD).
                else if (!owning && list != nullptr && structValue)
                    fieldList = true;
                else if (structValue && byDefault)
                {
                    // No global folds an interface class holding a struct array (BucketAllocator).
                    const bool neverFolds = (traits & LLVMBackend::TraitVTable) != 0
                        && (traits & LLVMBackend::TraitAggregateArray) != 0;
                    if ((traits & LLVMBackend::TraitConstructed) != 0 || neverFolds || (unproven && !globalRules))
                        return SharedStaticDecision::Instance;
                }
                else if (structValue)
                {
                    // A global takes a run-time value of a non-owning struct, but no run-time list or array.
                    const bool runTimeValue = value != nullptr && !facts.FixedArray;
                    if (runTimeValue ? owning && !globalRules : !globalRules)
                        return SharedStaticDecision::Instance;
                    // A constructed type: only a value the global surely takes; anything else stays as it was.
                    if (runTimeValue && !owning && (traits & LLVMBackend::TraitHasCtor) != 0
                        && !proof.GlobalConverts(value, facts))
                        return SharedStaticDecision::Instance;
                }
                // A view binds a file-scope array, or is empty.
                else if (facts.View && !facts.Alias && (byDefault
                    || (value != nullptr && (proof.NamesGlobalStorage(value, true) || StaticGlobalProof::IsNull(value)))))
                    continue;
                else if (owning) continue;
                // `static char[N] c = "text";`: the file-scope global builds the bytes.
                else if (facts.FixedArray && StaticGlobalProof::IsString(value))
                    continue;
                // A global array takes constants only.
                else if (facts.FixedArray || value == nullptr) return SharedStaticDecision::Instance;
                // A pointer from a literal (`= 0`) is not a run-time value: it stays per instance.
                else if (shape == StaticShape::Pointer)
                {
                    if (!AnyIdentifierUnder(value, [](const std::string&) { return true; }) && !proof.RunTime(value))
                        return SharedStaticDecision::Instance;
                }
                else if (!StaticGlobalProof::IsScalar(shape)
                    || !(proof.RunTime(value) || (shape == StaticShape::Bool && StaticGlobalProof::IsNull(value))))
                    return SharedStaticDecision::Instance;
            }
            // A file-scope global refuses a field list too; one copy per instance would be silent.
            // A plain struct's field list is a file-scope global now (GLOBFOLD); an owning one stays refused.
            return fieldList && owning ? SharedStaticDecision::RefusedFieldList : SharedStaticDecision::Shared;
        };
        const SharedStaticDecision decision = decide();
        compiler->sharedStaticDecisions_[decisionKey] = static_cast<int>(decision);
        return decision;
}

bool MainListener::CollectSharedStatic(antlr4::ParserRuleContext* owner, CFlatParser::DeclarationContext* decl,
        const std::vector<LLVMBackend::DeclTypeAndValue>& fields, const std::string& ownerName,
        const std::vector<CFlatParser::DeclarationContext*>& members, SharedStaticMembers& statics,
        bool inLockGroup)
{
        if (fields.empty() || !fields.front().staticStorage) return false;
        auto* compiler = Compiler(decl);
        const auto kind = DecideSharedStatic(compiler, owner, decl, members, ownerName,
            &activeTypeSubstitutions, &activeValueSubstitutions);
        if (kind == SharedStaticDecision::Instance) return false;
        if (inLockGroup)
        {
            LogErrorContext(decl, "a 'static' member inside a lock clause is not supported here yet");
            return false;
        }
        if (kind == SharedStaticDecision::RefusedCStyleArray)
        {
            LogErrorContext(decl, "a 'static' member array must be written type-first: 'static int[N] name'");
            return false;
        }
        if (kind == SharedStaticDecision::RefusedFieldList)
        {
            LogErrorContext(decl, "a 'static' member with a field initializer list is not supported here yet");
            return false;
        }
        for (const auto& field : fields)
        {
            statics.Members.push_back(field);
            statics.Declarations.push_back(decl);
        }
        return true;
}

MainListener::NestStaticFrame* MainListener::FindNestStaticFrame(
    const antlr4::ParserRuleContext* aggregate, const std::string& name)
{
        for (auto it = nestStaticFrames_.rbegin(); it != nestStaticFrames_.rend(); ++it)
        {
            if (name != it->rootName && !name.starts_with(it->rootName + ".")) continue;
            for (const antlr4::tree::ParseTree* up = aggregate; up != nullptr; up = up->parent)
                if (up == it->root) return it->emitted ? nullptr : &*it;
        }
        return nullptr;
}

MainListener::NestFrameScope::NestFrameScope(MainListener& owner, antlr4::ParserRuleContext* aggregate,
    const std::string& name, bool genericInstance)
    : listener(owner),
      open(AggregateTakesSharedStatics(aggregate)
          && (genericInstance || OutermostAggregateOf(aggregate) == aggregate)
          && owner.FindNestStaticFrame(aggregate, name) == nullptr),
      deferredAtEntry(owner.deferredGenericMemberBodies_.size())
{
        if (open) listener.nestStaticFrames_.push_back(NestStaticFrame{ .root = aggregate, .rootName = name });
}

MainListener::NestFrameScope::~NestFrameScope()
{
        if (!open) return;
        listener.nestStaticFrames_.pop_back();
        if (std::uncaught_exceptions() <= exceptionsAtEntry) return;
        auto& queue = listener.deferredGenericMemberBodies_;
        queue.erase(std::remove_if(queue.begin() + std::min(deferredAtEntry, queue.size()), queue.end(),
            [](const DeferredGenericMemberBody& body) { return body.waitForNestStatics; }), queue.end());
}

bool MainListener::MustWaitForNestStatics(antlr4::ParserRuleContext* aggregate, const std::string& name)
{
        NestStaticFrame* frame = FindNestStaticFrame(aggregate, name);
        return frame != nullptr && frame->root != aggregate
            && (mutualNests_.count(frame->root) != 0
                || NestHasStaticMembers(const_cast<antlr4::ParserRuleContext*>(frame->root)));
}

antlr4::ParserRuleContext* MainListener::OutermostAggregateOf(const antlr4::tree::ParseTree* node)
{
        antlr4::ParserRuleContext* outermost = nullptr;
        for (auto* up = node; up != nullptr; up = up->parent)
            if (RuleAs<CFlatParser::StructDefinitionContext>(up) != nullptr
                || RuleAs<CFlatParser::ClassDefinitionContext>(up) != nullptr)
                outermost = const_cast<antlr4::ParserRuleContext*>(static_cast<const antlr4::ParserRuleContext*>(up));
        return outermost;
}

bool MainListener::NestHasStaticMembers(antlr4::ParserRuleContext* root)
{
        if (root == nullptr) return false;
        std::vector<antlr4::ParserRuleContext*> pending{ root };
        while (!pending.empty())
        {
            auto* aggregate = pending.back();
            pending.pop_back();
            auto scan = [&](auto* definition)
            {
                for (auto* decl : MemberDeclarations(definition))
                    if (ReadStaticTypeFacts(decl->declarationSpecifiers()).Static) return true;
                for (auto* nested : MemberStructDefinitions(definition)) pending.push_back(nested);
                for (auto* nested : MemberClassDefinitions(definition)) pending.push_back(nested);
                return false;
            };
            if (auto* structure = RuleAs<CFlatParser::StructDefinitionContext>(aggregate))
            {
                if (scan(structure)) return true;
            }
            else if (auto* classDefinition = RuleAs<CFlatParser::ClassDefinitionContext>(aggregate))
            {
                if (scan(classDefinition)) return true;
            }
        }
        return false;
}

void MainListener::EmitSharedStatics(antlr4::ParserRuleContext* owner, const std::string& ownerName,
        const SharedStaticMembers& statics,
        const std::vector<LLVMBackend::DeclTypeAndValue>& fields,
        const std::vector<LLVMBackend::BitfieldInfo>& bitfields)
{
        auto* compiler = Compiler();
        NestStaticFrame* frame = FindNestStaticFrame(owner, ownerName);
        const bool nestedOwner = frame != nullptr && frame->root != owner;
        if (frame != nullptr && !nestedOwner) frame->emitted = true;
        if (statics.Members.empty() && (nestedOwner || frame == nullptr || frame->pending.empty())) return;
        std::unordered_set<std::string> names;
        for (const auto& field : fields) names.insert(field.VariableName);
        for (const auto& bitfield : bitfields) names.insert(bitfield.Name);
        std::unordered_set<CFlatParser::DeclarationContext*> refused;
        std::vector<LLVMBackend::DeclTypeAndValue> recorded;
        for (size_t i = 0; i < statics.Members.size(); ++i)
        {
            if (names.insert(statics.Members[i].VariableName).second)
            {
                recorded.push_back(statics.Members[i]);
                continue;
            }
            LogErrorContext(statics.Declarations[i], std::format("redeclaration of field '{}' in '{}'",
                statics.Members[i].VariableName, ownerName));
            refused.insert(statics.Declarations[i]);
        }
        compiler->dataStructures[ownerName].SharedStatics = std::move(recorded);
        compiler->hasSharedStatics_ = true;
        // This owner's statics, in source order, queued with the nest's when there is an open frame.
        std::vector<NestStaticFrame::Pending> ours;
        const DeferredGenericMemberBody context
            = nestedOwner ? CaptureMemberContext(owner, ownerName) : DeferredGenericMemberBody{};
        for (auto* decl : statics.Declarations)
            if (!refused.contains(decl))
                ours.push_back({ decl, decl->getStart()->getStartIndex(), context });
        if (nestedOwner)
        {
            frame->pending.insert(frame->pending.end(), ours.begin(), ours.end());
            return;
        }
        std::vector<NestStaticFrame::Pending> ordered;
        if (frame != nullptr) ordered = std::move(frame->pending);
        frame = nullptr;
        ordered.insert(ordered.end(), ours.begin(), ours.end());
        std::stable_sort(ordered.begin(), ordered.end(),
            [](const NestStaticFrame::Pending& a, const NestStaticFrame::Pending& b)
            { return a.sourceIndex < b.sourceIndex; });
        const bool wasGlobalScope = global_scope;
        global_scope = true;
        const NestStaticFrame::Pending* previous = nullptr;
        for (const auto& entry : ordered)
        {
            // `static int a, b;` lists one declaration twice; two instances share a declaration.
            if (previous != nullptr && entry.decl == previous->decl
                && entry.context.ownerName == previous->context.ownerName) continue;
            previous = &entry;
            if (entry.context.ownerName.empty())
                ParseDeclaration(entry.decl, ownerName);
            else
                RunInMemberContext(entry.context, true,
                    [&]() { ParseDeclaration(entry.decl, entry.context.ownerName); });
        }
        global_scope = wasGlobalScope;
}

// The statics of an aggregate completed ahead are created at its own position, ahead of its members.
void MainListener::DeferSharedStatics(antlr4::ParserRuleContext* owner, const std::string& ownerName,
    const SharedStaticMembers& statics, const std::vector<LLVMBackend::DeclTypeAndValue>& fields,
    const std::vector<LLVMBackend::BitfieldInfo>& bitfields, size_t position, bool instance)
{
    NestStaticFrame* frame = FindNestStaticFrame(owner, ownerName);
    // A nested owner only queues its statics on the frame: nothing is created yet.
    if (frame != nullptr && frame->root != owner)
    {
        EmitSharedStatics(owner, ownerName, statics, fields, bitfields);
        return;
    }
    if (statics.Members.empty() && (frame == nullptr || frame->pending.empty())) return;
    std::vector<NestStaticFrame::Pending> nested;
    if (frame != nullptr) nested = std::move(frame->pending);
    DeferredGenericMemberBody deferred = CaptureMemberContext(owner, ownerName);
    deferred.kind = DeferredGenericMemberKind::DefaultConstructor;
    deferred.defaultConstructor = [this, owner, ownerName, statics, fields, bitfields, nested]()
    {
        NestFrameScope scope(*this, owner, ownerName, false);
        if (NestStaticFrame* reopened = FindNestStaticFrame(owner, ownerName))
            reopened->pending = nested;
        EmitSharedStatics(owner, ownerName, statics, fields, bitfields);
        if (aheadDeferredStatics_.erase(ownerName) != 0) QueueAheadRequestsAfter(ownerName);
    };
    if (instance)
    {
        pendingInstanceStatics_.insert({ ownerName, std::move(deferred) });
        return;
    }
    aheadDeferredStatics_.insert(ownerName);
    deferredGenericMemberBodies_.insert(deferredGenericMemberBodies_.begin() + position, std::move(deferred));
}

// The walk reaching an aggregate built ahead: its field types drain, its statics, then its members.
void MainListener::CompilePreparsedAggregate(const std::string& name)
{
    if (auto found = uncheckedInterfaces_.find(name); found != uncheckedInterfaces_.end())
        for (const auto& interfaceName : found->second)
            compilerLLVM->VerifyInterfaceImplementation(name, interfaceName);
    if (auto found = aheadRequests_.find(name); found != aheadRequests_.end())
    {
        const std::vector<PendingInstantiation> before = std::exchange(found->second.Before, {});
        QueueAheadRequests(before, true);
        if (!aheadDeferredStatics_.contains(name)) QueueAheadRequestsAfter(name);
    }
    ProcessDeferredGenericMemberBodies(0, false, name);
}

void MainListener::QueueAheadRequestsAfter(const std::string& name)
{
    auto found = aheadRequests_.find(name);
    if (found == aheadRequests_.end()) return;
    const std::vector<PendingInstantiation> after = std::move(found->second.After);
    aheadRequests_.erase(found);
    QueueAheadRequests(after, true);
}

bool MainListener::HasPendingInstanceStatics(const std::string& owner) const
{
    return pendingInstanceStatics_.count(owner) != 0;
}

// Every request for an instance passes here: one built ahead still owes its statics to the walk.
void MainListener::NoteInstanceRequest(const std::string& templateName, const std::vector<std::string>& typeArgs,
    const std::string& mangledName, antlr4::ParserRuleContext* site, bool pointerOnly)
{
    PendingInstantiation request;
    request.templateName = templateName;
    request.typeArgs = typeArgs;
    request.mangledName = mangledName;
    request.site = site;
    request.pointerOnly = pointerOnly;
    request.staticsOnly = true;
    if (layingOutAhead_)
    {
        if (aheadRequestOwner_.empty() || aheadRequestOwner_ == mangledName) return;
        AheadRequests& requests = aheadRequests_[aheadRequestOwner_];
        (aheadPastStatics_ || aheadOwnerIsInstance_ ? requests.After : requests.Before).push_back(std::move(request));
        return;
    }
    if (!aheadRequests_.contains(mangledName) && !HasPendingInstanceStatics(mangledName)) return;
    if (std::ranges::any_of(pendingInstantiations, [&](const PendingInstantiation& queued)
            { return queued.staticsOnly && queued.mangledName == mangledName; }))
        return;
    pendingInstantiations.push_back(std::move(request));
}

// A drain inside something built ahead, before its statics, takes what was queued so far with it.
void MainListener::NoteAheadDrain()
{
    if (!layingOutAhead_ || aheadPastStatics_ || aheadRequestOwner_.empty()) return;
    AheadRequests& requests = aheadRequests_[aheadRequestOwner_];
    requests.DrainsFirst = true;
    requests.Before.insert(requests.Before.end(), std::make_move_iterator(requests.After.begin()),
                           std::make_move_iterator(requests.After.end()));
    requests.After.clear();
}

// Asks again, at the walk, for what was asked while something was built ahead.
void MainListener::QueueAheadRequests(const std::vector<PendingInstantiation>& requests, bool drain)
{
    for (const auto& request : requests)
        NoteInstanceRequest(request.templateName, request.typeArgs, request.mangledName,
                            request.site, request.pointerOnly);
    if (!drain) return;
    auto savedSubstitutions = activeTypeSubstitutions;
    ProcessPendingInstantiations();
    activeTypeSubstitutions = savedSubstitutions;
}

// The walk's first need of an instance built ahead: drains where its own compile would, then makes
// its statics. What is only queued is picked up by the drain this runs in.
void MainListener::CreateAheadStatics(const std::string& owner)
{
    AheadRequests requests;
    if (auto found = aheadRequests_.find(owner); found != aheadRequests_.end())
    {
        requests = std::move(found->second);
        aheadRequests_.erase(found);
    }
    std::optional<DeferredGenericMemberBody> deferred;
    if (auto statics = pendingInstanceStatics_.find(owner); statics != pendingInstanceStatics_.end())
    {
        deferred = std::move(statics->second);
        pendingInstanceStatics_.erase(statics);
    }
    if (requests.DrainsFirst) QueueAheadRequests(requests.Before, true);
    if (deferred)
    {
        LLVMBackend::BuilderStateGuard savedState(Compiler());
        RunInMemberContext(*deferred, std::nullopt, [&]() { deferred->defaultConstructor(); });
    }
    if (!requests.DrainsFirst) QueueAheadRequests(requests.Before, false);
    QueueAheadRequests(requests.After, false);
}

// True when a terminal under `tree` spells the name of an active pack parameter.
static bool NamesActivePack(const antlr4::tree::ParseTree* tree,
    const EmptyFastMap<std::string, std::vector<std::string>>& packs)
{
    if (packs.empty()) return false;
    if (auto* terminal = dynamic_cast<const antlr4::tree::TerminalNode*>(tree))
        return packs.count(terminal->getSymbol()->getText()) != 0;
    if (auto* rule = dynamic_cast<const antlr4::ParserRuleContext*>(tree))
        for (auto* child : rule->children)
            if (NamesActivePack(child, packs)) return true;
    return false;
}

void MainListener::ParseStructDefinition(CFlatParser::StructDefinitionContext* ctx, const std::string& nameOverride, const std::string& namespaceName) {
        ResolvedMembersScope memberScope_(resolvedMembers_, (const void*)ctx);
        auto* compiler = Compiler(ctx);
        const size_t deferredBodiesAtEntry = deferredGenericMemberBodies_.size();
        auto decl = ctx->directDeclarator();
        std::string baseName = decl->getText();
        std::string structName;
        // Set for the whole instance: its inline bodies name their own instance (see SharedStaticOwnerAt).
        LLVMBackend::ActiveAggregateInstanceScope instanceScope(*compiler, ctx, nameOverride);

        // Apply nameOverride first (for generic instantiations), then namespace
        if (!nameOverride.empty())
        {
            structName = nameOverride;
        }
        else if (!namespaceName.empty())
        {
            structName = namespaceName + "." + baseName;
        }
        else
        {
            structName = baseName;
        }
        // Nested members of a nest with statics wait for them (see EmitSharedStatics).
        // A generic instance drained while completing a later aggregate compiles as usual.
        llvm::SaveAndRestore<bool> ahead(completingAhead_,
            nameOverride.empty() ? completingAhead_ : layingOutAhead_ && NestHasStaticMembers(ctx));
        llvm::SaveAndRestore<std::string> requestOwner(aheadRequestOwner_,
            layingOutAhead_ && !layoutOnly_ && (!nameOverride.empty() || aheadRequestOwner_.empty())
                ? structName : aheadRequestOwner_);
        llvm::SaveAndRestore<bool> pastStatics(aheadPastStatics_, nameOverride.empty() && aheadPastStatics_);
        // An instance queues its field types and drains them later; a plain aggregate drains first.
        llvm::SaveAndRestore<bool> ownerIsInstance(aheadOwnerIsInstance_,
            !nameOverride.empty() || aheadOwnerIsInstance_);
        if (layingOutAhead_ && aheadRequestOwner_ == structName) aheadRequests_[structName];
        NestFrameScope nestFrameScope(*this, ctx, structName, !nameOverride.empty());
        const bool deferNestBodies = MustWaitForNestStatics(ctx, structName);
        bool deferBodiesForIncompleteTypeArgument = !nameOverride.empty()
            && std::any_of(activeTypeSubstitutions.begin(), activeTypeSubstitutions.end(),
                [&](const auto& substitution)
                {
                    const auto& arg = substitution.second;
                    if (compiler->gts.scannedTypeNames.count(arg) == 0
                        || compiler->gts.scannedInterfaceNames.count(arg) != 0) return false;
                    auto found = compiler->dataStructures.find(arg);
                    return found != compiler->dataStructures.end() && found->second.StructType != nullptr
                        && found->second.StructType->isOpaque();
                });
        auto hasInstantiatedGenericAncestor = [&](std::string scope)
        {
            while (!scope.empty())
            {
                if (instantiatedGenerics.count(scope) != 0) return true;
                auto parent = aggregateParentScopes_.find(scope);
                if (parent == aggregateParentScopes_.end() || parent->second == scope) break;
                scope = parent->second;
            }
            return false;
        };
        const bool predeclareConcreteMembers = !nameOverride.empty()
            || hasInstantiatedGenericAncestor(namespaceName);
        // Until the layout of an instance is set, drains build only what it needs.
        llvm::SaveAndRestore pendingLayout(layoutPending_,
            !nameOverride.empty() || (layoutPending_ && predeclareConcreteMembers));
        llvm::SaveAndRestore onDemand(layoutsOnDemand_, layoutPending_);
        llvm::SaveAndRestore stopAtLayout(layoutOnly_, layoutOnly_ && predeclareConcreteMembers);
        // Bodies of inline aggregate fields, emitted once this instance has its layout.
        std::vector<InlineAggregateBody> inlineBodies;
        llvm::SaveAndRestore inlineTarget(inlineBodies_, predeclareConcreteMembers ? &inlineBodies : nullptr);
        const bool deferNestedBodiesForIncompleteParent = HasEnclosingAggregateContext(ctx)
            && LacksMembers(namespaceName);
        // Mid-definition marker: nested flushes below must not drain a pointer-only record that
        // names this struct, since its destructor and methods are not registered yet.
        struct BeingDefinedScope
        {
            std::unordered_set<std::string>& names;
            std::string name;
            bool owned;
            ~BeingDefinedScope() { if (owned) names.erase(name); }
        } beingDefined{ compiler->gts.structsBeingDefined, structName,
            compiler->gts.structsBeingDefined.insert(structName).second };
        // The full pass of an instance laid out before: its members are declared after its fields.
        const bool laidOutBefore = !layoutOnly_ && !nameOverride.empty() && !LacksMembers(structName)
            && compiler->GetDataStructureType(structName) != nullptr;
        if (laidOutBefore) membersUndeclared_.insert(structName);
        auto membersDeclared = llvm::make_scope_exit([&] { if (laidOutBefore) membersUndeclared_.erase(structName); });
        if (compiler->TrackAggregateDefinitionSite(structName, DefinitionSiteText(compiler, ctx),
                ctx->genericTypeParameters() != nullptr))
            LogErrorContext(ctx, std::format("redefinition of '{}'", baseName));
        if (nameOverride.empty() || !aggregateParentScopes_.contains(structName))
            aggregateParentScopes_[structName] = !namespaceName.empty()
                ? namespaceName : NamespaceNameFromContext(compiler, ctx);
        aggregateDefinitionContexts_[structName] = ctx;
        RegisterLexicalLocalTypeName(compiler, ctx, baseName);

        const auto rawAnnotations = ExtractAnnotations(ctx->annotationList());
        const auto baseClauses = BaseClauseIdentifiers(ctx);
        const bool hasCppAnnotation = std::any_of(rawAnnotations.begin(), rawAnnotations.end(),
            [](const auto& ann) { return ann.Name == "cpp"; });
        if (baseClauses.size() > 1)
        {
            Compiler(ctx)->LogErrorMessage("multiple bases are not supported yet");
            return;
        }
        const bool hasCppBase = !baseClauses.empty();
        const bool isCppStruct = hasCppBase || hasCppAnnotation;

        // A generic template is stored without emitting a C++ class. Its concrete instantiation
        // carries the substitutions and nameOverride used by the generated class path below.
        if (nameOverride.empty() && ctx->genericTypeParameters() != nullptr)
        {
            if (ctx->genericTypeParameters()->typeParameterList()->typeParameterEntry().empty())
                LogErrorContext(ctx, "generic definition needs at least one type parameter");
            RefuseConstTemplateParameters(ctx->genericTypeParameters());
            if (Compiler()->gts.scannedGenericInterfaceNames.count(structName) != 0
                || genericInterfaceTemplates.count(structName) != 0)
                LogErrorContext(ctx, std::format(
                    "generic struct '{}' conflicts with a generic interface of the same name",
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = structName })));
            std::vector<std::string> valueParams;
            std::vector<std::string> valueDefaults;
            auto typeParams = ParseGenericTypeParameters(ctx->genericTypeParameters(), &valueParams,
                                                         &valueDefaults);
            genericStructTemplates[structName] = ctx;
            if (HasEnclosingAggregateContext(ctx))
                genericLexicalAliasScopes_[structName] = compiler->aliasScopeStack_;
            // Origin marker: a template DECLARED in a core library file. Read by
            // IsBorrowingContainerElementSink so a user type of the same name is not mistaken
            // for the core container.
            if (Compiler()->CurrentSourceIsCoreLibrary())
                Compiler()->gts.coreGenericTemplates.insert(structName);
            else
                Compiler()->gts.coreGenericTemplates.erase(structName);
            Compiler()->gts.genericTemplateNamespace[structName] = Compiler()->GetCurrentNamespace();
            Compiler()->RevokeGenericInterfaceInstances(structName);
            genericStructTypeParams[structName] = typeParams;
            genericStructValueParams[structName] = valueParams;
            Compiler()->gts.genericStructValueDefaults[structName] = valueDefaults;
            genericStructConstraints[structName] = ParseWhereClause(ctx->whereClause());
            ValidateGenericAggregateAliasNames(ctx, structName);
            // Record which param (if any) is variadic - always the last one
            {
                auto entries = ctx->genericTypeParameters()->typeParameterList()->typeParameterEntry();
                bool hasPack = !entries.empty() && entries.back()->Ellipsis() != nullptr;
                genericStructPackIndex[structName] = hasPack ? (typeParams.size() - 1) : std::string::npos;
            }
            return;
        }

        ValidateAnonymousMemberNames(ResolveAggregateMembers(ctx));
        if (isCppStruct) compiler->RegisterCppStructName(structName);
        std::string cppBaseName;
        std::string cppBaseSpelling;
        size_t cppBaseOwnerGroup = static_cast<size_t>(-1);
        if (hasCppBase)
        {
            auto* base = baseClauses[0];
            const std::string baseSpelling = BaseSpecifierName(base);
            cppBaseName = baseSpelling;
            std::vector<std::string> typeArgs;
            std::string baseRequestName = baseSpelling;
            if (auto* generic = base->genericTypeParameters())
            {
                for (auto* entry : generic->typeParameterList()->typeParameterEntry())
                    typeArgs.push_back(ResolveTypeArgEntry(entry));
                for (const std::string& rawArg : typeArgs)
                {
                    const std::string arg = compiler->ResolveTypeAlias(rawArg);
                    std::string cxxArgSpelling;
                    if (arg == structName && !hasCppAnnotation)
                    {
                        Compiler(ctx)->LogErrorMessage(
                            "C++ template base '{}' uses CFlat type '{}'; declare it as a '[cpp] struct' to use it as a C++ template argument",
                            { baseSpelling, arg });
                        return;
                    }
                    if (compiler->CxxSpellingForCflatType(arg, cxxArgSpelling)
                        || (!compiler->IsKnownTypeName(arg) && arg != structName))
                        continue;
                    Compiler(ctx)->LogErrorMessage(
                        "C++ template base '{}' uses CFlat type '{}'; declare it as a '[cpp] struct' to use it as a C++ template argument",
                        { baseSpelling, arg });
                    return;
                }
                // A C++ alias template substitutes into its own argument pattern; the request
                // must then name the TARGET, because the arguments are now the target's.
                std::string aliasError;
                if (compiler->ApplyCxxAliasPattern(cppBaseName, typeArgs, &aliasError))
                    baseRequestName = cppBaseName;
                else if (!aliasError.empty())
                {
                    Compiler(ctx)->LogErrorMessage("{}", { aliasError });
                    return;
                }
                else
                    cppBaseName = compiler->ResolveGenericBaseAlias(cppBaseName);
                cppBaseName = MangledGenericName(cppBaseName, typeArgs);
            }
            else
            {
                cppBaseName = compiler->ResolveTypeAlias(cppBaseName);
                baseRequestName = compiler->ResolveTypeAlias(baseRequestName);
            }
            compiler->RecordCppStructBase(structName, cppBaseName);
            std::string baseError;
            if (baseSpelling.empty()
                || !compiler->TryRequestCxxType(baseRequestName, typeArgs, cppBaseName, baseError,
                                                /*deferIncompleteCodegen*/ true)
                || !compiler->IsCxxRecord(cppBaseName))
            {
                // Only a class carries an interface list; the advice names the fix, not the C++ rule.
                const std::string advice = compiler->IsInterfaceType(baseRequestName)
                    ? std::format("; a struct cannot implement interface '{}'; declare '{}' as a class",
                                  baseSpelling, structName)
                    : std::string{};
                Compiler(ctx)->LogErrorMessage(
                    "base '{}' of struct '{}' is not a C++ class{}", { baseSpelling, structName, advice });
                return;
            }
            compiler->EnsureCxxRecordProjected(cppBaseName, true);
            const auto* baseInfo = compiler->GetCxxClassInfo(cppBaseName);
            if (baseInfo == nullptr || !baseInfo->layoutRefusal.empty()
                || baseInfo->hasVirtualBases)
            {
                if (baseInfo != nullptr && !baseInfo->layoutRefusal.empty())
                    Compiler(ctx)->LogErrorMessage("{}", { baseInfo->layoutRefusal });
                else
                    Compiler(ctx)->LogErrorMessage("uses virtual inheritance, which is not supported yet");
                return;
            }
            if (!compiler->CxxSpellingForCflatType(cppBaseName, cppBaseSpelling))
            {
                Compiler(ctx)->LogErrorMessage(
                    "base '{}' of struct '{}' is not a C++ class", { baseSpelling, structName });
                return;
            }
            compiler->GetCxxTypeOwnerGroup(cppBaseName, cppBaseOwnerGroup);
        }

        // Re-emission guard: if this struct was already fully emitted via a transitive import,
        // CreateFunctionDefinition's duplicate-skip leaves the builder out of scope - skip the walk.
        {
            auto sd = compiler->GetDataStructure(structName);
            if (sd.StructType != nullptr && !sd.StructType->isOpaque())
            {
                if (auto* existing = compiler->GetFunction(structName);
                    existing != nullptr && compiler->FunctionHasDefinition(existing))
                {
                    if (compiler->IsVerbose())
                        std::cout << "[verbose]     skipping duplicate struct definition: " << structName << "\n";
                    return;
                }
            }
        }

        // Validate type-level annotations against the registry and record them for
        // annotationof(Type,"Ann"). [Capability(...)] is consumed once the members exist.
        auto structAnnotations = ParseAnnotationList(ctx->annotationList());
        if (hasCppBase && std::none_of(structAnnotations.begin(), structAnnotations.end(),
                                       [](const auto& ann) { return ann.Name == "cpp"; }))
            structAnnotations.push_back({ "cpp", {} });
        compiler->SetTypeAnnotations(structName, structAnnotations);

        if (compiler->IsVerbose())
            std::cout << "[verbose]     parse decl list: " << structName << "\n";

        LLVMBackend::AliasScopeGuard aliasScope(compiler);
        for (auto* nestedStruct : MemberStructDefinitions(ctx))
            if (nestedStruct->genericTypeParameters() != nullptr)
                ParseStructDefinition(nestedStruct, {}, structName);
        for (auto* nestedClass : MemberClassDefinitions(ctx))
            if (nestedClass->genericTypeParameters() != nullptr)
                ParseClassDefinition(nestedClass, {}, structName);
        CollectAggregateAliases(ctx, structName);
        for (auto* nestedStruct : MemberStructDefinitions(ctx))
            if (nestedStruct->genericTypeParameters() != nullptr)
            {
                const std::string key = structName + "." + nestedStruct->directDeclarator()->getText();
                auto it = genericStructTemplates.find(key);
                if (it != genericStructTemplates.end() && it->second == nestedStruct)
                    genericLexicalAliasScopes_[key] = compiler->aliasScopeStack_;
            }
        for (auto* nestedClass : MemberClassDefinitions(ctx))
            if (nestedClass->genericTypeParameters() != nullptr)
            {
                const std::string key = structName + "." + nestedClass->directDeclarator()->getText();
                auto it = genericClassTemplates.find(key);
                if (it != genericClassTemplates.end() && it->second == nestedClass)
                    genericLexicalAliasScopes_[key] = compiler->aliasScopeStack_;
            }
        compiler->SaveAggregateAliasScope(structName);
        RecordAggregateValueMembers(structName, ResolveAggregateMembers(ctx));

        // Nested bodies need the concrete owner's generic templates and static signatures.
        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto* func : MemberFunctionDefinitions(ctx))
            {
                if (func->genericTypeParameters() == nullptr
                    || (!FunctionDeclaresReturnType(func) && getFunctionName(func) == baseName))
                    continue;
                global_scope = false;
                if (func->genericTypeParameters()->typeParameterList()
                    ->typeParameterEntry().empty())
                    LogErrorContext(func->genericTypeParameters(),
                        "generic definition needs at least one type parameter");
                RefuseConstTemplateParameters(func->genericTypeParameters());
                const std::string key = structName + "." + getFunctionName(func);
                const std::string signature = GenericMemberTemplateSignature(func, compiler);
                const std::string scopeIdentity = "aggregate:" + structName;
                Compiler()->RecordGenericTemplateOrigin(key, signature, scopeIdentity,
                    func->getStart()->getLine(), func->getStart()->getCharPositionInLine());
                const size_t candidateIndex = Compiler()->gts.RegisterGenericFunctionTemplate(key, func);
                const std::string candidateKey =
                    GenericTemplateState::GenericFunctionCandidateKey(key, candidateIndex);
                Compiler()->gts.genericTemplateNamespace[candidateKey] = Compiler()->GetCurrentNamespace();
                if (candidateIndex == 0)
                    Compiler()->gts.genericTemplateNamespace[key] = Compiler()->GetCurrentNamespace();
                std::vector<std::string> valueParams;
                std::vector<std::string> valueDefaults;
                auto typeParams = ParseGenericTypeParameters(
                    func->genericTypeParameters(), &valueParams, &valueDefaults);
                genericFunctionTypeParams[candidateKey] = typeParams;
                genericFunctionValueParams[candidateKey] = valueParams;
                Compiler()->gts.genericFunctionValueDefaults[candidateKey] = valueDefaults;
                genericFunctionConstraints[candidateKey] = ParseWhereClause(func->whereClause());
                if (candidateIndex == 0)
                {
                    genericFunctionTypeParams[key] = typeParams;
                    genericFunctionValueParams[key] = valueParams;
                    Compiler()->gts.genericFunctionValueDefaults[key] = valueDefaults;
                    genericFunctionConstraints[key] = ParseWhereClause(func->whereClause());
                }
                const auto entries = func->genericTypeParameters()->typeParameterList()
                    ->typeParameterEntry();
                const bool hasPack = !entries.empty() && entries.back()->Ellipsis() != nullptr;
                Compiler()->gts.genericFunctionPackIndex[candidateKey] = hasPack
                    ? typeParams.size() - 1 : std::string::npos;
                if (candidateIndex == 0)
                    Compiler()->gts.genericFunctionPackIndex[key] = hasPack
                        ? typeParams.size() - 1 : std::string::npos;
            }
        }

        if (predeclareConcreteMembers)
        {
            for (auto* nestedStruct : MemberStructDefinitions(ctx))
                if (nestedStruct->genericTypeParameters() == nullptr)
                    compiler->CreateStructType(structName + "."
                        + nestedStruct->directDeclarator()->getText(), {});
            for (auto* nestedClass : MemberClassDefinitions(ctx))
                if (nestedClass->genericTypeParameters() == nullptr)
                    compiler->CreateStructType(structName + "."
                        + nestedClass->directDeclarator()->getText(), {});
            LLVMBackend::TypeAndValue outerType{ .TypeName = structName };
            AggregateTypeScopeGuard typeScope(structScopeStack, structName);
            PreDeclareInstantiationMembers(compiler, MemberFunctionDefinitions(ctx),
                baseName, structName, outerType, true);
        }

        // Process nested struct/class definitions before fields so their types are available
        std::vector<antlr4::ParserRuleContext*> nestedDefinitions;
        for (auto* nestedStruct : MemberStructDefinitions(ctx))
        {
            const std::string key = structName + "." + nestedStruct->directDeclarator()->getText();
            auto it = genericStructTemplates.find(key);
            if (nestedStruct->genericTypeParameters() == nullptr
                || it == genericStructTemplates.end() || it->second != nestedStruct)
                nestedDefinitions.push_back(nestedStruct);
        }
        for (auto* nestedClass : MemberClassDefinitions(ctx))
        {
            const std::string key = structName + "." + nestedClass->directDeclarator()->getText();
            auto it = genericClassTemplates.find(key);
            if (nestedClass->genericTypeParameters() == nullptr
                || it == genericClassTemplates.end() || it->second != nestedClass)
                nestedDefinitions.push_back(nestedClass);
        }
        {
            // This instance has no members yet: a nested definition builds only the instances it names.
            HeldInstances held(*this, predeclareConcreteMembers && !layoutOnly_ && !nestedDefinitions.empty());
            for (auto* nested : OrderNestedDefinitions(nestedDefinitions, structName, namespaceName))
                if (auto* nestedStruct = RuleAs<CFlatParser::StructDefinitionContext>(nested))
                    ParseStructDefinition(nestedStruct, {}, structName);
                else
                    ParseClassDefinition(RuleAs<CFlatParser::ClassDefinitionContext>(nested), {}, structName);
        }

        // Push scope so unqualified nested type names resolve (e.g. Inner -> Outer.Inner)
        structScopeStack.push_back(structName);

        // Arm the union-member rejection for `unique` (ValidateUniqueField). Placed after the
        // nested definitions above so an inner body is never judged by the enclosing body's kind.
        const bool isUnion = ctx->Union() != nullptr;
        UnionFieldDeclGuard unionCtx(inUnionFieldDecl_, isUnion);

        auto declarationList = MemberDeclarations(ctx);
        std::vector<llvm::Type*> types;

        // Queue generic types named by field declarations and initializers before they are emitted.
        // A declaration naming an active pack is skipped: its element types are not known yet.
        for (auto decl : declarationList)
            if (!NamesActivePack(decl, activePackSubstitutions))
                ScanAndQueueGenericTypeUses(decl, true, nullptr, false, false, true);
        // A generic instance only queues: the body it sits in is still being built.
        if (activeTypeSubstitutions.empty())
            ProcessPendingInstantiations();

        // Build field list, expanding pack fields (T... fieldName -> fieldName_0, fieldName_1, ...)
        std::vector<LLVMBackend::DeclTypeAndValue> declList;
        SharedStaticMembers sharedStatics;
        auto rejectNontrivialCxxUnionMember = [&](const LLVMBackend::DeclTypeAndValue& field,
                                                   antlr4::ParserRuleContext* fieldCtx) {
            if (!isUnion || field.Pointer || field.ElemPointer || field.IsArrayView) return;
            std::unordered_set<std::string> incompleteTypes;
            const std::string nontrivialType = FindNontrivialCxxTypeForUnionMember(field, incompleteTypes);
            if (nontrivialType.empty())
            {
                if (!incompleteTypes.empty())
                {
                    auto found = std::find_if(pendingNontrivialCxxUnionMembers_.begin(),
                        pendingNontrivialCxxUnionMembers_.end(), [&](const auto& pending) {
                            return pending.UnionName == structName
                                && pending.Field.VariableName == field.VariableName
                                && pending.Context == fieldCtx
                                && pending.UnionContext == ctx;
                        });
                    if (found == pendingNontrivialCxxUnionMembers_.end())
                        pendingNontrivialCxxUnionMembers_.push_back({
                            structName, field, fieldCtx, ctx, std::move(incompleteTypes) });
                }
                return;
            }
            LogErrorContext(fieldCtx, std::format(
                "union member '{}' has non-trivial C++ type '{}'; C++ class members with "
                "non-trivial special members in unions are not yet supported",
                field.VariableName,
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = nontrivialType })));
        };
        auto rejectFixedArrayMemberPrototype = [&](CFlatParser::DeclarationContext* decl) {
            auto* specs = decl->declarationSpecifiers();
            if (specs == nullptr || decl->initDeclaratorList() == nullptr) return;
            std::string element;
            for (auto* spec : specs->declarationSpecifier())
            {
                if (auto* dims = ArrayDimsOf(spec); dims != nullptr && !dims->assignmentExpression().empty())
                {
                    if (spec->typeSpecifier() != nullptr)
                        element = CanonicalDeclarationTypeName(specs->declarationSpecifier(), spec->typeSpecifier()->getText());
                    break;
                }
            }
            if (element.empty()) return;
            for (auto* init : decl->initDeclaratorList()->initDeclarator())
            {
                auto* declarator = init->declarator();
                if (declarator == nullptr
                    || (declarator->parameterTypeList() == nullptr && declarator->children.size() <= 1)) continue;
                LogErrorContext(decl, std::format(
                    "member '{}' cannot return the fixed array '{}[N]' by value; return a struct with the array as a field or take an out-parameter",
                    declarator->directDeclarator()->getText(), element));
            }
        };
        unsigned anonymousMemberIndex = 0;
        for (auto* member : ResolveAggregateMembers(ctx))
        {
            auto* decl = member->declaration();
            if (decl == nullptr)
            {
                if (member->anonymousAggregateMember() != nullptr
                    || member->nestedAggregateField() != nullptr)
                {
                    auto field = ParseInlineAggregateField(structName, member, anonymousMemberIndex);
                    rejectNontrivialCxxUnionMember(field, member);
                    declList.push_back(std::move(field));
                }
                continue;
            }
            rejectFixedArrayMemberPrototype(decl);
            std::string packParamName;
            if (decl->declarationSpecifiers())
            {
                for (auto* ds : decl->declarationSpecifiers()->declarationSpecifier())
                {
                    auto* ts = ds->typeSpecifier();
                    if (!ts || !ts->genericIdentifier() || ts->genericIdentifier()->genericTypeParameters()) continue;
                    auto* gid = ts->genericIdentifier();
                    if (!gid->Identifier()) continue;
                    std::string n = gid->Identifier()->getText();
                    if (activePackSubstitutions.count(n)) { packParamName = n; break; }
                }
            }

            if (packParamName.empty())
            {
                auto fields = ParseDeclarationList({decl});
                if (CollectSharedStatic(ctx, decl, fields, structName, declarationList, sharedStatics))
                    continue;
                for (auto& f : fields)
                {
                    rejectNontrivialCxxUnionMember(f, decl);
                    declList.push_back(f);
                }
                continue;
            }

            std::string baseFieldName;
            if (auto* idl = decl->initDeclaratorList())
                if (!idl->initDeclarator().empty())
                    if (auto* d = idl->initDeclarator()[0]->declarator())
                        if (auto* dd = d->directDeclarator())
                            baseFieldName = getDirectDeclName(dd);

            auto& packTypes = activePackSubstitutions.at(packParamName);
            auto savedPackItemSubst = activeTypeSubstitutions;
            for (size_t i = 0; i < packTypes.size(); i++)
            {
                activeTypeSubstitutions.Bind(packParamName, packTypes[i]);
                auto expanded = ParseDeclarationList({decl});
                for (auto& f : expanded)
                {
                    f.VariableName = baseFieldName + "_" + std::to_string(i);
                    rejectNontrivialCxxUnionMember(f, decl);
                    declList.push_back(f);
                }
            }
            activeTypeSubstitutions = savedPackItemSubst;
        }

        // Process lock field groups: each group annotates its fields with GuardedBy,
        // and registers member functions with the group's lock as a RequiredLock.
        for (auto* lfg : MemberLockFieldGroups(ctx))
        {
            // Also queue generic types used inside the group (a generic instance too).
            if (!NamesActivePack(lfg, activePackSubstitutions))
                ScanAndQueueGenericTypeUses(lfg, true, nullptr, false, false, true);

            // Extract the guardian name from the single lock arg expression.
            auto groupArgs = lfg->lockClause()->lockArgList()->expression();
            if (groupArgs.empty()) continue;
            std::string guardianName = GetLockArgCanonical(groupArgs[0]);

            for (auto* decl : lfg->declaration())
            {
                auto groupFields = ParseDeclarationList({decl});
                if (CollectSharedStatic(ctx, decl, groupFields, structName, declarationList, sharedStatics, true))
                    continue;
                for (auto& f : groupFields)
                {
                    if (!guardianName.empty() || f.Rare.engaged()) f.Rare.mut().GuardedBy = guardianName;
                    rejectNontrivialCxxUnionMember(f, decl);
                    declList.push_back(f);
                }
            }
        }

        auto incompleteEnclosingFieldType = [&](const LLVMBackend::DeclTypeAndValue& field) {
            if (!HasEnclosingAggregateContext(ctx)) return std::string{};
            auto* incomplete = compiler->FindIncompleteByValueAggregate(field, {}, false);
            if (incomplete == nullptr) return std::string{};
            std::string enclosingName = namespaceName;
            std::unordered_set<std::string> visited;
            while (!enclosingName.empty() && visited.insert(enclosingName).second
                && aggregateDefinitionContexts_.contains(enclosingName))
            {
                auto data = compiler->dataStructures.find(enclosingName);
                if (data != compiler->dataStructures.end()
                    && data->second.StructType == incomplete)
                    return enclosingName;
                auto parent = aggregateParentScopes_.find(enclosingName);
                if (parent == aggregateParentScopes_.end()
                    || !aggregateDefinitionContexts_.contains(parent->second)) break;
                enclosingName = parent->second;
            }
            return std::string{};
        };
        for (const auto& field : declList)
        {
            const std::string enclosingName = incompleteEnclosingFieldType(field);
            if (enclosingName.empty()) continue;
            const std::string enclosingType = SpellType(*compiler,
                LLVMBackend::TypeAndValue{ .TypeName = enclosingName });
            LogErrorContext(ctx, std::format(
                "nested field '{}' stores enclosing aggregate '{}' by value while it is incomplete; "
                "this can form a by-value cycle if the enclosing aggregate also stores this nested type. "
                "Use a pointer instead.", field.VariableName, enclosingType));
        }

        if (compiler->IsVerbose())
            std::cout << "[verbose]     decl list has " << declList.size() << " fields\n";

        // Reject two fields with the same name in one struct/union (C semantics). A duplicate would
        // overwrite the first field's entry in name->index lookups and silently shadow it. Anonymous
        // (C-interop) members carry an empty name and are skipped.
        {
            std::unordered_set<std::string> seenFields;
            for (const auto& f : declList)
                if (!f.VariableName.empty() && !seenFields.insert(f.VariableName).second)
                    LogErrorContext(ctx, std::format(
                        "redeclaration of field '{}' in '{}'", f.VariableName,
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = structName })));
        }

        // Bitfield packing: collapse runs of same-type bitfields into shared
        // storage slots BEFORE the constructor loop runs - the default ctor
        // emits one initializer per declList entry and the LLVM struct body
        // must match. The side-table goes into StructData.Bitfields.
        std::vector<LLVMBackend::BitfieldInfo> packedBitfields;
        bool anyBitfields = false;
        for (const auto& tv : declList) { if (tv.IsBitfield) { anyBitfields = true; break; } }
        if (anyBitfields)
            declList = compiler->PackBitfields(declList, packedBitfields, false);

        // Build the struct body before opening the constructor function so that
        // GetFunctionType can resolve the (sized) return type.  Initializer
        // expressions are evaluated later inside the constructor body.
        if (isCppStruct && isUnion)
        {
            Compiler(ctx)->LogErrorMessage("[cpp] struct cannot be a union");
            structScopeStack.pop_back();
            return;
        }

        if (compiler->IsVerbose())
            std::cout << "[verbose]     create struct type: " << structName << "\n";
        // Capture `struct alignas(N) S { ... }` BEFORE layout so the padding
        // member can be appended atomically.
        uint64_t userAlign = 0;
        if (auto* alignSpec = ctx->alignmentSpecifier())
            userAlign = ParseAlignmentSpecifier(alignSpec);
        llvm::StructType* structType;
        llvm::StructType* literalType = nullptr;
        // A by-value member still queued gets its layout first: this one is padded and sized from it.
        if (!LayOutByValueMembers(declList))
        {
            structScopeStack.pop_back();
            return;
        }
        if (isUnion)
        {
            ValidateUnionMemberDefaultInitializers(declList);
            // A union body is one array: an over-aligned member cannot get a pad slot, it
            // just raises the union's alignment (all members start at offset 0).
            structType = compiler->CreateUnionType(structName, declList, userAlign);
        }
        else if (isCppStruct)
        {
            uint64_t fieldAlign = 0;
            declList = compiler->PadFieldsForAlignment(declList, fieldAlign,
                anyBitfields ? &packedBitfields : nullptr);
            if (fieldAlign > userAlign) userAlign = fieldAlign;
            if (declList.empty())
            {
                LLVMBackend::DeclTypeAndValue storage;
                storage.TypeName = "u8";
                storage.ConstArraySize = 1;
                declList.push_back(std::move(storage));
            }
            std::vector<llvm::Type*> literalFields;
            for (const auto& field : declList)
            {
                auto* fieldType = compiler->GetType(field);
                if (fieldType == nullptr || !fieldType->isSized())
                {
                    Compiler(ctx)->LogErrorMessage(
                        "[cpp] struct '{}' has an unsized field '{}'; use a pointer",
                        { structName, field.VariableName });
                    structScopeStack.pop_back();
                    return;
                }
                literalFields.push_back(fieldType);
            }
            if (userAlign > 1)
            {
                auto* natural = llvm::StructType::get(*compiler->context, literalFields);
                const uint64_t size = compiler->module->getDataLayout().getTypeAllocSize(natural);
                const uint64_t padded = llvm::alignTo(size, userAlign);
                if (padded > size)
                    literalFields.push_back(llvm::ArrayType::get(compiler->builder->getInt8Ty(),
                                                                   padded - size));
            }
            literalType = llvm::StructType::get(*compiler->context, literalFields);
            structType = compiler->GetDataStructureType(structName);
        }
        else
        {
            // `alignas(N)` on a MEMBER: insert synthetic `__padN` slots so the member starts on
            // its boundary, and raise the struct's own alignment to the strictest member (which
            // also tail-pads sizeof). Runs after PackBitfields so indices stay in sync.
            uint64_t fieldAlign = 0;
            declList = compiler->PadFieldsForAlignment(declList, fieldAlign,
                anyBitfields ? &packedBitfields : nullptr, userAlign);
            if (fieldAlign > userAlign) userAlign = fieldAlign;
            structType = compiler->CreateStructType(structName, declList, userAlign,
                anyBitfields ? &packedBitfields : nullptr);
            // A struct with zero fields still needs a sized (non-opaque) type
            // so that alloca/sizeof work correctly (e.g. when passed via interface).
            if (structType->isOpaque())
                structType->setBody(llvm::ArrayRef<llvm::Type*>());
            compiler->FlushPendingFunctionDeclarations(false);
        }

        // Also in a layout alone: a holder built before this instance's members may cache the full destructor.
        if (!isCppStruct && !MemberDestructorDefinitions(ctx).empty()) PreRegisterDestructor(structName);
        PreRegisterInlineDestructors(inlineBodies);
        // If the user wrote an explicit no-arg constructor, skip the auto-generated one.
        // ParseConstructorDefinition will handle it later in the member function loop.
        bool hasBareNoArgCtor = [&]() {
            for (auto* f : MemberFunctionDefinitions(ctx))
                if (!FunctionDeclaresReturnType(f) && getFunctionName(f) == baseName && !f->parameterTypeList())
                    return true;
            return false;
        }();
        // An all-defaulted ctor is ALSO a no-arg ctor: its cutoff-0 wrapper claims the same
        // symbol, so emitting the synthetic one too collides (see AllParametersDefaulted).
        bool hasAllDefaultedCtor = !hasBareNoArgCtor && [&]() {
            for (auto* f : MemberFunctionDefinitions(ctx))
                if (!FunctionDeclaresReturnType(f) && getFunctionName(f) == baseName && AllParametersDefaulted(f->parameterTypeList()))
                    return true;
            return false;
        }();
        bool hasExplicitNoArgCtor = !isUnion && (hasBareNoArgCtor || hasAllDefaultedCtor);
        if (hasExplicitNoArgCtor && !isCppStruct)
            explicitNoArgConstructors_.insert(structName);
        // Known with the layout, as the no-arg fact: brace lists over it keep construct-then-replace.
        for (auto* f : MemberFunctionDefinitions(ctx))
            if (!FunctionDeclaresReturnType(f) && getFunctionName(f) == baseName)
                compiler->NoteUserConstructor(structName, hasExplicitNoArgCtor,
                                              f->constructorInitializerList() != nullptr, IsNoArgListConstructor(f));
        // [Capability(I, ...)] interfaces, known with the layout; diagnosed once the members exist.
        std::vector<std::string> capIfaces;
        for (const auto& ann : structAnnotations)
            if (ann.Name == "Capability")
                for (const auto& ifaceName : ann.Values)
                    if (compiler->HasInterface(ifaceName))
                        capIfaces.push_back(compiler->ResolveInterfaceName(ifaceName));
        if (!capIfaces.empty()) compiler->RegisterStructStaticInterfaces(structName, capIfaces);
        NoteDefaultedComparisons(MemberFunctionDefinitions(ctx), structName);
        if (layoutOnly_)
        {
            structScopeStack.pop_back();
            return;
        }
        layoutPending_ = false;
        if (laidOutBefore) membersUndeclared_.erase(structName);
        DeclareInlineAggregateMembers(inlineBodies);

        LLVMBackend::TypeAndValue returnType{ .TypeName = structName };
        auto functionList = MemberFunctionDefinitions(ctx);
        auto declaredFunctions = functionList;
        for (auto* group : MemberLockFieldGroups(ctx))
            for (auto* func : group->functionDefinition())
                declaredFunctions.push_back(func);
        // A static initializer that uses a queued instance (`Ot<T>.f()`) needs it whole, members included.
        const bool drainBeforeStatics = !nameOverride.empty() && !completingAhead_
            && StaticsNeedPendingInstances(sharedStatics);
        if (drainBeforeStatics)
        {
            PreDeclareInstantiationMembers(compiler, declaredFunctions, baseName, structName, returnType,
                false, true);
            // Only those: another one may use these statics.
            llvm::SaveAndRestore onlyNeeded(layoutPending_, true);
            auto savedSubst = activeTypeSubstitutions;
            ProcessPendingInstantiations();
            activeTypeSubstitutions = savedSubst;
        }
        if (nameOverride.empty())
            compiler->dataStructures[structName].StaticTraits = ComputeStaticTraits(compiler, ctx, structName);
        if (completingAhead_)
            DeferSharedStatics(ctx, structName, sharedStatics, declList, packedBitfields, deferredBodiesAtEntry,
                               !nameOverride.empty());
        else
            EmitSharedStatics(ctx, structName, sharedStatics, declList, packedBitfields);
        layoutsOnDemand_ = false;
        if (aheadRequestOwner_ == structName) aheadPastStatics_ = true;
        RecheckPendingNontrivialCxxUnionMembers(structName);
        if (deferBodiesForIncompleteTypeArgument)
            for (const auto& field : declList)
                if (!field.Pointer && !field.ElemPointer && !field.IsArrayView
                    && std::any_of(activeTypeSubstitutions.begin(), activeTypeSubstitutions.end(),
                        [&](const auto& substitution)
                        { return field.TypeName == substitution.second; }))
                {
                    deferBodiesForIncompleteTypeArgument = false;
                    break;
                }
        if (compiler->IsVerbose())
            std::cout << "[verbose]     create default ctor: " << structName << "\n";
        // Member functions of this struct. Pre-declare their signatures (for
        // instantiations) BEFORE the dependency flush below, so a sibling
        // instantiation pulled in by the flush can resolve calls back into this
        // type's methods to a forward declaration. See PreDeclareInstantiationMembers.
        bool deferUniqueDeleteBodies = false;
        if (compiler->IsCoreUniqueType(structName))
        {
            TypeSpelling spelling;
            if (DemangleType(*compiler, structName, spelling) && !spelling.args.empty())
            {
                deferUniqueDeleteBodies = LacksMembers(MangleType(*compiler, spelling.args[0]));
            }
        }
        auto hasDeleteExpression = [](antlr4::ParserRuleContext* member)
        {
            std::function<bool(antlr4::tree::ParseTree*)> findDelete = [&](antlr4::tree::ParseTree* node)
            {
                if (RuleAs<CFlatParser::DeleteExpressionContext>(node) != nullptr) return true;
                if (node == nullptr) return false;
                for (auto* child : node->children)
                    if (findDelete(child)) return true;
                return false;
            };
            return findDelete(member);
        };
        auto needsDeferredMemberBody = [&](antlr4::ParserRuleContext* member)
        {
            return deferBodiesForIncompleteTypeArgument
                || GenericMemberNeedsDeferredBody(member)
                || (deferUniqueDeleteBodies && hasDeleteExpression(member));
        };
        // Deferred even without statics in the nest, as for any incomplete type.
        const bool deferNestedInstanceBodies = !nameOverride.empty() && InDeepInstanceRecursion();
        auto deferredOnItsOwn = [&](antlr4::ParserRuleContext* member)
        {
            const bool otherwise = preparsingAggregateLayouts_
                || (deferNestedBodiesForIncompleteParent && GenericMemberNeedsDeferredBody(member))
                || (!nameOverride.empty() && needsDeferredMemberBody(member));
            deferringForDepth_ = !otherwise && deferNestedInstanceBodies;
            return otherwise || deferNestedInstanceBodies;
        };
        if (predeclareConcreteMembers && !drainBeforeStatics)
            PreDeclareInstantiationMembers(compiler, declaredFunctions, baseName, structName, returnType,
                false, true);
        if (nestFrameScope.open && !completingAhead_) CompileWaitingNestMembers(nestFrameScope.deferredAtEntry);
        // Flush any nested generic instantiations queued while parsing field declarations,
        // so their constructors exist before this struct's default constructor calls them.
        {
            auto savedSubst = activeTypeSubstitutions;
            ProcessPendingInstantiations();
            activeTypeSubstitutions = savedSubst;
        }
        for (const auto& body : inlineBodies) EmitInlineAggregateBody(body);
        if (!isCppStruct) compiler->NoteStructDefinitionWalked(structName, hasExplicitNoArgCtor);
        bool baseHasDefaultCtor = cppBaseName.empty();
        if (!cppBaseName.empty())
        {
            baseHasDefaultCtor = compiler->FindCxxDefaultCtor(cppBaseName) != nullptr;
            if (!baseHasDefaultCtor)
            {
                const auto* baseInfo = compiler->GetCxxClassInfo(cppBaseName);
                if (baseInfo != nullptr && !baseInfo->hasDeletedDefaultCtor
                    && (baseInfo->hasDefaultCtor
                        || (baseInfo->isAbstract && baseInfo->constructors.empty())))
                {
                    baseHasDefaultCtor = true;
                }
            }
        }
        const bool hasGeneratedNoArgCtor = !hasExplicitNoArgCtor && baseHasDefaultCtor;

        if (isCppStruct)
        {
            const std::string cxxName = CppStructCxxName(structName);
            const std::string shortName = CppStructThunkStem(structName);
            const uint64_t fieldBytes = compiler->module->getDataLayout().getTypeAllocSize(literalType);
            const uint64_t fieldAlign = std::max<uint64_t>(
                userAlign, std::max<uint64_t>(1,
                    compiler->module->getDataLayout().getABITypeAlign(literalType).value()));
            const bool hasGeneratedMove = cppBaseName.empty()
                || compiler->CxxBaseHasAccessibleMoveOrCopy(cppBaseName);
            uint64_t cxxFieldAlign = fieldAlign;
            if (!cppBaseName.empty())
            {
                LLVMBackend::TypeAndValue baseValue{ .TypeName = cppBaseName };
                if (auto* baseType = compiler->GetType(baseValue); baseType != nullptr)
                    cxxFieldAlign = std::max<uint64_t>(cxxFieldAlign,
                        compiler->module->getDataLayout().getABITypeAlign(baseType).value());
            }
            const std::string baseCxxName = cppBaseSpelling.empty() ? std::string()
                : (cppBaseSpelling.starts_with("::") ? cppBaseSpelling : "::" + cppBaseSpelling);
            std::string source = "namespace __cflat_user { struct " + shortName + "; }\n";
            source += "extern \"C\" {\n";
            auto appendParamSpelling = [&](const LLVMBackend::DeclTypeAndValue& param,
                                           std::string& out) -> bool {
                if (!compiler->CxxSpellingForCflatType(param.TypeName, out)) return false;
                const int depth = param.ValuePointerDepth();
                for (int i = 0; i < depth; ++i) out += " *";
                return true;
            };
            struct OverrideSourceInfo
            {
                CFlatParser::FunctionDefinitionContext* Function = nullptr;
                std::vector<LLVMBackend::DeclTypeAndValue> Params;
                LLVMBackend::CxxClassInfo::Method BaseMethod;
                std::string Name;
                std::string StableName;
            };
            auto sameOverrideType = [](const LLVMBackend::TypeAndValue& left,
                                       const LLVMBackend::TypeAndValue& right) {
                return left.TypeName == right.TypeName
                    && left.Pointer == right.Pointer
                    && left.ValuePointerDepth() == right.ValuePointerDepth()
                    && left.IsArrayView == right.IsArrayView
                    && left.IsRvalueRef == right.IsRvalueRef;
            };
            std::vector<OverrideSourceInfo> overrides;
            // Clang's raw "enum ns::(unnamed enum at ...)" names no type in generated C++: an unnamed
            // enum spells the alias CFlat knows it by (its own spelling when no alias is known).
            auto spellUnnamedEnum = [&](const std::string& raw, const LLVMBackend::TypeAndValue& cflat) {
                const size_t at = raw.find("(unnamed enum at ");
                if (at == std::string::npos) return raw;
                const std::string spelled = compiler->CxxUnnamedEnumTypeSpelling(cflat.TypeName);
                const size_t start = raw.rfind("enum ", at);
                size_t end = at;
                for (int depth = 0; end < raw.size(); ++end)
                    if (raw[end] == '(') ++depth;
                    else if (raw[end] == ')' && --depth == 0) break;
                if (spelled.empty() || start == std::string::npos || end >= raw.size()) return raw;
                return raw.substr(0, start) + spelled + raw.substr(end + 1);
            };
            struct CppMethodSourceInfo
            {
                std::vector<LLVMBackend::DeclTypeAndValue> Params;
                std::string ReturnSpelling;
                std::string Name;
                std::string StableName;
            };
            std::vector<CppMethodSourceInfo> cppMethods;
            std::map<std::string, size_t> cppMethodOrdinals;
            std::set<std::string> overrideNames;
            std::map<std::string, size_t> overrideOrdinals;
            if (hasCppBase)
            {
            for (auto* func : functionList)
            {
                if (!FunctionDeclaresReturnType(func)) continue;
                const std::string methodName = getFunctionName(func);
                const bool isOverride = HasSoftDeclarationSpecifier(
                    func->declarationSpecifiers(), "override");
                auto candidates = compiler->FindCxxBaseMethods(cppBaseName, methodName);
                if (!isOverride)
                {
                    for (const auto& candidate : candidates)
                        if (candidate.raw.isVirtual)
                            Compiler(func)->LogErrorMessage(
                                "hides virtual method '{}.{}'; add override",
                                { compiler->DisplayCxxClassName(candidate.ownerType), methodName });
                    continue;
                }
                if (candidates.empty())
                {
                    Compiler(func)->LogErrorMessage(
                        "is marked override but base '{}' has no virtual method named {}",
                        { cppBaseName, methodName });
                    continue;
                }
                std::vector<LLVMBackend::CxxClassInfo::Method> virtuals;
                const LLVMBackend::CxxClassInfo::Method* unspellable = nullptr;
                for (const auto& candidate : candidates)
                    if (candidate.raw.isVirtual)
                    {
                        if (candidate.spellable) virtuals.push_back(candidate);
                        else if (unspellable == nullptr) unspellable = &candidate;
                    }
                if (virtuals.empty())
                {
                    if (unspellable != nullptr)
                    {
                        Compiler(func)->LogErrorMessage(
                            "does not override '{}.{}' (its C++ signature has no CFlat spelling)",
                        { compiler->DisplayCxxClassName(unspellable->ownerType), methodName });
                        continue;
                    }
                    Compiler(func)->LogErrorMessage(
                        "is marked override but '{}.{}' is not virtual",
                        { compiler->DisplayCxxClassName(candidates.front().ownerType), methodName });
                    continue;
                }
                auto params = ParseParameterTypeList(func->parameterTypeList());
                auto returnValue = getFunctionReturnType(func);
                const LLVMBackend::CxxClassInfo::Method* matched = nullptr;
                for (const auto& candidate : virtuals)
                {
                    if (candidate.params.size() != params.size() + 1
                        || !sameOverrideType(candidate.ret, returnValue)) continue;
                    bool same = true;
                    for (size_t i = 0; i < params.size(); ++i)
                        if (!sameOverrideType(candidate.params[i + 1], params[i])) same = false;
                    if (same) { matched = &candidate; break; }
                }
                if (matched == nullptr)
                {
                    if (unspellable != nullptr)
                    {
                        Compiler(func)->LogErrorMessage(
                            "does not override '{}.{}' (its C++ signature has no CFlat spelling)",
                            { compiler->DisplayCxxClassName(unspellable->ownerType), methodName });
                        continue;
                    }
                    const auto& expected = virtuals.front();
                    std::vector<LLVMBackend::TypeAndValue> expectedParams(
                        expected.params.begin() + 1, expected.params.end());
                    std::string candidatesText;
                    for (const auto& candidate : virtuals)
                    {
                        if (!candidatesText.empty()) candidatesText += "; ";
                        std::vector<LLVMBackend::TypeAndValue> candidateParams(
                            candidate.params.begin() + 1, candidate.params.end());
                        candidatesText += std::format("'{}.{}' expected {}({})",
                            compiler->DisplayCxxClassName(candidate.ownerType), methodName,
                            SpellType(*compiler, candidate.ret),
                            DescribeParameterTypes(*compiler, candidateParams));
                    }
                    Compiler(func)->LogErrorMessage(
                        "does not override '{}.{}' (expected {}({}); candidates: {})",
                        { compiler->DisplayCxxClassName(expected.ownerType), methodName,
                          SpellType(*compiler, expected.ret),
                          DescribeParameterTypes(*compiler, expectedParams), candidatesText });
                    continue;
                }
                if (matched->raw.isFinal)
                {
                    Compiler(func)->LogErrorMessage(
                        "overrides '{}.{}' which is final",
                        { compiler->DisplayCxxClassName(matched->ownerType), methodName });
                    continue;
                }
                const size_t ordinal = overrideOrdinals[methodName]++;
                const std::string stable = "__cflat_ovr_" + shortName + "_" + methodName
                    + "_" + std::to_string(ordinal);
                std::vector<LLVMBackend::TypeAndValue> overrideParams;
                overrideParams.reserve(params.size());
                for (const auto& param : params) overrideParams.push_back(param);
                compiler->RegisterCppStructOverrideName(structName, methodName,
                                                         overrideParams, stable);
                overrideNames.insert(methodName);
                overrides.push_back({ func, std::move(params), *matched, methodName, stable });
            }
            for (const auto& pure : compiler->FindCxxBaseVirtualMethods(cppBaseName))
            {
                if (!pure.raw.isPureVirtual) continue;
                bool implemented = false;
                for (const auto& overrideInfo : overrides)
                {
                    if (overrideInfo.Name != pure.raw.name
                        || overrideInfo.BaseMethod.params.size() != pure.params.size()
                        || !sameOverrideType(overrideInfo.BaseMethod.ret, pure.ret))
                        continue;
                    bool sameSignature = true;
                    for (size_t i = 0; i < pure.params.size(); ++i)
                        if (!sameOverrideType(overrideInfo.BaseMethod.params[i], pure.params[i]))
                            sameSignature = false;
                    if (sameSignature)
                    {
                        implemented = true;
                        break;
                    }
                }
                if (!implemented)
                {
                    if (!pure.spellable)
                        Compiler(ctx)->LogErrorMessage(
                            "does not override pure virtual method '{}.{}' (its C++ signature has no CFlat spelling)",
                            { compiler->DisplayCxxClassName(pure.ownerType), pure.raw.name });
                    else
                        Compiler(ctx)->LogErrorMessage(
                            "does not override pure virtual method '{}.{}'",
                            { compiler->DisplayCxxClassName(pure.ownerType), pure.raw.name });
                }
            }
            }
            for (auto* func : functionList)
            {
                if (!FunctionDeclaresReturnType(func)
                    || func->genericTypeParameters() != nullptr
                    || isFunctionStatic(func)
                    || HasSoftDeclarationSpecifier(func->declarationSpecifiers(), "override"))
                    continue;
                const std::string methodName = getFunctionName(func);
                const bool helperIdentifier = !methodName.empty()
                    && (std::isalpha((unsigned char)methodName.front())
                        || methodName.front() == '_')
                    && std::all_of(methodName.begin() + 1, methodName.end(),
                        [](unsigned char ch) { return std::isalnum(ch) || ch == '_'; });
                if (!helperIdentifier) continue;
                // Based on cppreference's C++ keywords table; the later-standard additions are gated below.
                static const std::set<std::string> cxxKeywords = {
                    "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand",
                    "bitor", "bool", "break", "case", "catch", "char", "char16_t",
                    "char32_t", "class", "compl", "const", "constexpr", "const_cast",
                    "continue", "decltype", "default", "delete", "do", "double",
                    "dynamic_cast", "else", "enum", "explicit", "export", "extern",
                    "false", "float", "for", "friend", "goto", "if", "inline", "int",
                    "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq",
                    "nullptr", "operator", "or", "or_eq", "private", "protected", "public",
                    "register", "reinterpret_cast", "return", "short", "signed", "sizeof",
                    "static", "static_assert", "static_cast", "struct", "switch", "template",
                    "this", "thread_local", "throw", "true", "try", "typedef", "typeid",
                    "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
                    "wchar_t", "while", "xor", "xor_eq", "char8_t", "concept", "consteval",
                    "constinit", "co_await", "co_return", "co_yield", "requires"
                };
                static const std::set<std::string> cxx20Keywords = {
                    "char8_t", "concept", "consteval", "constinit", "co_await", "co_return",
                    "co_yield", "requires"
                };
                static const std::set<std::string> cxx26Keywords = { "contract_assert" };
                if (cxxKeywords.count(methodName) != 0
                    && (compiler->cppStandard_ != "c++17" && compiler->cppStandard_ != "gnu++17"
                        || cxx20Keywords.count(methodName) == 0)
                    || ((compiler->cppStandard_ == "c++26" || compiler->cppStandard_ == "gnu++26")
                        && cxx26Keywords.count(methodName) != 0)) continue;
                std::vector<LLVMBackend::DeclTypeAndValue> params;
                if (func->parameterTypeList() != nullptr)
                    params = ParseParameterTypeList(func->parameterTypeList());
                std::string returnSpelling;
                const auto returnType = getFunctionReturnType(func);
                if ((!returnType.Pointer && !returnType.IsRvalueRef
                     && compiler->IsCxxRecord(returnType.TypeName))
                    || !compiler->CxxSpellingForCflatType(returnType.TypeName, returnSpelling))
                    continue;
                const int returnDepth = returnType.ValuePointerDepth();
                for (int i = 0; i < returnDepth; ++i) returnSpelling += " *";
                if (returnType.IsRvalueRef) returnSpelling += " &&";
                bool spellable = true;
                for (auto& param : params)
                {
                    if (!param.Pointer && !param.IsRvalueRef
                        && compiler->IsCxxRecord(param.TypeName))
                    {
                        spellable = false;
                        break;
                    }
                    std::string spelling;
                    if (!appendParamSpelling(param, spelling))
                    {
                        spellable = false;
                        break;
                    }
                    const int depth = param.ValuePointerDepth();
                    if (depth == 0 && param.IsRvalueRef) spelling += " &&";
                    else if (depth == 0 && param.CxxConstRef()) spelling += " const&";
                }
                if (!spellable) continue;
                const size_t ordinal = cppMethodOrdinals[methodName]++;
                const std::string stable = "__cflat_mth_" + shortName + "_" + methodName
                    + "_" + std::to_string(ordinal);
                std::vector<LLVMBackend::TypeAndValue> methodParams;
                methodParams.reserve(params.size());
                for (const auto& param : params) methodParams.push_back(param);
                compiler->RegisterCppStructOverrideName(structName, methodName,
                                                         methodParams, stable);
                overrideNames.insert(methodName);
                cppMethods.push_back({ std::move(params), returnSpelling,
                                       methodName, stable });
            }
            struct ConstructorSourceInfo
            {
                CFlatParser::FunctionDefinitionContext* Function = nullptr;
                std::vector<LLVMBackend::DeclTypeAndValue> Params;
                size_t Index = 0;
                std::string BaseInitializer;
            };
            std::vector<ConstructorSourceInfo> constructors;
            auto isCppLiteral = [](const std::string& text, bool isStringLiteral) {
                if (text == "true" || text == "false") return true;
                if (isStringLiteral) return true;
                if (text.size() >= 2
                    && text.front() == '\'' && text.back() == '\'') return true;
                if (text.empty()) return false;
                size_t pos = (text[0] == '+' || text[0] == '-') ? 1 : 0;
                if (pos == text.size()) return false;
                auto integerSuffix = [](const std::string& suffix) {
                    return suffix.empty() || suffix == "u" || suffix == "U"
                        || suffix == "l" || suffix == "L" || suffix == "ll"
                        || suffix == "LL" || suffix == "ul" || suffix == "uL"
                        || suffix == "Ul" || suffix == "UL" || suffix == "lu"
                        || suffix == "lU" || suffix == "Lu" || suffix == "LU"
                        || suffix == "ull" || suffix == "uLL" || suffix == "Ull"
                        || suffix == "ULL" || suffix == "llu" || suffix == "llU"
                        || suffix == "LLu" || suffix == "LLU" || suffix == "z"
                        || suffix == "Z";
                };
                const bool hex = pos + 1 < text.size() && text[pos] == '0'
                    && (text[pos + 1] == 'x' || text[pos + 1] == 'X');
                if (hex) pos += 2;
                const size_t digitsBegin = pos;
                while (pos < text.size()
                       && (hex ? std::isxdigit((unsigned char)text[pos])
                               : std::isdigit((unsigned char)text[pos]))) ++pos;
                const bool beforeDot = pos != digitsBegin;
                bool dot = false;
                if (pos < text.size() && text[pos] == '.')
                {
                    dot = true;
                    ++pos;
                    const size_t afterDot = pos;
                    while (pos < text.size()
                           && (hex ? std::isxdigit((unsigned char)text[pos])
                                   : std::isdigit((unsigned char)text[pos]))) ++pos;
                    if (!beforeDot && pos == afterDot) return false;
                }
                if (!beforeDot && !dot) return false;
                bool exponent = false;
                const char exponentMarker = hex ? 'p' : 'e';
                if (pos < text.size()
                    && (text[pos] == exponentMarker
                        || text[pos] == static_cast<char>(exponentMarker - ('a' - 'A'))))
                {
                    exponent = true;
                    ++pos;
                    if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) ++pos;
                    const size_t exponentBegin = pos;
                    while (pos < text.size() && std::isdigit((unsigned char)text[pos])) ++pos;
                    if (pos == exponentBegin) return false;
                }
                const std::string suffix = text.substr(pos);
                if (hex && (dot || exponent))
                    return exponent && (suffix.empty() || suffix == "f" || suffix == "F"
                                        || suffix == "l" || suffix == "L");
                if (dot || exponent)
                    return suffix.empty() || suffix == "f" || suffix == "F"
                        || suffix == "l" || suffix == "L";
                return integerSuffix(suffix);
            };
            auto baseInitializerFor = [&](CFlatParser::FunctionDefinitionContext* func,
                                          const std::vector<LLVMBackend::DeclTypeAndValue>& params,
                                          std::string& result) {
                if (func->constructorInitializerList() == nullptr) return true;
                // An entry naming a member is refused; the rest name the base.
                CFlatParser::ConstructorInitializerContext* baseEntry = nullptr;
                for (auto* entry : func->constructorInitializerList()->constructorInitializer())
                {
                    const std::string name = CtorInitializerFieldName(entry);
                    if (!name.empty()
                        && (std::any_of(declList.begin(), declList.end(),
                                [&](const auto& field) { return field.VariableName == name; })
                            || std::any_of(packedBitfields.begin(), packedBitfields.end(),
                                [&](const auto& bitfield) { return bitfield.Name == name; })))
                    {
                        LogErrorContext(entry, std::format(
                            "a constructor initializer list cannot initialize the [cpp] struct field '{}' yet",
                            name));
                        return false;
                    }
                    if (baseEntry != nullptr)
                    {
                        LogErrorContext(entry, std::format("Duplicate field initializer for '{}'",
                            entry->baseSpecifier()->getText()));
                        return false;
                    }
                    baseEntry = entry;
                }
                if (baseEntry == nullptr) return true;
                auto* initializerBase = baseEntry->baseSpecifier();
                const std::string initializerSpelling = initializerBase->getText();
                std::string initializerName = BaseSpecifierName(initializerBase);
                std::vector<std::string> initializerArgs;
                if (auto* generic = initializerBase->genericTypeParameters())
                {
                    for (auto* entry : generic->typeParameterList()->typeParameterEntry())
                        initializerArgs.push_back(ResolveTypeArgEntry(entry));
                    const std::string spelledBase = initializerName;
                    const std::string enclosingScope = !structScopeStack.empty() ? structScopeStack.back()
                        : EnclosingAggregateScopeFromContext(compiler, generic);
                    initializerName = ResolveGenericTemplateSpellingAtScope(
                        compiler, spelledBase, initializerArgs, enclosingScope, generic, spelledBase, true);
                    compiler->CompleteCxxTemplateTypeArgs(initializerName, initializerArgs);
                    initializerName = MangledGenericName(initializerName, initializerArgs);
                }
                if (initializerName != cppBaseName)
                {
                    Compiler(func)->LogErrorMessage(
                        "base initializer names '{}' but the base class is '{}'",
                        { initializerSpelling, baseClauses[0]->getText() });
                    return false;
                }
                std::set<std::string> parameterNames;
                for (const auto& param : params)
                    if (!param.VariableName.empty()) parameterNames.insert(param.VariableName);
                std::vector<std::string> args;
                if (auto* list = baseEntry->argumentExpressionList())
                    for (auto* arg : list->argumentNamedExpression())
                    {
                        auto* assignment = arg->assignmentExpression();
                        const std::string text = assignment == nullptr ? arg->getText()
                                                                       : assignment->getText();
                        auto literalValue = StringLiteralExpressionValue(assignment);
                        if (literalValue.has_value() && literalValue->HasExpressionSegment)
                        {
                            LogErrorContext(assignment,
                                "C++ base initializer string literals cannot contain interpolation");
                            return false;
                        }
                        const bool isNarrowString = literalValue.has_value()
                            && literalValue->IsNarrow;
                        if (parameterNames.count(text) == 0
                            && !isCppLiteral(text, isNarrowString))
                        {
                            Compiler(func)->LogErrorMessage(
                                "base initializer arguments must be constructor parameters or literals");
                            return false;
                        }
                        std::string emittedText = text;
                        auto* unwrapped = assignment != nullptr
                            ? UnwrapInitializerParens(assignment) : nullptr;
                        auto* postfix = SolePostfixExpressionShape(unwrapped);
                        if (isNarrowString && postfix != nullptr)
                        {
                            auto* primary = postfix->primaryExpression();
                            emittedText.clear();
                            auto appendQuoted = [&](const std::string& value,
                                                    const std::string& prefix) {
                                emittedText += prefix + "\"";
                                for (unsigned char c : value)
                                {
                                    if (c == '\\') emittedText += "\\\\";
                                    else if (c == '"') emittedText += "\\\"";
                                    else if (c == '\n') emittedText += "\\n";
                                    else if (c == '\r') emittedText += "\\r";
                                    else if (c == '\t') emittedText += "\\t";
                                    else if (c < 0x20 || c >= 0x7f)
                                        emittedText += std::format("\\{:03o}", (unsigned int)c);
                                    else emittedText += static_cast<char>(c);
                                }
                                emittedText += "\"";
                            };
                            for (auto* literal : primary->StringLiteral())
                            {
                                const std::string spelling = literal->getText();
                                const bool rawLiteral = IsRawStringTokenSpelling(spelling);
                                const size_t quote = rawLiteral
                                    ? std::string::npos : spelling.find('"');
                                const std::string prefix = rawLiteral || quote == std::string::npos
                                    ? std::string() : spelling.substr(0, quote);
                                appendQuoted(ProcessRawText(spelling, literal, /*foldBraces=*/true), prefix);
                            }
                        }
                        args.push_back(std::move(emittedText));
                    }
                result = " : " + baseCxxName + "(";
                for (size_t i = 0; i < args.size(); ++i)
                    result += (i == 0 ? "" : ", ") + args[i];
                result += ")";
                return true;
            };
            size_t ctorIndex = 0;
            if (hasGeneratedNoArgCtor)
            {
                source += "void __cflat_ctor_" + shortName + "_0(" + cxxName + "* dst);\n";
                ctorIndex = 1;
            }
            for (auto* func : functionList)
            {
                if (FunctionDeclaresReturnType(func) || getFunctionName(func) != baseName)
                    continue;
                auto params = ParseParameterTypeList(func->parameterTypeList());
                source += "void __cflat_ctor_" + shortName + "_" + std::to_string(ctorIndex)
                       + "(" + cxxName + "* dst";
                bool valid = true;
                for (size_t i = 0; i < params.size(); ++i)
                {
                    std::string spelling;
                    if (!appendParamSpelling(params[i], spelling))
                    {
                        std::string displayType = params[i].TypeName;
                        if (auto* list = func->parameterTypeList()->parameterList())
                        {
                            const auto& declarations = list->parameterDeclaration();
                            if (i < declarations.size()
                                && declarations[i]->declarationSpecifiers() != nullptr)
                                displayType = declarations[i]->declarationSpecifiers()->getText();
                        }
                        Compiler(func)->LogErrorMessage(
                            "[cpp] struct constructor parameter '{}' has no C++ spelling",
                            { displayType });
                        valid = false;
                        break;
                    }
                    // A by-value C++ class parameter arrives by address: the caller's object, never a copy.
                    source += ", " + spelling
                           + (compiler->CxxCtorParamPassedByAddress(params[i]) ? " *" : " ")
                           + (params[i].VariableName.empty()
                              ? "p" + std::to_string(i) : params[i].VariableName);
                }
                // Not noexcept: a CFlat constructor body can let a C++ exception through.
                source += ");\n";
                if (!valid) break;
                std::string baseInitializer;
                if (!baseInitializerFor(func, params, baseInitializer)) break;
                constructors.push_back({ func, std::move(params), ctorIndex,
                                         std::move(baseInitializer) });
                ++ctorIndex;
            }
            if (hasGeneratedMove)
                source += "void __cflat_move_" + shortName + "(" + cxxName
                       + "* dst, " + cxxName + "* src) noexcept;\n";
            source += "void __cflat_dtor_" + shortName + "(" + cxxName + "* dst) noexcept;\n";
            auto isByValueCxxRecord = [&](const LLVMBackend::DeclTypeAndValue& param) {
                if (param.Pointer || param.PointerDepth != 0 || param.IsArrayView
                    || param.IsAlias || param.IsRvalueRef || param.CxxConstRef()
                    || param.IsCxxRefToPointer)
                    return false;
                return compiler->GetCxxClassInfo(param.TypeName) != nullptr;
            };
            // The wrapper passes its own parameter by reference unless the body needs a copy it
            // destroys itself (callee-destroyed ABI); then it forwards, or borrows if it cannot.
            auto isBorrowedCxxOverrideParam = [&](const LLVMBackend::DeclTypeAndValue& param) {
                return isByValueCxxRecord(param)
                    && (!compiler->CxxOverrideParamForwardsByValue(param.TypeName)
                        || compiler->CxxClassOverrideParamIsBorrowed(param.TypeName));
            };
            auto hasNonDestroyingEntry = [&](const auto& params) {
                return std::any_of(params.begin(), params.end(), [&](const auto& param) {
                    return compiler->CxxOverrideParamUsesNonDestroyingEntry(param);
                });
            };
            const bool hasByValueCxxRecordOverrideParam = std::any_of(
                overrides.begin(), overrides.end(), [&](const auto& overrideInfo) {
                    return std::any_of(overrideInfo.Params.begin(), overrideInfo.Params.end(),
                                       isByValueCxxRecord);
                });
            source += "}\n";
            if (hasByValueCxxRecordOverrideParam)
            {
                source += "template <class T> static decltype(auto) __cflat_forward_by_value_"
                    + shortName + "(T& value) { if constexpr (requires(T&& source) { "
                    "T(static_cast<T&&>(source)); }) return static_cast<T&&>(value); "
                    "else if constexpr (requires(const T& source) { T(source); }) "
                    "return static_cast<const T&>(value); else return static_cast<T&>(value); }\n";
                source += "template <class T, bool Borrowed> struct __cflat_override_param_"
                    + shortName + " { using type = T; };\n";
                source += "template <class T> struct __cflat_override_param_" + shortName
                    + "<T, true> { using type = T&; };\n";
                source += "template <class T, bool Borrowed> using __cflat_override_param_type_"
                    + shortName + " = typename __cflat_override_param_" + shortName
                    + "<T, Borrowed>::type;\n";
            }
            source += "extern \"C\" {\n";
            for (const auto& overrideInfo : overrides)
            {
                const auto& raw = overrideInfo.BaseMethod.raw;
                const auto& baseParams = overrideInfo.BaseMethod.params;
                source += spellUnnamedEnum(OverrideRetSpelling(raw), overrideInfo.BaseMethod.ret) + " "
                    + overrideInfo.StableName + "("
                    + (raw.isConst ? "const " : "") + cxxName + "*";
                for (size_t i = 1; i < raw.paramTypes.size(); ++i)
                {
                    const size_t paramIndex = i - 1;
                    std::string paramType = i < baseParams.size()
                        ? spellUnnamedEnum(OverrideParamSpelling(raw, i), baseParams[i]) : OverrideParamSpelling(raw, i);
                    if (paramIndex < overrideInfo.Params.size()
                        && isByValueCxxRecord(overrideInfo.Params[paramIndex]))
                    {
                        const bool borrowed = isBorrowedCxxOverrideParam(
                            overrideInfo.Params[paramIndex]);
                        paramType = "__cflat_override_param_type_" + shortName
                            + "<" + paramType + ", " + (borrowed ? "true" : "false") + ">";
                    }
                    source += ", " + paramType + " "
                        + (paramIndex < overrideInfo.Params.size()
                           && !overrideInfo.Params[paramIndex].VariableName.empty()
                           ? overrideInfo.Params[paramIndex].VariableName
                           : "p" + std::to_string(paramIndex));
                }
                source += ");\n";
                if (!hasNonDestroyingEntry(overrideInfo.Params)) continue;
                // `_nd`: forwarded by-value C++ parameters by reference, never destroyed here.
                source += spellUnnamedEnum(OverrideRetSpelling(raw), overrideInfo.BaseMethod.ret) + " "
                    + overrideInfo.StableName + "_nd(" + (raw.isConst ? "const " : "") + cxxName + "*";
                for (size_t i = 1; i < raw.paramTypes.size(); ++i)
                {
                    const size_t paramIndex = i - 1;
                    std::string paramType = i < baseParams.size()
                        ? spellUnnamedEnum(OverrideParamSpelling(raw, i), baseParams[i]) : OverrideParamSpelling(raw, i);
                    if (paramIndex < overrideInfo.Params.size()
                        && compiler->CxxOverrideParamUsesNonDestroyingEntry(overrideInfo.Params[paramIndex]))
                        paramType += "&";
                    else if (paramIndex < overrideInfo.Params.size()
                             && isByValueCxxRecord(overrideInfo.Params[paramIndex]))
                        paramType = "__cflat_override_param_type_" + shortName + "<" + paramType
                            + ", " + (isBorrowedCxxOverrideParam(overrideInfo.Params[paramIndex])
                                      ? "true" : "false") + ">";
                    source += ", " + paramType + " "
                        + (paramIndex < overrideInfo.Params.size()
                           && !overrideInfo.Params[paramIndex].VariableName.empty()
                           ? overrideInfo.Params[paramIndex].VariableName
                           : "p" + std::to_string(paramIndex));
                }
                source += ");\n";
            }
            for (const auto& method : cppMethods)
            {
                source += method.ReturnSpelling + " " + method.StableName + "("
                    + cxxName + "* self";
                for (size_t i = 0; i < method.Params.size(); ++i)
                {
                    std::string spelling;
                    appendParamSpelling(method.Params[i], spelling);
                    if (method.Params[i].IsRvalueRef) spelling += " &&";
                    else if (method.Params[i].CxxConstRef()) spelling += " const&";
                    source += ", " + spelling + " "
                        + (method.Params[i].VariableName.empty()
                           ? "p" + std::to_string(i) : method.Params[i].VariableName);
                }
                source += ");\n";
            }
            // Scalar operator new / delete the CFlat struct declares. C++ frees a D (unique<D>, delete)
            // through them, so the twin forwards to CFlat's own members (extern "C" thunks below).
            bool fwdNew = false, fwdDel = false, fwdDelSized = false, fwdDelUnusable = false;
            for (auto* func : functionList)
            {
                // Class operator new / delete are implicitly static ([class.free]), spelled or not.
                const std::string opName = getFunctionName(func);
                if (opName != "operator new" && opName != "operator delete") continue;
                const auto opParams = ParseParameterTypeList(func->parameterTypeList());
                auto isPtr = [](const LLVMBackend::DeclTypeAndValue& p) {
                    return p.PointerDepth > 0 || p.Pointer; };
                auto isSize = [&](const LLVMBackend::DeclTypeAndValue& p) {
                    return !isPtr(p) && (p.TypeName == "i64" || p.TypeName == "u64"); };
                if (opName == "operator new")
                    fwdNew |= opParams.size() == 1 && isSize(opParams[0]);
                else if (opParams.size() == 1 && isPtr(opParams[0]))
                    fwdDel = true;
                else if (opParams.size() == 2 && isPtr(opParams[0]))
                {
                    // Only the usual (void*, size_t) form forwards; any other sized delete becomes an
                    // inert non-usual twin so clang refuses unique<T> as it does for its own classes.
                    if (!isPtr(opParams[1]) && opParams[1].TypeName == compiler->SizeTypeSpelling())
                        fwdDelSized = true;
                    else
                        fwdDelUnusable = true;
                }
            }
            if (fwdNew) source += "void* __cflat_opnew_" + shortName + "(decltype(sizeof(0)) n);\n";
            if (fwdDel) source += "void __cflat_opdel_" + shortName + "(void* p);\n";
            if (fwdDelSized)
                source += "void __cflat_opdels_" + shortName + "(void* p, decltype(sizeof(0)) n);\n";
            source += "}\n";
            source += "namespace __cflat_user {\nstruct " + shortName + " final";
            if (!baseCxxName.empty()) source += " : public " + baseCxxName;
            source += " {\n";
            if (fwdNew)
                source += "    static void* operator new(decltype(sizeof(0)) n) { return __cflat_opnew_"
                    + shortName + "(n); }\n";
            if (fwdDel)
                source += "    static void operator delete(void* p) { __cflat_opdel_" + shortName + "(p); }\n";
            if (fwdDelSized)
                source += "    static void operator delete(void* p, decltype(sizeof(0)) n) { __cflat_opdels_"
                    + shortName + "(p, n); }\n";
            if (fwdDelUnusable)
                source += "    static void operator delete(void* p, int n) {}\n";
            std::set<std::pair<std::string, std::string>> inheritedUsing;
            for (const auto& method : cppMethods)
                for (const auto& candidate : compiler->FindCxxBaseMethods(cppBaseName, method.Name))
                {
                    // `using` on a private base member is ill-formed; it is not visible anyway.
                    if (candidate.raw.access == cflat_cinterop::AccessPrivate) continue;
                    std::string ownerSpelling;
                    if (compiler->CxxSpellingForCflatType(candidate.ownerType, ownerSpelling))
                        inheritedUsing.emplace(ownerSpelling, method.Name);
                }
            for (const auto& [owner, name] : inheritedUsing)
                source += "    using " + owner + "::" + name + ";\n";
            // C++ view of the CFlat storage (nslookup): a union of the byte block and a struct over the
            // same bytes. Primitive fields are declared by name at their CFlat offsets so a C++ base
            // template reads `self.value`; every other byte stays an opaque blob. Size and offset unchanged.
            static const std::set<std::string> viewPrimitives = {
                "bool", "char", "i8", "u8", "i16", "u16", "short", "i32", "int", "u32", "uint",
                "i64", "u64", "long", "ulong", "float", "double" };
            static const std::set<std::string> viewReserved = {
                "new", "delete", "class", "template", "this", "operator", "private", "public",
                "protected", "friend", "virtual", "explicit", "namespace", "typename", "using",
                "typeid", "try", "catch", "throw", "export", "mutable", "true", "false", "nullptr",
                "and", "or", "not", "xor", "decltype", "constexpr", "noexcept", "static_assert",
                "thread_local", "alignof", "alignas", "union", "struct", "auto", "inline", "typedef",
                "register", "signed", "unsigned", "volatile", "extern", "static", "sizeof", "default",
                "char8_t", "char16_t", "char32_t", "wchar_t", "concept", "requires", "co_await",
                "co_return", "co_yield", "consteval", "constinit", "reinterpret_cast", "static_cast",
                "const_cast", "dynamic_cast", "asm", "goto", "switch", "case", "break", "continue",
                "do", "while", "for", "if", "else", "return", "enum", "const", "short", "int", "long",
                "float", "double", "char", "void", "bool" };
            const llvm::StructLayout* literalLayout = compiler->module->getDataLayout().getStructLayout(literalType);
            std::string viewBody;
            bool anyViewField = false;
            uint64_t viewCursor = 0;
            int viewGap = 0;
            auto appendGap = [&](uint64_t bytes) {
                if (bytes == 0) return;
                viewBody += "            unsigned char __cflat_gap" + std::to_string(viewGap++)
                    + "[" + std::to_string(bytes) + "];\n";
            };
            for (size_t i = 0; i < declList.size(); ++i)
            {
                const auto& field = declList[i];
                const uint64_t offset = literalLayout->getElementOffset((unsigned)i);
                const uint64_t size = compiler->module->getDataLayout().getTypeAllocSize(compiler->GetType(field));
                appendGap(offset - viewCursor);
                viewCursor = offset;
                std::string spelling;
                if (!field.IsPadding && !field.VariableName.empty() && viewPrimitives.count(field.TypeName) != 0
                    && viewReserved.count(field.VariableName) == 0 && field.ValuePointerDepth() == 0
                    && field.ConstArraySize == 0 && !field.IsBitfield && !field.IsConstObject()
                    && !field.IsArrayView && !field.IsRvalueRef
                    && compiler->CxxSpellingForCflatType(field.TypeName, spelling))
                {
                    // An imported macro of the same name (errno, EOF, stdout) would rewrite the member,
                    // so under that macro the field stays an opaque blob of the same size and offset.
                    viewBody += "#if defined(" + field.VariableName + ")\n";
                    viewBody += "            alignas(" + std::to_string(compiler->module->getDataLayout()
                        .getABITypeAlign(compiler->GetType(field)).value()) + ") unsigned char __cflat_gap"
                        + std::to_string(viewGap++) + "[" + std::to_string(size) + "];\n";
                    viewBody += "#else\n";
                    viewBody += "            " + spelling + " " + field.VariableName + ";\n";
                    viewBody += "#endif\n";
                    anyViewField = true;
                }
                else
                    appendGap(size);
                viewCursor += size;
            }
            appendGap(literalLayout->getSizeInBytes() - viewCursor);
            source += "    union {\n";
            source += "        alignas(" + std::to_string(cxxFieldAlign) + ") unsigned char __cflat_fields["
                   + std::to_string(std::max<uint64_t>(1, fieldBytes)) + "];\n";
            if (anyViewField)
                source += "        struct {\n" + viewBody + "        };\n";
            source += "    };\n";
            if (hasGeneratedNoArgCtor)
                source += "    " + shortName + "() { __cflat_ctor_" + shortName + "_0(this); }\n";
            for (const auto& ctor : constructors)
            {
                source += "    " + shortName + "(";
                for (size_t i = 0; i < ctor.Params.size(); ++i)
                {
                    if (i != 0) source += ", ";
                    std::string spelling;
                    appendParamSpelling(ctor.Params[i], spelling);
                    source += spelling + " "
                           + (ctor.Params[i].VariableName.empty()
                              ? "p" + std::to_string(i) : ctor.Params[i].VariableName);
                    if (ctor.Params[i].DefaultValue != nullptr)
                        source += " = " + ctor.Params[i].DefaultValue->getText();
                }
                source += ")" + ctor.BaseInitializer + " { __cflat_ctor_" + shortName + "_"
                       + std::to_string(ctor.Index) + "(this";
                for (size_t i = 0; i < ctor.Params.size(); ++i)
                {
                    const std::string name = ctor.Params[i].VariableName.empty()
                        ? "p" + std::to_string(i) : ctor.Params[i].VariableName;
                    // Never `&name`: the class may overload unary &.
                    source += ", " + (compiler->CxxCtorParamPassedByAddress(ctor.Params[i])
                                      ? "__builtin_addressof(" + name + ")" : name);
                }
                source += "); }\n";
            }
            source += "    " + shortName + "(const " + shortName + "&) = delete;\n";
            source += "    " + shortName + "& operator=(const " + shortName + "&) = delete;\n";
            source += "    " + shortName + "(" + shortName + "&& src) noexcept";
            if (!baseCxxName.empty() && hasGeneratedMove)
                source += " : " + baseCxxName
                    + "(static_cast<" + baseCxxName + "&&>(src))";
            if (!hasGeneratedMove)
                source += " = delete;";
            else
                source += " { __cflat_move_" + shortName + "(this, &src); }";
            source += "\n";
            source += "    " + shortName + "& operator=(" + shortName + "&&) = delete;\n";
            source += "    ~" + shortName + "() { __cflat_dtor_" + shortName + "(this); }\n";
            for (const auto& overrideInfo : overrides)
            {
                const auto& raw = overrideInfo.BaseMethod.raw;
                const auto& baseParams = overrideInfo.BaseMethod.params;
                source += "    " + spellUnnamedEnum(OverrideRetSpelling(raw), overrideInfo.BaseMethod.ret) + " "
                    + overrideInfo.Name + "(";
                for (size_t i = 1; i < raw.paramTypes.size(); ++i)
                    source += (i == 1 ? "" : ", ")
                        + (i < baseParams.size() ? spellUnnamedEnum(OverrideParamSpelling(raw, i), baseParams[i])
                                                 : OverrideParamSpelling(raw, i)) + " "
                        + (i - 1 < overrideInfo.Params.size()
                           && !overrideInfo.Params[i - 1].VariableName.empty()
                           ? overrideInfo.Params[i - 1].VariableName
                           : "p" + std::to_string(i - 1));
                source += ")" + std::string(raw.isConst ? " const" : "")
                    + (raw.isNoexcept ? " noexcept" : "") + " override { ";
                if (raw.retType != "void") source += "return ";
                const bool nonDestroying = hasNonDestroyingEntry(overrideInfo.Params);
                source += overrideInfo.StableName + (nonDestroying ? "_nd" : "") + "(this";
                for (size_t i = 0; i < overrideInfo.Params.size(); ++i)
                {
                    const auto& param = overrideInfo.Params[i];
                    const std::string paramName = param.VariableName.empty()
                        ? "p" + std::to_string(i) : param.VariableName;
                    source += ", ";
                    if (isByValueCxxRecord(param))
                    {
                        if (isBorrowedCxxOverrideParam(param)
                            || compiler->CxxOverrideParamUsesNonDestroyingEntry(param))
                            source += paramName;
                        else
                            source += "__cflat_forward_by_value_" + shortName
                                + "(" + paramName + ")";
                    }
                    else
                        source += paramName;
                }
                source += "); }\n";
            }
            for (const auto& method : cppMethods)
            {
                source += "    " + method.ReturnSpelling + " " + method.Name + "(";
                for (size_t i = 0; i < method.Params.size(); ++i)
                {
                    if (i != 0) source += ", ";
                    std::string spelling;
                    appendParamSpelling(method.Params[i], spelling);
                    if (method.Params[i].IsRvalueRef) spelling += " &&";
                    else if (method.Params[i].CxxConstRef()) spelling += " const&";
                    source += spelling + " " + (method.Params[i].VariableName.empty()
                        ? "p" + std::to_string(i) : method.Params[i].VariableName);
                }
                source += ") { ";
                if (method.ReturnSpelling != "void") source += "return ";
                source += method.StableName + "(this";
                for (size_t i = 0; i < method.Params.size(); ++i)
                    source += ", " + (method.Params[i].VariableName.empty()
                        ? "p" + std::to_string(i) : method.Params[i].VariableName);
                source += "); }\n";
            }
            source += "};\n}\n";
            for (auto& field : declList)
                field.IsCflatOwned = true;
            compiler->RegisterGeneratedCxxOverrideNames(structName, overrideNames);
            std::string requestError;
            if (!compiler->RequestGeneratedCxxType(structName, cxxName, source, literalType,
                                                   declList, requestError, cppBaseOwnerGroup,
                                                   overrideNames))
            {
                if (requestError.empty())
                    Compiler(ctx)->LogErrorMessage("generated [cpp] struct could not be registered");
                else
                    Compiler(ctx)->LogErrorMessage("{}", { requestError });
                structScopeStack.pop_back();
                return;
            }
            compiler->RegisterCppStructProtectedBaseMembers(structName);
            for (const auto& [typeName, error] : compiler->RetryTentativeCxxTypesFor(structName))
                Compiler(ctx)->LogErrorMessage("C++ type '{}' could not be parsed: {}",
                                               { typeName, error });
            if (compiler->IsVerbose())
                std::cout << "[verbose] generated C++ for " << structName << ":\n" << source;
            if (hasGeneratedMove)
                EmitCppStructMoveThunk(ctx, structName);
            if (hasGeneratedNoArgCtor)
                EmitCppStructConstructorThunk(ctx, nullptr, structName,
                                              compiler->GetDataStructure(structName).StructFields,
                                              {}, 0);
            if (MemberDestructorDefinitions(ctx).empty())
                EmitCppStructDestructorThunk(ctx, structName);

            const bool writtenCtor = std::any_of(functionList.begin(), functionList.end(),
                [&](auto* func) {
                    return !FunctionDeclaresReturnType(func) && getFunctionName(func) == baseName;
                });
            if (hasGeneratedNoArgCtor && !hasCppBase && !writtenCtor)
            {
                braceAggregateCppStructs_.insert(structName);
                EmitFieldDefaultFunctions(structName, compiler->GetDataStructureType(structName),
                                          compiler->GetDataStructure(structName).StructFields);
            }

            PrepareLaterCppStructDefinitions(ctx, namespaceName);
        }

        // Create default constructor (skipped when user provides an explicit no-arg ctor)
        auto emitDefaultCtor = [=, this]() mutable
        {
        if (!isCppStruct && !hasExplicitNoArgCtor)
        {
            auto funcDef = compiler->CreateFunctionDefinition(structName, returnType, {});
            ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);

            // A native ctor result (closure fields) is in its final slot too: fields build there.
            const bool sretCtor = !isUnion && (compiler->ReturnsViaInPlaceSret(structName)
                    || compiler->IsNativeValueConstructor(structName, returnType, {}))
                && compiler->currentFunctionAbiRecipe.retSlot.kind
                    == LLVMBackend::AbiSlot::SRetReturn;
            // T407: a by-value ctor result is copied out of the ctor's frame; an in-place one is refused
            // only without a closure field. Both decided at module end: a field's ctor may come later.
            if (!isUnion && (!sretCtor || compiler->IsInPlaceConstructedStruct(structName)))
                compiler->NoteThisClosureCopySite(structName, LLVMBackend::ThisClosureCopyKind::CtorReturn,
                                                  sretCtor);
            // A field default naming a member (field or method) runs against the object under
            // construction, so that default is built in place below.
            bool usesImplicitMember = false;
            auto namesMember = [&](const std::string& memberName) {
                const bool fieldName = std::any_of(declList.begin(), declList.end(),
                    [&](const auto& field) { return field.VariableName == memberName; });
                const bool methodName = std::any_of(functionList.begin(),
                    functionList.end(), [&](auto* function) {
                        return getFunctionName(function) == memberName;
                    });
                return fieldName || methodName
                    || DeclaresBitfieldNamed(compiler, structName, memberName);
            };
            // A brace default ('P p { v = a }', 'int b { rd() }') names members the same way.
            usesImplicitMember = FieldDefaultsNameMember(declList, namesMember);

            // Member-naming defaults with a field built in its slot take the slot-wise path too.
            const bool implicitInSlot = sretCtor && usesImplicitMember
                && compiler->IsInPlaceConstructedStruct(structName) && HasNativeInPlaceField(declList);
            if (isUnion)
            {
                EmitUnionDefaultConstructorBody(ctx, structName, structType, declList);
            }
            else if (sretCtor && (implicitInSlot || !(usesImplicitMember
                         && compiler->IsInPlaceConstructedStruct(structName))))
            {
                // A classified struct is built in the caller's sret slot, each C++ field
                // constructed in place (plan cflat-struct-nontrivial-cxx-fields phase 2).
                llvm::Value* sretDest = compiler->currentFunction->getArg(
                    compiler->SRetArgIndex(compiler->currentFunctionAbiRecipe));
                if (usesImplicitMember)
                {
                    LLVMBackend::TypeAndValue thisTv;
                    thisTv.TypeName = structName;
                    thisTv.VariableName = structName + "__";
                    thisTv.Pointer = true;
                    compiler->RegisterThisPointer(thisTv, sretDest, structType);
                }
                EmitAggregateFieldInitialization(structName, structType, declList, SIZE_MAX,
                                                 sretDest, nullptr, false, usesImplicitMember);
                compiler->CreateReturnCall(nullptr);
            }
            else
            {
                // Field default computation and conversion, shared by both paths below.
                // A field initializer that unwinds destroys the fields already built.
                LLVMBackend::UnwindPartialScope partialFields(*compiler);
                if (usesImplicitMember)
                {
                    // A default naming a member runs against the object under construction, as an
                    // explicit ctor does: each field is stored in declaration order, so later
                    // defaults and methods see earlier fields and writes through `this` persist.
                    // An in-place type runs them in the caller's sret slot itself.
                    llvm::Value* fieldDefaultsThis = sretCtor
                        ? (llvm::Value*)compiler->currentFunction->getArg(
                            compiler->SRetArgIndex(compiler->currentFunctionAbiRecipe))
                        : compiler->AllocaAtEntry(structType, nullptr,
                                                  structName + "__field_defaults");
                    compiler->builder->CreateStore(llvm::Constant::getNullValue(structType),
                                                   fieldDefaultsThis);
                    LLVMBackend::TypeAndValue thisTv;
                    thisTv.TypeName = structName;
                    thisTv.VariableName = structName + "__";
                    thisTv.Pointer = true;
                    compiler->RegisterThisPointer(thisTv, fieldDefaultsThis, structType);
                    for (size_t fieldIndex = 0; fieldIndex < declList.size(); ++fieldIndex)
                    {
                        bool fieldSrcUnsigned = false;
                        llvm::Value* rvalue = ComputeAggregateFieldDefault(
                            structName, structType, declList, fieldIndex, fieldSrcUnsigned,
                            fieldDefaultsThis);
                        rvalue = ResolveAggregateFieldValue(
                            structType, declList, fieldIndex, rvalue, fieldSrcUnsigned);
                        if (rvalue != nullptr)
                            compiler->builder->CreateStore(rvalue,
                                compiler->builder->CreateStructGEP(structType, fieldDefaultsThis,
                                                                   (unsigned)fieldIndex));
                    }
                    partialFields.Release();

                    // close constructor.
                    compiler->CreateReturnCall(sretCtor ? nullptr
                        : compiler->builder->CreateLoad(structType, fieldDefaultsThis));
                }
                else
                {
                    // Seed with zero (not undef) so fields lacking an explicit initializer read as
                    // 0/null after `= default` / `= {}` instead of leaking stack garbage. Fields that
                    // do have an initializer are overwritten by CreateInsertValue below, so a
                    // fully-initialized struct optimizes to the same IR as the old undef seed.
                    llvm::Value* structVal = llvm::Constant::getNullValue(structType);
                    // Where observable, each field is complete before the next default runs.
                    const bool ordered = NeedsDeclarationOrderConstruction(structName);
                    std::vector<llvm::Value*> initializers(declList.size(), nullptr);
                    std::vector<char> initializerUnsigned(declList.size(), 0);
                    auto compute = [&](size_t fieldIndex) {
                        bool fieldSrcUnsigned = false;
                        initializers[fieldIndex] = ComputeAggregateFieldDefault(
                            structName, structType, declList, fieldIndex, fieldSrcUnsigned);
                        initializerUnsigned[fieldIndex] = fieldSrcUnsigned ? 1 : 0;
                    };
                    for (size_t fieldIndex = 0; !ordered && fieldIndex < declList.size(); ++fieldIndex)
                        compute(fieldIndex);
                    for (size_t fieldIndex = 0; fieldIndex < declList.size(); ++fieldIndex)
                    {
                        if (ordered) compute(fieldIndex);
                        llvm::Value* rvalue = ResolveAggregateFieldValue(
                            structType, declList, fieldIndex, initializers[fieldIndex],
                            initializerUnsigned[fieldIndex] != 0);
                        if (rvalue != nullptr)
                            structVal = compiler->CreateInsertValue(structVal, rvalue, (unsigned)fieldIndex);
                    }
                    partialFields.Release();

                    // close constructor.
                    compiler->CreateReturnCall(structVal);
                }
            }

            // Pop the stack
            compiler->CreateBlockBreak(nullptr, true);
            if (!isUnion) EmitFieldDefaultFunctions(structName, structType, declList);
        } // end if (!hasExplicitNoArgCtor)
        };
        // A nested struct's default ctor may name the nest's statics (`int k = n + 1`).
        // Completed ahead: field defaults may name globals declared above this aggregate.
        // In the early layout pass nothing its defaults mention need be there yet.
        if (deferNestBodies || completingAhead_
            || (preparsingAggregateLayouts_ && nameOverride.empty() && !isCppStruct
                && !HasEnclosingAggregateContext(ctx)))
        {
            // Holders compiled before the body must find the constructor, or they zero-fill.
            if (!isCppStruct && !hasExplicitNoArgCtor)
                compiler->CreateFunctionDeclaration(structName, returnType, {});
            DeferredGenericMemberBody deferred = CaptureMemberContext(ctx, structName);
            deferred.kind = DeferredGenericMemberKind::DefaultConstructor;
            deferred.waitForNestStatics = deferNestBodies;
            deferred.defaultConstructor = emitDefaultCtor;
            deferredGenericMemberBodies_.push_back(std::move(deferred));
        }
        else emitDefaultCtor();

        // Register struct fields in LSP index for dot-completion
        if (auto* s = compiler->GetSymbolSink())
        {
            auto sd = compiler->GetDataStructure(structName);
            for (const auto& field : sd.StructFields)
            {
                if (field.VariableName.empty() || field.IsPadding
                    || field.IsAnonymousMember) continue;
                std::string annSig;
                for (const auto& ann : field.Annotations)
                {
                    annSig += "[" + ann.Name;
                    if (!ann.Value.empty()) annSig += "(" + ann.Value + ")";
                    annSig += "] ";
                }
                std::string typeSig = SpellTypeForSymbolDump(*compiler, field);
                LLVMBackend::TypeAndValue ownerType;
                ownerType.TypeName = structName;
                const std::string displayFieldName = SpellType(*compiler, ownerType) + "." + field.VariableName;
                s->Register(SymbolKind::Field, structName + "." + field.VariableName,
                            compiler->GetSourceFilePath(),
                            (int)ctx->getStart()->getLine(),
                            (int)ctx->getStart()->getCharPositionInLine(),
                            annSig + typeSig + " " + displayFieldName, {}, {}, displayFieldName);
            }
            std::unordered_set<std::string> promoted;
            std::function<void(const std::string&)> registerPromoted = [&](const std::string& nestedName)
            {
                const auto nested = compiler->GetDataStructure(nestedName);
                for (const auto& field : nested.StructFields)
                {
                    if (field.IsAnonymousMember)
                    {
                        registerPromoted(field.TypeName);
                        continue;
                    }
                    if (field.VariableName.empty() || !promoted.insert(field.VariableName).second) continue;
                    LLVMBackend::TypeAndValue ownerType{ .TypeName = structName };
                    const std::string displayName = SpellType(*compiler, ownerType)
                        + "." + field.VariableName;
                    s->Register(SymbolKind::Field, structName + "." + field.VariableName,
                        compiler->GetSourceFilePath(), (int)ctx->getStart()->getLine(),
                        (int)ctx->getStart()->getCharPositionInLine(),
                        SpellTypeForSymbolDump(*compiler, field) + " " + displayName,
                        {}, {}, displayName);
                }
            };
            for (const auto& field : sd.StructFields)
                if (field.IsAnonymousMember)
                    registerPromoted(field.TypeName);
        }

        // Member function signatures were pre-declared above (before the flush).

        {
            GlobalScopeGuard scopeGuard(global_scope);
            size_t cppCtorIndex = hasGeneratedNoArgCtor ? 1 : 0;
            for (auto func : functionList)
            {
                global_scope = false;
                std::string funcName = getFunctionName(func);
                if (compiler->IsVerbose())
                    std::cout << "[verbose]     parse member: " << structName << "." << funcName << "\n";
                // Constructor - same name as struct (no-arg or with parameters)
                if (!FunctionDeclaresReturnType(func) && funcName == baseName)
                {
                    // This ctor IS the type's no-arg ctor when every parameter is defaulted and
                    // no bare 'T()' was written - it must seed fields itself, not self-delegate.
                    bool suppliesNoArgCtor = !isUnion && !hasBareNoArgCtor
                        && AllParametersDefaulted(func->parameterTypeList());
                    const size_t ctorIndex = isCppStruct ? cppCtorIndex++ : SIZE_MAX;
                    if (const bool onItsOwn = deferredOnItsOwn(func); onItsOwn || deferNestBodies)
                    {
                        DeferGenericMemberBody(func, ctx, structName,
                            DeferredGenericMemberKind::Constructor, {}, suppliesNoArgCtor,
                            ctorIndex, hasExplicitNoArgCtor, deferNestedBodiesForIncompleteParent || deferNestBodies);
                        deferredGenericMemberBodies_.back().waitForNestStatics = !onItsOwn;
                    }
                    else
                        ParseConstructorDefinition(func, structName, suppliesNoArgCtor,
                            ctorIndex, hasExplicitNoArgCtor);
                    continue;
                }
                // A generic member method - static or instance - is stored as a template keyed by
                // its owner ("Owner.method"). InstantiateGenericFunction re-derives the owner from
                // that key and emits an instance method with its implicit `this` parameter, so the
                // monomorphized body resolves the owner's fields like any other member.
                if (func->genericTypeParameters() != nullptr)
                {
                    continue;
                }
                else if (const bool onItsOwn = deferredOnItsOwn(func); onItsOwn || deferNestBodies)
                {
                    DeferGenericMemberBody(func, ctx, structName,
                        DeferredGenericMemberKind::Function,
                        (funcName == "operator new" || funcName == "operator delete"
                         || funcName == "operator bool" || isFunctionStatic(func))
                            ? structName + "." + funcName : std::string{}, false, SIZE_MAX, false,
                        deferNestedBodiesForIncompleteParent || deferNestBodies);
                    deferredGenericMemberBodies_.back().waitForNestStatics = !onItsOwn;
                }
                else if (funcName == "operator new" || funcName == "operator delete"
                         || funcName == "operator bool" || isFunctionStatic(func))
                {
                    ParseFunctionDefinition(func, {}, {}, structName + "." + funcName);
                }
                else
                    ParseFunctionDefinition(func, structName);
            }
        }

        // Parse functions declared inside positional lock groups.
        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto* lfg : MemberLockFieldGroups(ctx))
            {
                for (auto* func : lfg->functionDefinition())
                {
                    global_scope = false;
                    // Same rejection as the scanner - a constructor is ONLY a function
                    // with no declarationSpecifiers (a same-named method is NOT one).
                    if (func->declarationSpecifiers() == nullptr && getFunctionName(func) == baseName)
                        Compiler(func)->LogError(std::format(
                            "constructor '{}' is not allowed inside a lock field group", baseName));
                    else if (const bool onItsOwn = deferredOnItsOwn(func); onItsOwn || deferNestBodies)
                    {
                        DeferGenericMemberBody(func, ctx, structName,
                            DeferredGenericMemberKind::Function, {}, false, SIZE_MAX, false,
                            deferNestedBodiesForIncompleteParent || deferNestBodies);
                        deferredGenericMemberBodies_.back().waitForNestStatics = !onItsOwn;
                    }
                    else
                        ParseFunctionDefinition(func, structName);
                }
            }
        }

        // The C++ twin's operator new / delete forwarders (see the twin source) call these thunks.
        // Each takes its target's exact type and forwards its arguments unchanged.
        if (isCppStruct)
        {
            auto ownCflatOp = [&](const std::string& op,
                                  const std::function<bool(llvm::FunctionType*)>& accept) {
                llvm::Function* found = nullptr;
                auto it = compiler->functionTable.find(structName + "." + op);
                if (it == compiler->functionTable.end()) return found;
                for (const auto& sym : it->second)
                {
                    if (sym.IsCxx || sym.Variadic) continue;
                    llvm::Function* fn = sym.Function != nullptr
                        ? sym.Function : compiler->GetFunction(sym.UniqueName);
                    if (fn != nullptr && accept(fn->getFunctionType())) { found = fn; break; }
                }
                return found;
            };
            auto emitForwarder = [&](const std::string& name, llvm::Function* target) {
                if (target == nullptr) return;
                auto* fty = target->getFunctionType();
                // The twin's extern "C" declaration may already be imported as a declaration.
                llvm::Function* thunk = compiler->module->getFunction(name);
                if (thunk != nullptr && (!thunk->isDeclaration() || thunk->getFunctionType() != fty))
                    return;
                if (thunk == nullptr)
                    thunk = llvm::Function::Create(fty, llvm::GlobalValue::ExternalLinkage,
                                                   name, compiler->module.get());
                auto* entry = llvm::BasicBlock::Create(*compiler->context, "entry", thunk);
                llvm::IRBuilder<> b(entry);
                std::vector<llvm::Value*> args;
                for (auto& arg : thunk->args()) args.push_back(&arg);
                auto* result = b.CreateCall(fty, target, args);
                if (fty->getReturnType()->isVoidTy()) b.CreateRetVoid();
                else b.CreateRet(result);
            };
            const std::string stem = CppStructThunkStem(structName);
            auto ptrParam = [](llvm::FunctionType* t, unsigned i) {
                return i < t->getNumParams() && t->getParamType(i)->isPointerTy(); };
            auto sizeParam = [](llvm::FunctionType* t, unsigned i) {
                return i < t->getNumParams() && t->getParamType(i)->isIntegerTy(64); };
            emitForwarder("__cflat_opnew_" + stem, ownCflatOp("operator new",
                [&](llvm::FunctionType* t) {
                    return t->getNumParams() == 1 && sizeParam(t, 0)
                        && t->getReturnType()->isPointerTy(); }));
            emitForwarder("__cflat_opdel_" + stem, ownCflatOp("operator delete",
                [&](llvm::FunctionType* t) {
                    return t->getNumParams() == 1 && ptrParam(t, 0)
                        && t->getReturnType()->isVoidTy(); }));
            emitForwarder("__cflat_opdels_" + stem, ownCflatOp("operator delete",
                [&](llvm::FunctionType* t) {
                    return t->getNumParams() == 2 && ptrParam(t, 0) && sizeParam(t, 1)
                        && t->getReturnType()->isVoidTy(); }));
        }

        // Parse destructor
        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto dtor : MemberDestructorDefinitions(ctx))
            {
                global_scope = false;
                if (const bool onItsOwn = deferredOnItsOwn(dtor); onItsOwn || deferNestBodies)
                {
                    DeferGenericMemberBody(dtor, ctx, structName,
                        DeferredGenericMemberKind::Destructor, {}, false, SIZE_MAX, false,
                        deferNestedBodiesForIncompleteParent || deferNestBodies);
                    deferredGenericMemberBodies_.back().waitForNestStatics = !onItsOwn;
                }
                else
                    ParseDestructorDefinition(dtor, structName);
            }
        }

        // [Capability(I, ...)]: static conformance. The interfaces go on the STATIC list - never
        // the nominal one - so no vtable is built and the type can never become a fat pointer.
        // Runs after the member functions so VerifyInterfaceImplementation can see them.
        for (const auto& ann : structAnnotations)
        {
            if (ann.Name != "Capability") continue;
            for (const auto& ifaceName : ann.Values)
                if (!compiler->HasInterface(ifaceName))
                    LogErrorContext(ctx, std::format(
                        "[Capability] on '{}': unknown interface '{}'",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = structName }),
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = ifaceName })));
        }
        for (const auto& ifaceName : capIfaces)
            compiler->VerifyInterfaceImplementation(structName, ifaceName);

        // Process any generic instantiations that were queued during this struct definition
        // ProcessPendingInstantiations();

        structScopeStack.pop_back();
        if (!preparsingAggregateLayouts_ && !deferNestedBodiesForIncompleteParent && !deferNestBodies)
            ProcessDeferredGenericMemberBodies(deferredBodiesAtEntry, true);
    }

antlr4::ParserRuleContext* MainListener::FindExplicitUnionMemberDefault(
        const LLVMBackend::DeclTypeAndValue& field)
{
        auto* compiler = Compiler();
        std::unordered_set<std::string> activeTypes;
        std::function<antlr4::ParserRuleContext*(
            const LLVMBackend::DeclTypeAndValue&, bool)> find;
        find = [&](const LLVMBackend::DeclTypeAndValue& candidate, bool inspectNestedDefaults)
            -> antlr4::ParserRuleContext*
        {
            if (auto* braceList = FieldDefaultBraceList(candidate)) return braceList;
            if (FieldHasEmptyCxxBraceInitializer(candidate)) return candidate.Initializer;
            if (candidate.Initializer != nullptr
                && candidate.Initializer->assignmentExpression() != nullptr)
                return candidate.Initializer;
            if (!inspectNestedDefaults || !candidate.IsInlineAggregateField
                || candidate.TypeName.empty()
                || !activeTypes.insert(candidate.TypeName).second)
                return nullptr;

            const auto data = compiler->GetDataStructure(candidate.TypeName);
            for (const auto& nested : data.StructFields)
                if (auto* nestedSite = find(nested, nested.IsAnonymousMember); nestedSite != nullptr)
                {
                    activeTypes.erase(candidate.TypeName);
                    return nestedSite;
                }
            activeTypes.erase(candidate.TypeName);
            return nullptr;
        };
        return find(field, field.IsAnonymousMember);
}

void MainListener::ValidateUnionMemberDefaultInitializers(
        const std::vector<LLVMBackend::DeclTypeAndValue>& fields)
{
        bool sawExplicit = false;
        for (const auto& field : fields)
        {
            if (field.TypeName == "auto" || field.IsBitfieldStorage) continue;
            auto* site = FindExplicitUnionMemberDefault(field);
            if (site == nullptr) continue;
            if (sawExplicit)
                LogErrorContext(site,
                    "initializing multiple members of union; members of a union share storage, "
                    "so at most one may be initialized.");
            sawExplicit = true;
        }
}

void MainListener::EmitUnionDefaultConstructorBody(
        antlr4::ParserRuleContext* ctx,
        const std::string& structName,
        llvm::StructType* structType,
        std::vector<LLVMBackend::DeclTypeAndValue>& declList) {
        auto* compiler = Compiler(ctx);

        // All members alias at offset 0, so only ONE default can be applied. Prefer the first
        // field carrying an EXPLICIT initializer; a bare `= default` is the repo-wide convention
        // and only contributes that field type's own default value.
        size_t chosen = declList.size();
        bool sawExplicit = false;
        for (size_t i = 0; i < declList.size(); i++)
        {
            auto& tv = declList[i];
            if (tv.TypeName == "auto" || tv.IsBitfieldStorage) continue;
            auto* explicitSite = FindExplicitUnionMemberDefault(tv);
            if (explicitSite == nullptr) continue;
            if (sawExplicit)
            {
                // Point the caret at the OFFENDING field's own initializer, not at the `union`
                // keyword. LogErrorContext throws, so nothing after this runs.
                LogErrorContext(explicitSite,
                    "initializing multiple members of union; members of a union share storage, "
                    "so at most one may be initialized.");
            }
            sawExplicit = true;
            chosen = i;
        }
        if (!sawExplicit)
        {
            for (size_t i = 0; i < declList.size(); i++)
            {
                auto& tv = declList[i];
                if (tv.TypeName == "auto" || tv.IsBitfieldStorage) continue;
                if ((tv.Initializer != nullptr && tv.Initializer->Default() != nullptr)
                    || tv.IsInlineAggregateField)
                {
                    chosen = i;
                    break;
                }
            }
        }

        bool unionFieldSrcUnsigned = false;
        bool unionFieldDestUnsigned = false;
        llvm::Value* rvalue = nullptr;
        llvm::Type* fieldType = nullptr;
        if (chosen < declList.size())
        {
            auto& tv = declList[chosen];
            // Emitting a real function body; clear the stale file-scope global_scope so the
            // initializer's stores and calls lower as ordinary instructions.
            GlobalScopeGuard defaultCtorScope(global_scope);
            auto* braceList = FieldDefaultBraceList(tv);
            if (braceList != nullptr || FieldHasEmptyCxxBraceInitializer(tv))
                rvalue = ParseFieldDefaultBraceInitializer(structName, tv, braceList);
            else if (tv.Initializer != nullptr && tv.Initializer->assignmentExpression() != nullptr)
                rvalue = ParseFieldDefaultInitializer(structName, tv,
                    tv.Initializer->assignmentExpression(), &unionFieldSrcUnsigned);
            else
                rvalue = GenerateDefaultValue(tv);
            fieldType = compiler->GetType(tv);
            unionFieldDestUnsigned = tv.IsUnsignedInteger() != -1;
        }

        // A zero value covers every byte the chosen field does not; the field is then written at
        // offset 0 through a union-typed temp so its own LLVM type drives the store.
        if (rvalue == nullptr || fieldType == nullptr || !fieldType->isSized()
            || rvalue->getType() == structType)
        {
            compiler->CreateReturnCall(llvm::Constant::getNullValue(structType));
            return;
        }
        auto* slot = compiler->AllocaAtEntry(structType, nullptr, "uniondef");
        compiler->builder->CreateStore(llvm::Constant::getNullValue(structType), slot);
        compiler->CreateAssignment(rvalue, slot, unionFieldSrcUnsigned, fieldType, unionFieldDestUnsigned);
        compiler->CreateReturnCall(compiler->CreateLoad(structType, slot));
    }

std::string MainListener::GetLockArgCanonical(CFlatParser::ExpressionContext* expr) {
        return NormalizeLockText(expr->getText());
    }

std::string MainListener::GetLockArgMode(CFlatParser::ExpressionContext* expr) {
        return LockTextMode(expr->getText());
    }

std::string MainListener::StripLockModeSuffix(const std::string& text) {
        return NormalizeLockText(text);
    }

std::vector<std::string> MainListener::LockSetAliases(const std::string& canonical) {
        std::vector<std::string> tokens = { canonical };
        for (size_t i = canonical.find('.'); i != std::string::npos; i = canonical.find('.', i + 1))
            if (compilerLLVM->IsNamespace(canonical.substr(0, i)))
                tokens.push_back(canonical.substr(i + 1));
        return tokens;
    }

std::string MainListener::GuardLockKey(const LLVMBackend::TypeAndValue& tv) {
        const std::string& parent = tv.Rare.get().ParentVariableName;
        return parent.empty() ? tv.Rare.get().GuardedBy : parent + "." + tv.Rare.get().GuardedBy;
    }

const LockMode* MainListener::FindHeldGuard(const std::string& receiverPath, const std::string& guard,
                                            std::string* matchedKey) const {
        auto probe = [&](const std::string& key) -> const LockMode* {
            auto it = currentLockSet.find(key);
            if (it == currentLockSet.end()) return nullptr;
            if (matchedKey != nullptr) *matchedKey = key;
            return &it->second;
        };
        if (receiverPath.empty() || receiverPath == "this")
        {
            if (const LockMode* bare = probe(guard)) return bare;
            return probe("this." + guard);
        }
        return probe(receiverPath + "." + guard);
    }

// The leading component of a lock key: 'inner.mtx' / 'inner[0].mtx' -> 'inner'.
static std::string LockKeyRoot(const std::string& path)
{
    size_t end = path.find_first_of(".[");
    return end == std::string::npos ? path : path.substr(0, end);
}

bool MainListener::LockRootIsImplicitThisField(const std::string& name) const {
        if (name.empty()) return false;
        // A local or a parameter of that name shadows the field, so the bare spelling names
        // something else entirely - same order the postfix implicit-this door uses.
        if (compilerLLVM->LocalVariableStorage(name) != nullptr) return false;
        if (compilerLLVM->FunctionArgumentValue(name) != nullptr) return false;
        return compilerLLVM->HasImplicitThisField(name);
    }

bool MainListener::LockSetHoldsPath(const std::string& key) const {
        if (key.empty()) return false;
        if (currentLockSet.find(key) != currentLockSet.end()) return true;
        // Bridge the bare and 'this.'-qualified spellings only when the bare root really IS a
        // field of the enclosing struct; a shadowing local or parameter names a different object.
        if (key.starts_with("this."))
        {
            std::string bare = key.substr(5);
            if (!LockRootIsImplicitThisField(LockKeyRoot(bare))) return false;
            return currentLockSet.find(bare) != currentLockSet.end();
        }
        if (!LockRootIsImplicitThisField(LockKeyRoot(key))) return false;
        return currentLockSet.find("this." + key) != currentLockSet.end();
    }

void MainListener::CheckGuardedFieldRead(antlr4::ParserRuleContext* ctx, const std::string& fieldName,
                                        const std::string& guard, const std::string& receiverPath,
                                        const std::string& receiverName, std::string& heldKey) {
        if (IsSimpleLockPath(receiverPath))
        {
            if (FindHeldGuard(receiverPath, guard, &heldKey) != nullptr) return;
            LogErrorContext(ctx, std::format(
                "Field '{}' is guarded by '{}': must hold '{}' before accessing it.",
                fieldName, guard, GuardKeyForPath(receiverPath, guard)));
            return;
        }
        // Not a plain path (a call result, a computed receiver): keep the legacy key so the
        // verdict is exactly what it was before the canonical-path keying landed.
        if (receiverName.empty()) return;
        std::string requiredLock = receiverName + "." + guard;
        if (currentLockSet.find(requiredLock) != currentLockSet.end())
        {
            heldKey = requiredLock;
            return;
        }
        LogErrorContext(ctx, std::format(
            "Field '{}' is guarded by '{}': must hold '{}' before accessing it.",
            fieldName, guard, requiredLock));
    }

void MainListener::CheckGuardedWrite(antlr4::ParserRuleContext* ctx, const LLVMBackend::NamedVariable& target) {
        const std::string& guard = target.TypeAndValue.Rare.get().GuardedBy;
        if (guard.empty()) return;

        std::string key = target.RareFields.get().GuardLockKey.empty()
            ? GuardLockKey(target.TypeAndValue) : target.RareFields.get().GuardLockKey;
        auto it = currentLockSet.find(key);
        if (it == currentLockSet.end()) return;
        if (it->second == LockMode::Exclusive) return;

        const std::string& name = target.FieldName.empty()
            ? target.TypeAndValue.VariableName : target.FieldName.get();
        if (it->second == LockMode::Optimistic)
            LogErrorContext(ctx, std::format(
                "Field '{}' is guarded by '{}': cannot write it inside an optimistic read of '{}'.",
                name, guard, key));
        else
            LogErrorContext(ctx, std::format(
                "Field '{}' is guarded by '{}': cannot write it while holding '{}' in read mode.",
                name, guard, key));
    }

void MainListener::CheckCallSiteLocks(antlr4::ParserRuleContext* ctx,
                            const std::string& receiverText,
                            const std::vector<LLVMBackend::NamedVariable>& arguments,
                            const std::string& receiverPath) {
        const auto& requiredLocks = compilerLLVM->lastCallRequiredLocks;
        if (requiredLocks.empty()) return;

        const auto& paramNames = compilerLLVM->lastCallParameterNames;

        for (const auto& rawLock : requiredLocks)
        {
            std::string lock = StripLockModeSuffix(rawLock);

            // Split on the first '.' to get head (owner) and rest (field path).
            size_t dot = lock.find('.');
            std::string head = (dot == std::string::npos) ? lock : lock.substr(0, dot);
            std::string rest = (dot == std::string::npos) ? "" : lock.substr(dot + 1);

            std::string canonical;
            if (head == "this")
            {
                // this-relative lock: substitute with the receiver's canonical source path, which
                // is the spelling lock(...) records; fall back to its root name when not a path.
                std::string base = IsSimpleLockPath(receiverPath) ? receiverPath : receiverText;
                if (base.empty()) continue; // no known receiver - skip
                canonical = rest.empty() ? base : base + "." + rest;
            }
            else
            {
                // Try to match head to a formal parameter name.
                bool found = false;
                for (size_t pi = 0; pi < paramNames.size(); pi++)
                {
                    if (paramNames[pi] != head) continue;
                    // arguments[pi] corresponds to paramNames[pi] (both include implicit this at index 0).
                    if (pi < arguments.size())
                    {
                        // The argument's canonical path ('&o.inner' -> 'o.inner') is the spelling
                        // lock(...) records; a non-path argument keeps the legacy root-name key.
                        const std::string& argPath = arguments[pi].CallerLockPath;
                        const std::string& argName = arguments[pi].CallerName;
                        const std::string& base = argPath.empty() ? argName : argPath;
                        if (base.empty()) found = true; // complex expression - can't check
                        else
                            canonical = rest.empty() ? base : base + "." + rest;
                    }
                    found = true;
                    break;
                }
                if (!found)
                    canonical = lock; // global lock - no substitution
            }

            if (!canonical.empty() && !LockSetHoldsPath(canonical))
            {
                LogErrorContext(ctx, std::format(
                    "must hold '{}' before calling this function.", canonical));
            }
        }
    }

llvm::Function* MainListener::FindMethodOf(const std::string& methodName, const std::string& firstParamType) {
        auto it = compilerLLVM->functionTable.find(methodName);
        if (it == compilerLLVM->functionTable.end()) return nullptr;
        for (const auto& sym : it->second)
        {
            if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == firstParamType)
                return sym.Function;
        }
        return nullptr;
    }

void MainListener::EmitProgramSyntheticTeardown(const std::string& name, llvm::Value* thisArg) {
        auto* compiler = compilerLLVM;
        const std::string channelType = ArenaChannelTypeName(*compiler);
        auto* dtorFn      = compiler->builder->GetInsertBlock()->getParent();
        auto* progType    = compiler->dataStructures[name].StructType;
        auto* fatTy       = compiler->GetFatPtrType();   // {i8*, i8*}
        auto* voidPtrType = cflat_llvm::PointerTo(compiler->builder->getInt8Ty());
        auto* freeFn      = compiler->GetFunction("free");
        if (!progType || !freeFn) return;

        unsigned allocatorIdx  = compiler->programTable[name].AllocatorFieldIndex;
        unsigned stopSrcIdx    = compiler->programTable[name].StopSourceFieldIndex;
        unsigned inboxArenaIdx = compiler->programTable[name].InboxArenaFieldIndex;

        auto* stopSrcDisposeFn = FindMethodOf("dispose", "stop_source");
        auto stopSrcIt = compiler->dataStructures.find("stop_source");
        auto* stopSrcType = stopSrcIt != compiler->dataStructures.end() ? stopSrcIt->second.StructType : nullptr;

        // Load self->_allocator (IAllocator fat-ptr)
        auto* dtor_allocFieldGEP = compiler->builder->CreateStructGEP(
            progType, thisArg, allocatorIdx, "alloc_field_gep");
        auto* allocFatPtr = compiler->builder->CreateLoad(fatTy, dtor_allocFieldGEP, "alloc_fat_ptr");

        // if (data ptr != null) { cleanup(); free(data); zero _allocator; }
        auto* allocDataPtr = compiler->builder->CreateExtractValue(allocFatPtr, {1u}, "alloc_data");
        auto* isNotNull    = compiler->builder->CreateICmpNE(
            allocDataPtr,
            llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(voidPtrType)),
            "alloc_not_null");
        auto* cleanupBlock = llvm::BasicBlock::Create(*compiler->context, "alloc_cleanup", dtorFn);
        auto* doneBlock    = llvm::BasicBlock::Create(*compiler->context, "dtor_done",     dtorFn);
        compiler->builder->CreateCondBr(isNotNull, cleanupBlock, doneBlock);

        compiler->builder->SetInsertPoint(cleanupBlock);
        // alloca a fat-ptr slot so CallInterfaceMethod can GEP into it
        auto* allocFatPtrSlot = compiler->builder->CreateAlloca(fatTy, nullptr, "alloc_fat_slot");
        compiler->builder->CreateStore(allocFatPtr, allocFatPtrSlot);
        compiler->CallInterfaceMethod(allocFatPtrSlot, "IAllocator", "cleanup", {});
        // The allocator object came from operator new (audited), but we free it via raw
        // free() below (deterministic CRT free, independent of the thread-local active
        // allocator). Notify the heap-audit oracle first so it does not flag the block as
        // a false-positive LEAK; no-op unless HeapAudit is enabled.
        if (compiler->GetFunction("__audit_note_free"))
        {
            LLVMBackend::NamedVariable noteArg;
            noteArg.Primary  = allocDataPtr;
            noteArg.BaseType = voidPtrType;
            compiler->CreateOverloadedFunctionCall("__audit_note_free", { noteArg });
        }
        // free the underlying memory (data ptr is already in allocDataPtr)
        compiler->builder->CreateCall(freeFn->getFunctionType(), freeFn, {allocDataPtr});
        compiler->builder->CreateStore(llvm::Constant::getNullValue(fatTy), dtor_allocFieldGEP);
        compiler->builder->CreateBr(doneBlock);

        compiler->builder->SetInsertPoint(doneBlock);

        // Dispose _stop_source (no-op if _state is null, safe to call after Kill())
        if (stopSrcDisposeFn && stopSrcType)
        {
            auto* stopSrcGEP = compiler->builder->CreateStructGEP(
                progType, thisArg, stopSrcIdx, "stop_src_gep");
            compiler->builder->CreateCall(
                stopSrcDisposeFn->getFunctionType(), stopSrcDisposeFn, {stopSrcGEP});
        }

        // Free the owned inbox shell; outbox is a BORROWED handle (self-loopback alias or consumer's inbox)
        // and is never freed. arena_channel::destroy() is safe on an uninitialized shell.
        if (inboxArenaIdx != (unsigned)-1)
        {
            auto* arenaTy = compiler->dataStructures.count(channelType)
                            ? compiler->dataStructures[channelType].StructType : nullptr;
            auto* arenaDestroyFn = FindMethodOf("destroy", channelType);
            if (arenaTy && arenaDestroyFn)
            {
                auto* arenaPtrTy = cflat_llvm::PointerTo(arenaTy);
                auto* inboxGEP = compiler->builder->CreateStructGEP(
                    progType, thisArg, inboxArenaIdx, "inbox_arena_gep");
                auto* inboxPtr = compiler->builder->CreateLoad(arenaPtrTy, inboxGEP, "inbox_arena_ptr");
                auto* inboxNotNull = compiler->builder->CreateICmpNE(
                    inboxPtr, llvm::ConstantPointerNull::get(arenaPtrTy), "inbox_not_null");
                auto* inboxCleanupBB = llvm::BasicBlock::Create(*compiler->context, "inbox_cleanup", dtorFn);
                auto* inboxDoneBB    = llvm::BasicBlock::Create(*compiler->context, "inbox_dtor_done", dtorFn);
                compiler->builder->CreateCondBr(inboxNotNull, inboxCleanupBB, inboxDoneBB);

                compiler->builder->SetInsertPoint(inboxCleanupBB);
                compiler->builder->CreateCall(
                    arenaDestroyFn->getFunctionType(), arenaDestroyFn, {inboxPtr});
                auto* inboxRaw = compiler->builder->CreateBitCast(inboxPtr, voidPtrType, "inbox_raw");
                compiler->builder->CreateCall(freeFn->getFunctionType(), freeFn, {inboxRaw});
                compiler->builder->CreateStore(llvm::Constant::getNullValue(arenaPtrTy), inboxGEP);
                compiler->builder->CreateBr(inboxDoneBB);

                compiler->builder->SetInsertPoint(inboxDoneBB);
            }
        }
    }

// A synthesized program member whose exact overload slot a user definition already filled would
// make CreateFunctionDefinition take its already-defined early return, which pushes no function
// scope; the emit that follows then pops a stackNamedVariable frame that was never pushed.
void MainListener::RejectIfProgramMemberSlotTaken(CFlatParser::ProgramDefinitionContext* ctx,
        const std::string& progName, const std::string& member, const std::string& signature,
        const LLVMBackend::TypeAndValue& returnType,
        const std::vector<LLVMBackend::TypeAndValue>& params) {
        auto* compiler = compilerLLVM;
        const std::string listStringTypeName = MangleGenericInstance(*compiler, "list", { "string" });

        if (member == "run" && params.size() == 2 && params[1].TypeName == listStringTypeName
            && params[1].IsMove)
        {
            auto it = compiler->functionTable.find(member);
            if (it != compiler->functionTable.end())
            {
                for (const auto& sym : it->second)
                {
                    if (sym.Parameters.size() != params.size()
                        || !sym.ReturnType.SameUniqueString(returnType, *compiler))
                        continue;
                    bool sameExceptMove = true;
                    for (size_t i = 0; i < params.size(); i++)
                    {
                        if (!sym.Parameters[i].SameUniqueString(params[i], *compiler)
                            || (i == params.size() - 1 && sym.Parameters[i].IsMove))
                        {
                            sameExceptMove = false;
                            break;
                        }
                    }
                    if (sameExceptMove)
                    {
                        LogErrorContext(ctx, std::format(
                            "program '{}': 'bool run(list<string>)' differs from the reserved "
                            "'bool run(move list<string>)' only by 'move' and will not start the "
                            "program thread; add 'move' to the parameter",
                            progName));
                    }
                }
            }
        }

        std::string clashFile;
        size_t clashLine = 0;
        if (!compiler->OverloadSlotIsDefined(member, returnType, params, false, &clashFile, &clashLine))
            return;

        std::string message = std::format(
            "program '{}': '{}' is a reserved program member - the compiler synthesizes it, and the "
            "definition at {}({}) already has that exact signature. Rename it, or give it a "
            "different signature.",
            progName, signature, clashFile, clashLine);

        if (ctx != nullptr)
            LogErrorContext(ctx, std::move(message));
        else
            compiler->LogError(std::move(message));
    }

void MainListener::EmitProgramRunWrapper(const std::string& name, CFlatParser::ProgramDefinitionContext* ctx) {
        auto* compiler = compilerLLVM;
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        const std::string listStringTypeName = MangleGenericInstance(*compiler, "list", { "string" });

        // Resolve types - all must be concrete by this point (ProcessPendingInstantiations ran)
        auto* progType        = compiler->dataStructures[name].StructType;
        auto findStructType = [&](const std::string& name) -> llvm::StructType* {
            auto it = compiler->dataStructures.find(name);
            return it != compiler->dataStructures.end() ? it->second.StructType : nullptr;
        };
        auto* defAllocType    = findStructType("MallocAllocator");
        auto* listStringType  = findStructType(listStringTypeName);
        auto* stringStructType= findStructType("string");
        auto* threadType      = findStructType("Thread");
        auto* fatTy           = compiler->GetFatPtrType();   // {i8*, i8*}

        if (!progType || !defAllocType || !listStringType || !threadType)
        {
            compiler->LogError(std::format(
                "program '{}': missing required type (MallocAllocator={}, {}={}, Thread={})",
                name,
                defAllocType  ? "ok" : "missing",
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = listStringTypeName }),
                listStringType ? "ok" : "missing",
                threadType    ? "ok" : "missing"));
            return;
        }

        auto* progPtrType    = cflat_llvm::PointerTo(progType);
        auto* defAllocPtrTy  = cflat_llvm::PointerTo(defAllocType);
        auto* voidPtrType    = cflat_llvm::PointerTo(compiler->builder->getInt8Ty());
        auto* i32Type        = llvm::Type::getInt32Ty(*compiler->context);
        auto* i64Type        = llvm::Type::getInt64Ty(*compiler->context);

        // __RunArgs_Name = { Name*, list$string }
        auto* runArgsType = llvm::StructType::create(
            *compiler->context, {progPtrType, listStringType}, "__RunArgs_" + name);
        compiler->programTable[name].RunArgsType = runArgsType;

        // Look up helper functions
        auto* mallocFn         = compiler->GetFunction("malloc");
        auto* freeFn           = compiler->GetFunction("free");
        auto* defAllocCtorFn   = compiler->GetFunction("MallocAllocator");
        auto* threadCtorFn     = compiler->GetFunction("Thread");
        auto* threadStartFn    = FindMethodOf("start", "Thread");
        auto* threadJoinFn     = FindMethodOf("join", "Thread");

        bool isImported = compiler->programTable[name].IsImportedProgram;

        // Find the 'main' function for this program.
        // For imported programs, MainFunction was already set by the pre-scan.
        // For regular programs, search the function table for a method with self as first param.
        llvm::Function* mainFn = nullptr;
        if (isImported)
        {
            mainFn = compiler->programTable[name].MainFunction;
        }
        else
        {
            auto it = compiler->functionTable.find("main");
            int mainCount = 0;
            if (it != compiler->functionTable.end())
            {
                for (const auto& sym : it->second)
                {
                    if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == name)
                    {
                        ++mainCount;
                        mainFn = sym.Function;
                    }
                }
            }
            if (mainCount > 1)
            {
                compiler->LogError(std::format(
                    "program '{}': multiple 'main' methods defined; only one is allowed.", name));
                return;
            }
        }

        if (!mallocFn || !freeFn || !defAllocCtorFn
            || !threadCtorFn || !threadStartFn || !threadJoinFn || !mainFn)
        {
            compiler->LogError(std::format("program '{}': missing helper function for run() generation", name));
            return;
        }

        // Detect calling style from LLVM arg count. Regular methods have a leading 'self' arg;
        // imported programs are free functions (no self), so the arg counts differ by 1.
        auto mainArgCount = static_cast<unsigned>(mainFn->arg_size());
        bool isNoArgs   = isImported ? (mainArgCount == 0) : (mainArgCount == 1);
        bool isListArgs = isImported ? (mainArgCount == 1) : (mainArgCount == 2);
        bool isArgcArgv = isImported ? (mainArgCount == 2) : (mainArgCount == 3);

        if (!isNoArgs && !isListArgs && !isArgcArgv)
        {
            compiler->LogError(std::format(
                "program '{}': 'main' has unsupported signature (expected 0, 1, or 2 user params).", name));
            return;
        }

        if (isArgcArgv && !stringStructType)
        {
            compiler->LogError(std::format(
                "program '{}': main(int,char**) style requires 'string' type to be available.", name));
            return;
        }

        unsigned exitCodeIdx      = compiler->programTable[name].ExitCodeFieldIndex;
        unsigned threadIdx        = compiler->programTable[name].ThreadFieldIndex;
        unsigned allocatorIdx     = compiler->programTable[name].AllocatorFieldIndex;
        unsigned onStdoutIdx         = compiler->programTable[name].OnStdoutFieldIndex;
        unsigned onStdinIdx          = compiler->programTable[name].OnStdinFieldIndex;
        unsigned onStdinReturnIdx    = compiler->programTable[name].OnStdinReturnFieldIndex;
        unsigned stopSrcIdx          = compiler->programTable[name].StopSourceFieldIndex;
        unsigned trackHandlesIdx     = compiler->programTable[name].TrackHandlesFieldIndex;
        unsigned fpConfigIdx         = compiler->programTable[name].FpConfigFieldIndex;

        auto* stopSrcInitFn        = FindMethodOf("init",           "stop_source");
        auto* stopSrcRequestStopFn = FindMethodOf("request_stop",   "stop_source");
        // _stop_source dispose happens in ~Name() via EmitProgramSyntheticTeardown.
        auto* stopSrcType          = compiler->dataStructures.count("stop_source")
                                     ? compiler->dataStructures["stop_source"].StructType : nullptr;

        // __ProgramTLS field indices - must match struct __ProgramTLS in cruntime.cb
        constexpr int kPTLS_stdout_hook            = 0;
        constexpr int kPTLS_stdin_hook             = 4;
        constexpr int kPTLS_stdin_return_hook      = 8;
        constexpr int kPTLS_cached_stdin           = 9;
        constexpr int kPTLS_handle_tracker_enabled = 10;
        constexpr int kPTLS_handle_tracker_head    = 11;
        constexpr int kPTLS_stdin_active           = 12;

        // Look up the single thread-local TLS struct (declared in cruntime.cb)
        llvm::GlobalVariable* progTlsGlobal = nullptr;
        {
            auto it = compiler->globalNamedVariable.find("__prog_tls");
            if (it != compiler->globalNamedVariable.end()) progTlsGlobal = it->second;
        }
        if (!progTlsGlobal)
        {
            compiler->LogError(std::format(
                "program '{}': __prog_tls not found - cruntime.cb must be imported", name));
            return;
        }
        auto* progTlsType        = llvm::StructType::getTypeByName(*compiler->context, "__ProgramTLS");
        auto* hookFnPtrType      = progTlsType->getElementType(kPTLS_stdout_hook);
        auto* stdinHookFnPtrType = progTlsType->getElementType(kPTLS_stdin_hook);

        // Cast trampoline to the expected function pointer type: int(*)(void*)
        auto* trampolineFnTy = llvm::FunctionType::get(i32Type, {voidPtrType}, false);

        // SEH filter: always return EXCEPTION_EXECUTE_HANDLER (1) - catch everything.
        // Emitted once per module (deduped by name). Uses an isolated IRBuilder so the
        // main builder's insertion point is not disturbed.
        llvm::Function* sehFilterFn = compiler->module->getFunction("__cflat_seh_filter_always");
        if (!sehFilterFn)
        {
            auto* filterTy = llvm::FunctionType::get(i32Type, {voidPtrType, voidPtrType}, false);
            sehFilterFn = llvm::Function::Create(
                filterTy, llvm::Function::InternalLinkage,
                "__cflat_seh_filter_always", *compiler->module);
            auto* fEntry = llvm::BasicBlock::Create(*compiler->context, "entry", sehFilterFn);
            llvm::IRBuilder<> fb(fEntry);
            fb.CreateRet(fb.getInt32(1));
        }

        // ======================================================================
        // EMIT TRAMPOLINE: int __program_run_Name(void* ctx)
        // Runs on the spawned thread. Sets up allocator, calls main, stores
        // exitCode and allocator pointer into self, frees the args packet,
        // returns main's result. Allocator cleanup happens in ~Name().
        // ======================================================================
        {
            LLVMBackend::TypeAndValue intReturn;   intReturn.TypeName = "int";
            LLVMBackend::DeclTypeAndValue ctxParam;
            ctxParam.TypeName = "void";  ctxParam.VariableName = "ctx";  ctxParam.Pointer = true;
            RejectIfProgramMemberSlotTaken(ctx, name, "__program_run_" + name,
                "int __program_run_" + name + "(void*)", intReturn, {ctxParam});
            auto* trampolineFn = compiler->CreateFunctionDefinition(
                "__program_run_" + name, intReturn, {ctxParam}, false, false, 0, false, false);
            compiler->programTable[name].TrampolineFunction = trampolineFn;

            // Install Windows SEH personality so hardware faults in main() are caught.
            // Win32 does NOT set a personality: LLVM's x86 backend drops the catch handler
            // body when using _except_handler3 + catchpad/catchret, leaving broken EH tables.
            // POSIX has no SEH equivalent (a hardware fault is a thread-directed signal whose
            // default action kills the process); crash recovery is Win64-only and the test
            // guards the crash cases with if const (__WINDOWS__ ...). Both non-SEH targets fall
            // through to the plain-call path below.
            if (compiler->targetWindows_ && compiler->platformValue == 64)
                trampolineFn->setPersonalityFn(compiler->GetTargetEhPersonality());

            auto* ctxArg = trampolineFn->getArg(0);

            // Cast void* ctx to __RunArgs_Name*
            auto* argsPacket = compiler->builder->CreateBitCast(
                ctxArg, cflat_llvm::PointerTo(runArgsType), "args_packet");

            // Load self (Name*) from field 0
            auto* selfGEP  = compiler->builder->CreateStructGEP(runArgsType, argsPacket, 0, "self_gep");
            auto* self     = compiler->builder->CreateLoad(progPtrType, selfGEP, "self");

            // Pointer to list$string (field 1) - passed by value to main
            auto* argsGEP  = compiler->builder->CreateStructGEP(runArgsType, argsPacket, 1, "args_gep");

            // Load self->_allocator (IAllocator fat-ptr); user may have set it before run().
            auto* allocFieldGEP = compiler->builder->CreateStructGEP(
                progType, self, allocatorIdx, "alloc_field_gep");
            auto* existingFatPtr = compiler->builder->CreateLoad(fatTy, allocFieldGEP, "existing_alloc");

            // Check data ptr (field 1): null means user left _allocator unset -> use default.
            auto* existingDataPtr = compiler->builder->CreateExtractValue(existingFatPtr, {1u}, "existing_data");
            auto* isNull = compiler->builder->CreateICmpEQ(
                existingDataPtr,
                llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(voidPtrType)),
                "alloc_is_null");

            auto* defaultBlock = llvm::BasicBlock::Create(*compiler->context, "alloc_default", trampolineFn);
            auto* useBlock     = llvm::BasicBlock::Create(*compiler->context, "alloc_use",     trampolineFn);
            compiler->builder->CreateCondBr(isNull, defaultBlock, useBlock);

            // Default path: create a MallocAllocator on the heap and build its IAllocator fat-ptr.
            compiler->builder->SetInsertPoint(defaultBlock);
            auto* defAllocSize = compiler->GetTypeSizeBytes(defAllocType);
            auto* defAllocRaw  = compiler->builder->CreateCall(
                mallocFn->getFunctionType(), mallocFn, {defAllocSize}, "def_alloc_raw");
            auto* defAllocPtr  = compiler->builder->CreateBitCast(defAllocRaw, defAllocPtrTy, "def_alloc_ptr");
            auto* defAllocInit = compiler->builder->CreateCall(
                defAllocCtorFn->getFunctionType(), defAllocCtorFn, {}, "def_alloc_init");
            compiler->builder->CreateStore(defAllocInit, defAllocPtr);
            auto* defVtable    = compiler->GetOrCreateVTable("MallocAllocator", "IAllocator");
            auto* defFatPtr    = compiler->BuildInterfaceFatValue(defVtable, defAllocPtr);
            compiler->builder->CreateStore(defFatPtr, allocFieldGEP);
            compiler->builder->CreateBr(useBlock);

            // Merge: load the (possibly just-written) fat-ptr from self->_allocator.
            compiler->builder->SetInsertPoint(useBlock);
            auto* activeFatPtr = compiler->builder->CreateLoad(fatTy, allocFieldGEP, "active_alloc");

            // Set thread-local __active_allocator to the IAllocator fat-ptr.
            auto* activeAllocGlobal = compiler->globalNamedVariable["__active_allocator"];
            compiler->builder->CreateStore(activeFatPtr, activeAllocGlobal);

            // Arm the per-thread FP environment from self->_fpConfig (0 = no-op).
            // Runs on the program thread, mirroring the Thread trampoline's __fp_apply call.
            if (auto* fpApplyFn = compiler->GetFunction("__fp_apply"))
            {
                auto* fpCfgGEP = compiler->builder->CreateStructGEP(
                    progType, self, fpConfigIdx, "fp_config_gep");
                auto* fpCfgVal = compiler->builder->CreateLoad(
                    llvm::Type::getInt32Ty(*compiler->context), fpCfgGEP, "fp_config");
                compiler->builder->CreateCall(fpApplyFn->getFunctionType(), fpApplyFn, {fpCfgVal});
            }

            // Install stdout hook: load self->onStdout and store into __prog_tls.stdout_hook
            {
                auto* onStdoutGEP = compiler->builder->CreateStructGEP(
                    progType, self, onStdoutIdx, "on_stdout_gep");
                auto* onStdoutVal = compiler->builder->CreateLoad(
                    hookFnPtrType, onStdoutGEP, "on_stdout_fn");
                auto* stdoutHookGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_stdout_hook, "stdout_hook_gep");
                compiler->builder->CreateStore(onStdoutVal, stdoutHookGEP);
            }

            // Install stdin hook: load self->onStdin and store into __prog_tls.stdin_hook
            {
                auto* onStdinGEP = compiler->builder->CreateStructGEP(
                    progType, self, onStdinIdx, "on_stdin_gep");
                auto* onStdinVal = compiler->builder->CreateLoad(
                    stdinHookFnPtrType, onStdinGEP, "on_stdin_fn");
                auto* stdinHookGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_stdin_hook, "stdin_hook_gep");
                compiler->builder->CreateStore(onStdinVal, stdinHookGEP);
            }

            // Install stdin return hook: load self->onStdinReturn and store into __prog_tls.stdin_return_hook
            {
                auto* onStdinReturnGEP = compiler->builder->CreateStructGEP(
                    progType, self, onStdinReturnIdx, "on_stdin_return_gep");
                auto* stdinReturnHookType = progTlsType->getElementType(kPTLS_stdin_return_hook);
                auto* onStdinReturnVal = compiler->builder->CreateLoad(
                    stdinReturnHookType, onStdinReturnGEP, "on_stdin_return_fn");
                auto* stdinReturnHookGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_stdin_return_hook, "stdin_return_hook_gep");
                compiler->builder->CreateStore(onStdinReturnVal, stdinReturnHookGEP);
            }

            // Eagerly init cached_stdin and activate the stdin fast path.
            // This pre-populates __prog_tls.cached_stdin so fgets avoids a lazy-init branch on every call,
            // and sets stdin_active so fgets can use a single-field guard instead of three separate checks.
            {
                // stdin FILE*: Windows reads it from the CRT's __acrt_iob_func(0); POSIX has no
                // such symbol, so route through the runtime's __std_iob(0) shim (cruntime.cb),
                // which returns the libc `stdin` global. Keeps the Windows path byte-identical.
                llvm::Value* stdinPtr = nullptr;
                if (compiler->targetWindows_)
                {
                    auto* ioFuncTy  = llvm::FunctionType::get(voidPtrType, {i32Type}, false);
                    auto* ioFuncFn  = compiler->module->getOrInsertFunction("__acrt_iob_func", ioFuncTy).getCallee();
                    stdinPtr = compiler->builder->CreateCall(
                        llvm::cast<llvm::Function>(ioFuncFn)->getFunctionType(), ioFuncFn,
                        {llvm::ConstantInt::get(i32Type, 0)}, "stdin_ptr");
                }
                else if (auto* iobFn = compiler->GetFunction("__std_iob"))
                {
                    stdinPtr = compiler->builder->CreateCall(
                        iobFn->getFunctionType(), iobFn,
                        {llvm::ConstantInt::get(i32Type, 0)}, "stdin_ptr");
                }
                else
                {
                    // __std_iob missing (runtime not imported) - leave cached_stdin null; the
                    // fgetc/scanf lazy-init path repopulates it on first use.
                    stdinPtr = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(voidPtrType));
                }
                auto* cachedStdinGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_cached_stdin, "cached_stdin_gep");
                compiler->builder->CreateStore(stdinPtr, cachedStdinGEP);
                auto* stdinActiveGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_stdin_active, "stdin_active_gep");
                compiler->builder->CreateStore(llvm::ConstantInt::getTrue(*compiler->context), stdinActiveGEP);
            }

            // Enable handle tracker: load self->trackHandles and store into __prog_tls.handle_tracker_enabled
            {
                auto* trackGEP = compiler->builder->CreateStructGEP(
                    progType, self, trackHandlesIdx, "track_handles_gep");
                // Field is int (i32) to avoid i1-in-ConstantStruct LLVM assertion; convert to i1 for the TLS field
                auto* trackI32 = compiler->builder->CreateLoad(
                    llvm::Type::getInt32Ty(*compiler->context), trackGEP, "track_handles_i32");
                auto* trackI1  = compiler->builder->CreateICmpNE(
                    trackI32,
                    llvm::ConstantInt::get(llvm::Type::getInt32Ty(*compiler->context), 0),
                    "track_handles_val");
                auto* enabledGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_handle_tracker_enabled, "htrack_enabled_gep");
                compiler->builder->CreateStore(trackI1, enabledGEP);
            }

            auto* cleanupBB = llvm::BasicBlock::Create(*compiler->context, "seh_cleanup", trampolineFn);

            // Load list$string args by value from the packet
            llvm::Value* argsVal = compiler->builder->CreateLoad(listStringType, argsGEP, "args_val");

            // Re-home the args into the program allocator: the caller built them under the CRT
            // allocator; without adoption, freeing them under the program allocator corrupts the heap.
            if (isListArgs)
            {
                auto* adoptFn = compiler->GetFunction("__prog_adopt_args");
                if (adoptFn)
                    argsVal = compiler->builder->CreateCall(
                        adoptFn->getFunctionType(), adoptFn, {argsVal}, "adopted_args");
                else
                    compiler->LogError(std::format(
                        "program '{}': __prog_adopt_args not found - program.cb must be imported", name));
            }

            // exitCodeGEP must dominate all paths - compute in the entry block.
            auto* exitCodeGEP = compiler->builder->CreateStructGEP(
                progType, self, exitCodeIdx, "exit_code_gep");

            // ---- ArgcArgv conversion: list<string> -> argc + char** argv ----
            // Used only when main(int argc, char** argv) style is detected.
            // argvHolderAlloca stores the malloc'd argv array so cleanupBB can free it.
            llvm::AllocaInst* argvHolderAlloca = nullptr;
            llvm::Value* argc32Val  = nullptr;
            llvm::Value* argvPtrVal = nullptr;

            if (isArgcArgv)
            {
                // Alloca to hold argv ptr across SEH paths; initialized to null.
                argvHolderAlloca = compiler->AllocaAtEntry(voidPtrType, nullptr, "argv_holder");
                compiler->builder->CreateStore(
                    llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(voidPtrType)),
                    argvHolderAlloca);

                // list<string> layout: { string* _data, i32 _size, i32 _capacity }
                argc32Val        = compiler->builder->CreateExtractValue(argsVal, {1u}, "argc");
                auto* dataPtr    = compiler->builder->CreateExtractValue(argsVal, {0u}, "args_data");

                // malloc char*[argc+1]
                auto* argcPlus1    = compiler->builder->CreateAdd(argc32Val, compiler->builder->getInt32(1), "argc_p1");
                auto* argcPlus1_64 = compiler->builder->CreateZExt(argcPlus1, i64Type, "argc_p1_64");
                auto* ptrSize      = compiler->GetTypeSizeBytes(voidPtrType);
                auto* argvBytes    = compiler->builder->CreateMul(argcPlus1_64, ptrSize, "argv_bytes");
                auto* argvRaw      = compiler->builder->CreateCall(
                    mallocFn->getFunctionType(), mallocFn, {argvBytes}, "argv_raw");
                compiler->builder->CreateStore(argvRaw, argvHolderAlloca);
                argvPtrVal = compiler->builder->CreateBitCast(
                    argvRaw, cflat_llvm::PointerTo(voidPtrType), "argv_ptr");

                // Loop: argv[i] = data[i]._ptr  (string field 0 is i8* _ptr)
                auto* iAlloca   = compiler->AllocaAtEntry(i32Type, nullptr, "argv_i");
                compiler->builder->CreateStore(compiler->builder->getInt32(0), iAlloca);
                auto* loopCondBB = llvm::BasicBlock::Create(*compiler->context, "argv_cond", trampolineFn);
                auto* loopBodyBB = llvm::BasicBlock::Create(*compiler->context, "argv_body", trampolineFn);
                auto* loopDoneBB = llvm::BasicBlock::Create(*compiler->context, "argv_done", trampolineFn);
                compiler->builder->CreateBr(loopCondBB);

                compiler->builder->SetInsertPoint(loopCondBB);
                auto* iVal  = compiler->builder->CreateLoad(i32Type, iAlloca, "i");
                auto* check = compiler->builder->CreateICmpSLT(iVal, argc32Val, "loop_cond");
                compiler->builder->CreateCondBr(check, loopBodyBB, loopDoneBB);

                compiler->builder->SetInsertPoint(loopBodyBB);
                auto* i64Val    = compiler->builder->CreateZExt(iVal, i64Type, "i64");
                auto* elemPtr   = compiler->builder->CreateGEP(stringStructType, dataPtr, {i64Val}, "elem");
                auto* ptrFldGEP = compiler->builder->CreateStructGEP(stringStructType, elemPtr, 0, "elem_ptr");
                auto* charPtr   = compiler->builder->CreateLoad(voidPtrType, ptrFldGEP, "char_ptr");
                auto* argvSlot  = compiler->builder->CreateGEP(voidPtrType, argvPtrVal, {i64Val}, "argv_slot");
                compiler->builder->CreateStore(charPtr, argvSlot);
                auto* iNext = compiler->builder->CreateAdd(iVal, compiler->builder->getInt32(1), "i_next");
                compiler->builder->CreateStore(iNext, iAlloca);
                compiler->builder->CreateBr(loopCondBB);

                compiler->builder->SetInsertPoint(loopDoneBB);
                // Null-terminate: argv[argc] = nullptr
                auto* argc64    = compiler->builder->CreateZExt(argc32Val, i64Type, "argc64");
                auto* nullSlot  = compiler->builder->CreateGEP(voidPtrType, argvPtrVal, {argc64}, "null_slot");
                compiler->builder->CreateStore(
                    llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(voidPtrType)),
                    nullSlot);
            }

            // Build the argument list for the call/invoke based on main style.
            // Imported programs are free functions (no self pointer).
            std::vector<llvm::Value*> mainArgs;
            if (isImported)
            {
                if (isNoArgs)
                    mainArgs = {};
                else if (isListArgs)
                    mainArgs = {argsVal};
                else // ArgcArgv
                    mainArgs = {argc32Val, argvPtrVal};
            }
            else
            {
                if (isNoArgs)
                    mainArgs = {self};
                else if (isListArgs)
                    mainArgs = {self, argsVal};
                else // ArgcArgv
                    mainArgs = {self, argc32Val, argvPtrVal};
            }

            if (compiler->targetWindows_ && compiler->platformValue == 64)
            {
                // Win64: use SEH (invoke + catchswitch + catchpad) to catch hardware faults.
                auto* normalBB   = llvm::BasicBlock::Create(*compiler->context, "main_normal",  trampolineFn);
                auto* dispatchBB = llvm::BasicBlock::Create(*compiler->context, "seh_dispatch", trampolineFn);
                auto* catchBB    = llvm::BasicBlock::Create(*compiler->context, "seh_catch",    trampolineFn);

                // noinline: prevents the optimizer from inlining main() into this trampoline,
                // which would move null-dereference faults outside the invoke's protected region.
                mainFn->addFnAttr(llvm::Attribute::NoInline);

                // Invoke main() - normal return lands in normalBB, any fault unwinds to dispatchBB.
                auto* invokeInst = compiler->builder->CreateInvoke(
                    mainFn->getFunctionType(), mainFn,
                    normalBB, dispatchBB,
                    mainArgs, "main_result");

                // normalBB: main returned cleanly - store exit code, fall through to cleanup.
                compiler->builder->SetInsertPoint(normalBB);
                compiler->builder->CreateStore(invokeInst, exitCodeGEP);
                compiler->builder->CreateBr(cleanupBB);

                // dispatchBB: catchswitch routes all exceptions to catchBB.
                compiler->builder->SetInsertPoint(dispatchBB);
                auto* catchSwitch = compiler->builder->CreateCatchSwitch(
                    llvm::ConstantTokenNone::get(*compiler->context),
                    nullptr, 1, "cs");
                catchSwitch->addHandler(catchBB);

                // catchBB: catch everything (filter returns 1), store sentinel -1, rejoin cleanup.
                compiler->builder->SetInsertPoint(catchBB);
                auto* catchPad = compiler->builder->CreateCatchPad(
                    catchSwitch, {static_cast<llvm::Value*>(sehFilterFn)}, "cp");
                compiler->builder->CreateStore(
                    llvm::ConstantInt::get(i32Type, static_cast<uint64_t>(-1), /*isSigned=*/true),
                    exitCodeGEP);
                compiler->builder->CreateCatchRet(catchPad, cleanupBB);
            }
            else if (compiler->cppInteropUsed_ && !compiler->targetWindows_
                     && compiler->symbolSink_ == nullptr)
            {
                llvm::Function* ehGuard = compiler->EnsureCxxProgramEhGuard(name);
                if (ehGuard == nullptr)
                {
                    auto* callResult = compiler->builder->CreateCall(
                        mainFn->getFunctionType(), mainFn, mainArgs, "main_result");
                    compiler->builder->CreateStore(callResult, exitCodeGEP);
                    compiler->builder->CreateBr(cleanupBB);
                }
                else
                {
                    // The C++ guard owns the personality and catch-all landing pad. Keep the
                    // CFlat trampoline as a normal cleanup function and pass main through it.
                    auto* ehFrameType = llvm::StructType::create(
                        *compiler->context,
                        {voidPtrType, voidPtrType, i32Type, voidPtrType},
                        "__ProgramEhFrame_" + name);
                    auto* ehFrame = compiler->AllocaAtEntry(ehFrameType, nullptr, "eh_frame");
                    auto* nullPtr = llvm::ConstantPointerNull::get(
                        llvm::cast<llvm::PointerType>(voidPtrType));

                    auto* frameSelfGEP = compiler->builder->CreateStructGEP(
                        ehFrameType, ehFrame, 0, "eh_frame_self");
                    llvm::Value* selfForMain = isImported ? static_cast<llvm::Value*>(nullPtr) : self;
                    compiler->builder->CreateStore(selfForMain, frameSelfGEP);

                    llvm::Value* argsForMain = nullPtr;
                    if (isListArgs)
                    {
                        auto* argsStorage = compiler->AllocaAtEntry(
                            listStringType, nullptr, "eh_args");
                        compiler->builder->CreateStore(argsVal, argsStorage);
                        argsForMain = argsStorage;
                    }
                    auto* frameArgsGEP = compiler->builder->CreateStructGEP(
                        ehFrameType, ehFrame, 1, "eh_frame_args");
                    compiler->builder->CreateStore(argsForMain, frameArgsGEP);

                    auto* frameArgcGEP = compiler->builder->CreateStructGEP(
                        ehFrameType, ehFrame, 2, "eh_frame_argc");
                    llvm::Value* argcForMain = isArgcArgv
                        ? argc32Val : static_cast<llvm::Value*>(compiler->builder->getInt32(0));
                    compiler->builder->CreateStore(
                        argcForMain, frameArgcGEP);

                    auto* frameArgvGEP = compiler->builder->CreateStructGEP(
                        ehFrameType, ehFrame, 3, "eh_frame_argv");
                    llvm::Value* argvForMain = isArgcArgv
                        ? argvPtrVal : static_cast<llvm::Value*>(nullPtr);
                    compiler->builder->CreateStore(
                        argvForMain, frameArgvGEP);

                    LLVMBackend::TypeAndValue intReturn;
                    intReturn.TypeName = "int";
                    LLVMBackend::DeclTypeAndValue frameParam;
                    frameParam.TypeName = "void";
                    frameParam.VariableName = "frame";
                    frameParam.Pointer = true;
                    RejectIfProgramMemberSlotTaken(ctx, name, "__program_main_" + name,
                        "int __program_main_" + name + "(void*)", intReturn, {frameParam});

                    auto* innerFn = llvm::Function::Create(
                        trampolineFnTy, llvm::Function::InternalLinkage,
                        "__program_main_" + name, *compiler->module);
                    auto* innerEntry = llvm::BasicBlock::Create(
                        *compiler->context, "entry", innerFn);
                    llvm::IRBuilder<> innerBuilder(innerEntry);
                    auto* innerFrame = innerBuilder.CreateBitCast(
                        innerFn->getArg(0), cflat_llvm::PointerTo(ehFrameType), "eh_frame");

                    auto* innerSelf = innerBuilder.CreateLoad(
                        voidPtrType, innerBuilder.CreateStructGEP(ehFrameType, innerFrame, 0), "self");
                    auto* innerArgsPtr = innerBuilder.CreateLoad(
                        voidPtrType, innerBuilder.CreateStructGEP(ehFrameType, innerFrame, 1), "args");
                    auto* innerArgc = innerBuilder.CreateLoad(
                        i32Type, innerBuilder.CreateStructGEP(ehFrameType, innerFrame, 2), "argc");
                    auto* innerArgv = innerBuilder.CreateLoad(
                        voidPtrType, innerBuilder.CreateStructGEP(ehFrameType, innerFrame, 3), "argv");

                    std::vector<llvm::Value*> innerMainArgs;
                    if (isImported)
                    {
                        if (isNoArgs)
                            innerMainArgs = {};
                        else if (isListArgs)
                            innerMainArgs = {innerBuilder.CreateLoad(
                                listStringType, innerArgsPtr, "args_val")};
                        else
                            innerMainArgs = {innerArgc, innerArgv};
                    }
                    else
                    {
                        if (isNoArgs)
                            innerMainArgs = {innerSelf};
                        else if (isListArgs)
                            innerMainArgs = {innerSelf, innerBuilder.CreateLoad(
                                listStringType, innerArgsPtr, "args_val")};
                        else
                            innerMainArgs = {innerSelf, innerArgc, innerArgv};
                    }
                    auto* innerResult = innerBuilder.CreateCall(
                        mainFn->getFunctionType(), mainFn, innerMainArgs, "main_result");
                    innerBuilder.CreateRet(innerResult);

                    // This call is C++ so clang owns the target personality and catch landing pad.
                    // A nonzero result means the C++ catch-all ran; converge on normal cleanup.
                    auto* guardResult = compiler->builder->CreateCall(
                        ehGuard->getFunctionType(), ehGuard, {innerFn, ehFrame, exitCodeGEP},
                        "eh_guard_result");
                    auto* guardNormalBB = llvm::BasicBlock::Create(
                        *compiler->context, "eh_guard_normal", trampolineFn);
                    auto* guardCatchBB = llvm::BasicBlock::Create(
                        *compiler->context, "eh_guard_catch", trampolineFn);
                    auto* guardCaught = compiler->builder->CreateICmpNE(
                        guardResult, compiler->builder->getInt32(0), "eh_caught");
                    compiler->builder->CreateCondBr(guardCaught, guardCatchBB, guardNormalBB);

                    compiler->builder->SetInsertPoint(guardCatchBB);
                    compiler->builder->CreateStore(
                        llvm::ConstantInt::get(i32Type, static_cast<uint64_t>(-1), true),
                        exitCodeGEP);
                    compiler->builder->CreateBr(cleanupBB);

                    compiler->builder->SetInsertPoint(guardNormalBB);
                    compiler->builder->CreateBr(cleanupBB);
                }
            }
            else
            {
                // No SEH here (Win32 or any POSIX target). On Win32 LLVM's x86 backend drops
                // the catch-handler body (_except_handler3 + catchpad/catchret -> broken EH
                // tables); POSIX has no SEH at all. Fall back to a plain call - a hardware fault
                // in main() is not recoverable on these targets.
                auto* callResult = compiler->builder->CreateCall(
                    mainFn->getFunctionType(), mainFn, mainArgs, "main_result");
                compiler->builder->CreateStore(callResult, exitCodeGEP);
                compiler->builder->CreateBr(cleanupBB);
            }

            // cleanupBB: shared teardown - both normal and exception paths converge here.
            compiler->builder->SetInsertPoint(cleanupBB);

            // Auto-close a directly-piped output stream: `producer >> consumer` synthesizes a hidden stream
            // with _autoClose set; explicit `p >> s; s >> q` also sets _out but closes manually - leave it alone.
            {
                unsigned outIdx = compiler->programTable[name].OutFieldIndex;
                auto* streamTy  = compiler->dataStructures.count("stream")
                                  ? compiler->dataStructures["stream"].StructType : nullptr;
                auto* closeFn   = FindMethodOf("close", "stream");
                unsigned autoCloseIdx = (unsigned)-1;
                if (streamTy)
                {
                    const auto& sfields = compiler->dataStructures["stream"].StructFields;
                    for (unsigned i = 0; i < sfields.size(); ++i)
                        if (sfields[i].VariableName == "_autoClose") { autoCloseIdx = i; break; }
                }
                if (outIdx != (unsigned)-1 && streamTy && closeFn && autoCloseIdx != (unsigned)-1)
                {
                    auto* streamPtrTy = cflat_llvm::PointerTo(streamTy);
                    auto* outGEP = compiler->builder->CreateStructGEP(progType, self, outIdx, "out_field_gep");
                    auto* outPtr = compiler->builder->CreateLoad(streamPtrTy, outGEP, "out_stream");
                    auto* outNotNull = compiler->builder->CreateICmpNE(
                        outPtr, llvm::ConstantPointerNull::get(streamPtrTy), "out_not_null");

                    auto* acChkBB  = llvm::BasicBlock::Create(*compiler->context, "autoclose_chk",  trampolineFn);
                    auto* acDoBB   = llvm::BasicBlock::Create(*compiler->context, "autoclose_do",   trampolineFn);
                    auto* acContBB = llvm::BasicBlock::Create(*compiler->context, "autoclose_cont", trampolineFn);
                    compiler->builder->CreateCondBr(outNotNull, acChkBB, acContBB);

                    compiler->builder->SetInsertPoint(acChkBB);
                    auto* acElemTy = streamTy->getStructElementType(autoCloseIdx);
                    auto* acGEP = compiler->builder->CreateStructGEP(streamTy, outPtr, autoCloseIdx, "autoclose_gep");
                    auto* acVal = compiler->builder->CreateLoad(acElemTy, acGEP, "autoclose");
                    auto* acTrue = compiler->builder->CreateICmpNE(
                        acVal, llvm::ConstantInt::get(acElemTy, 0), "autoclose_true");
                    compiler->builder->CreateCondBr(acTrue, acDoBB, acContBB);

                    compiler->builder->SetInsertPoint(acDoBB);
                    compiler->builder->CreateCall(closeFn->getFunctionType(), closeFn, {outPtr});
                    compiler->builder->CreateBr(acContBB);

                    compiler->builder->SetInsertPoint(acContBB);
                }
            }

            compiler->builder->CreateStore(llvm::Constant::getNullValue(fatTy), activeAllocGlobal);
            {
                auto* stdoutHookGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_stdout_hook, "stdout_hook_gep");
                compiler->builder->CreateStore(
                    llvm::Constant::getNullValue(hookFnPtrType), stdoutHookGEP);
                auto* stdinHookGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_stdin_hook, "stdin_hook_gep");
                compiler->builder->CreateStore(
                    llvm::Constant::getNullValue(stdinHookFnPtrType), stdinHookGEP);
                auto* stdinActiveGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_stdin_active, "stdin_active_gep");
                compiler->builder->CreateStore(
                    llvm::ConstantInt::getFalse(*compiler->context), stdinActiveGEP);
            }

            // Handle tracker cleanup: disable tracker first (so fclose won't re-enter the list),
            // then walk the linked list and fclose any handles still open from a crash.
            {
                auto* enabledGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_handle_tracker_enabled, "htrack_enabled_gep");
                compiler->builder->CreateStore(
                    llvm::ConstantInt::getFalse(*compiler->context), enabledGEP);
                auto* headFieldGEP = compiler->builder->CreateStructGEP(
                    progTlsType, progTlsGlobal, kPTLS_handle_tracker_head, "htrack_head_field_gep");

                auto* fcloseTy = llvm::FunctionType::get(i32Type, {voidPtrType}, false);
                auto* fcloseFn = compiler->module->getOrInsertFunction("fclose", fcloseTy).getCallee();

                auto* nodeTy = llvm::StructType::getTypeByName(*compiler->context, "__HandleNode");

                auto* htrackLoopBB  = llvm::BasicBlock::Create(*compiler->context, "htrack_loop",  trampolineFn);
                auto* htrackBodyBB  = llvm::BasicBlock::Create(*compiler->context, "htrack_body",  trampolineFn);
                auto* htrackCloseBB = llvm::BasicBlock::Create(*compiler->context, "htrack_close", trampolineFn);
                auto* htrackSkipBB  = llvm::BasicBlock::Create(*compiler->context, "htrack_skip",  trampolineFn);
                auto* htrackDoneBB  = llvm::BasicBlock::Create(*compiler->context, "htrack_done",  trampolineFn);
                compiler->builder->CreateBr(htrackLoopBB);

                // Loop header: load head, exit if null
                compiler->builder->SetInsertPoint(htrackLoopBB);
                auto* headVal  = compiler->builder->CreateLoad(voidPtrType, headFieldGEP, "htrack_head");
                auto* headNull = compiler->builder->CreateICmpEQ(
                    headVal,
                    llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(voidPtrType)),
                    "htrack_head_null");
                compiler->builder->CreateCondBr(headNull, htrackDoneBB, htrackBodyBB);

                // Loop body: load handle and next from node
                compiler->builder->SetInsertPoint(htrackBodyBB);
                auto* handleGEP = compiler->builder->CreateStructGEP(nodeTy, headVal, 0, "htrack_handle_gep");
                auto* handleVal = compiler->builder->CreateLoad(voidPtrType, handleGEP, "htrack_handle");
                auto* nextGEP   = compiler->builder->CreateStructGEP(nodeTy, headVal, 1, "htrack_next_gep");
                auto* nextVal   = compiler->builder->CreateLoad(voidPtrType, nextGEP, "htrack_next");
                auto* handleNull = compiler->builder->CreateICmpEQ(
                    handleVal,
                    llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(voidPtrType)),
                    "htrack_handle_null");
                compiler->builder->CreateCondBr(handleNull, htrackSkipBB, htrackCloseBB);

                // Close the handle
                compiler->builder->SetInsertPoint(htrackCloseBB);
                compiler->builder->CreateCall(fcloseTy, fcloseFn, {handleVal});
                compiler->builder->CreateBr(htrackSkipBB);

                // Advance head, free current node, continue loop
                compiler->builder->SetInsertPoint(htrackSkipBB);
                compiler->builder->CreateStore(nextVal, headFieldGEP);
                compiler->builder->CreateCall(freeFn->getFunctionType(), freeFn, {headVal});
                compiler->builder->CreateBr(htrackLoopBB);

                compiler->builder->SetInsertPoint(htrackDoneBB);
            }

            // Free argv array if ArgcArgv style (may be null on exception path before allocation).
            if (isArgcArgv && argvHolderAlloca)
            {
                auto* argvToFree = compiler->builder->CreateLoad(voidPtrType, argvHolderAlloca, "argv_to_free");
                compiler->builder->CreateCall(freeFn->getFunctionType(), freeFn, {argvToFree});
            }

            // Destruct the args list when main does NOT own it. Only main(move list<string>)
            // takes ownership (and frees it at scope exit); a no-arg or main(argc,argv) entry
            // never receives the list, so the packet's copy (_data buffer + owning string
            // elements) would otherwise leak. The active allocator is already nulled above, so
            // ~list$string frees under the CRT allocator the caller built the args with; the
            // argv array (which only borrows each element's _ptr) was just freed above.
            if (!isListArgs)
            {
                if (auto* argsDtor = compiler->GetOrCreateFullDestructor(listStringTypeName))
                    compiler->builder->CreateCall(argsDtor->getFunctionType(), argsDtor, {argsGEP});
            }

            compiler->builder->CreateCall(freeFn->getFunctionType(), freeFn, {ctxArg});
            auto* finalExitCode = compiler->builder->CreateLoad(i32Type, exitCodeGEP, "final_exit");
            compiler->CreateReturnCall(finalExitCode);
            compiler->CreateBlockBreak(nullptr, true);
        }

        // ======================================================================
        // EMIT run(): bool run(Name* this, list$string args)
        // Allocates args packet, spawns thread into self->_thread, returns
        // whether the thread started. Does NOT join - caller uses WaitForExit().
        // ======================================================================
        {
            LLVMBackend::TypeAndValue boolReturn;  boolReturn.TypeName = "bool";
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;  thisParam.VariableName = name + "__";  thisParam.Pointer = true;
            LLVMBackend::DeclTypeAndValue argsParam;
            argsParam.TypeName = listStringTypeName;  argsParam.VariableName = "args";
            argsParam.IsMove = true;  // run() takes ownership; caller's list is zeroed after the call

            RejectIfProgramMemberSlotTaken(ctx, name, "run", "bool run(move list<string>)",
                boolReturn, {thisParam, argsParam});
            auto* runFn = compiler->CreateFunctionDefinition("run", boolReturn, {thisParam, argsParam});
            compiler->programTable[name].RunFunction = runFn;

            auto* thisArg = runFn->getArg(0);   // Name*
            auto* argsArg = runFn->getArg(1);   // list$string by value (move)

            // Malloc the args packet (raw malloc - tracked alloc is per-thread)
            auto* pkgSize = compiler->GetTypeSizeBytes(runArgsType);
            auto* pkgRaw  = compiler->builder->CreateCall(
                mallocFn->getFunctionType(), mallocFn, {pkgSize}, "pkg_raw");
            auto* pkg = compiler->builder->CreateBitCast(pkgRaw, cflat_llvm::PointerTo(runArgsType), "pkg");

            // Store this -> pkg->self (field 0)
            auto* selfGEP = compiler->builder->CreateStructGEP(runArgsType, pkg, 0, "pkg_self_gep");
            compiler->builder->CreateStore(thisArg, selfGEP);

            // Store args -> pkg->args (field 1): use the original argument value (pre-alloca copy)
            auto* argsGEP = compiler->builder->CreateStructGEP(runArgsType, pkg, 1, "pkg_args_gep");
            compiler->builder->CreateStore(argsArg, argsGEP);

            // Zero run()'s args alloca so ~list$string is a no-op at scope exit.
            // Ownership of _data transfers to the packet; trampoline frees the packet on completion.
            {
                auto& runArgNV = compiler->stackNamedVariable.back().functionArgument["args"];
                if (runArgNV.BindOrder == 0) runArgNV.BindOrder = compiler->nextDeclSequence++;
                if (runArgNV.Storage != nullptr)
                    compiler->builder->CreateStore(
                        llvm::ConstantAggregateZero::get(listStringType), runArgNV.Storage);
            }

            // Init _stop_source before spawning - gives main() a live token to check
            if (stopSrcInitFn && stopSrcType)
            {
                auto* stopSrcGEP = compiler->builder->CreateStructGEP(
                    progType, thisArg, stopSrcIdx, "stop_src_gep");
                compiler->builder->CreateCall(
                    stopSrcInitFn->getFunctionType(), stopSrcInitFn, {stopSrcGEP});
            }

            // Get &self->_thread (stored field; initialized by the program ctor)
            auto* threadFieldGEP = compiler->builder->CreateStructGEP(
                progType, thisArg, threadIdx, "thread_field");

            // Thread.start(&self->_thread, trampoline, pkg) -> bool
            // Thread.start() takes a THIN function<int(void*)> - a bare C function
            // pointer. Pass the trampoline bitcast to the param's thin signature.
            auto* trampolineFn  = compiler->programTable[name].TrampolineFunction;
            auto* startFnParamTy = threadStartFn->getFunctionType()->getParamType(1);
            auto* trampolineThin = compiler->builder->CreateBitCast(trampolineFn, startFnParamTy, "tramp_thin");
            // fpConfig arg is 0 here: the program thread arms its FP environment
            // from self->_fpConfig inside the trampoline (EmitProgramRunWrapper),
            // not via Thread.start. Pass an explicit 0 to match the 3-param
            // start(fn, ctx, fpConfig) signature.
            auto* startResult = compiler->builder->CreateCall(
                threadStartFn->getFunctionType(), threadStartFn,
                {threadFieldGEP, trampolineThin, pkgRaw, compiler->builder->getInt32(0)}, "start_result");

            // On start failure: free pkg, return false
            auto* successBlock = llvm::BasicBlock::Create(*compiler->context, "start_ok",   runFn);
            auto* failBlock    = llvm::BasicBlock::Create(*compiler->context, "start_fail", runFn);
            compiler->builder->CreateCondBr(startResult, successBlock, failBlock);

            compiler->builder->SetInsertPoint(failBlock);
            compiler->builder->CreateCall(freeFn->getFunctionType(), freeFn, {pkgRaw});
            compiler->builder->CreateRet(compiler->builder->getFalse());

            // On start success: return true (trampoline owns pkg from here)
            compiler->builder->SetInsertPoint(successBlock);
            compiler->builder->CreateRet(compiler->builder->getTrue());

            compiler->CreateBlockBreak(nullptr, true);
        }

        // ======================================================================
        // EMIT WaitForExit(): void WaitForExit(Name* this)
        // Blocks until the program thread exits. exitCode field is readable after.
        // ======================================================================
        {
            LLVMBackend::TypeAndValue voidReturn;  voidReturn.TypeName = "void";
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;  thisParam.VariableName = name + "__";  thisParam.Pointer = true;

            RejectIfProgramMemberSlotTaken(ctx, name, "WaitForExit", "void WaitForExit()",
                voidReturn, {thisParam});
            compiler->CreateFunctionDefinition("WaitForExit", voidReturn, {thisParam});

            auto* thisArg = compiler->builder->GetInsertBlock()->getParent()->getArg(0);

            // Get &self->_thread and join
            auto* threadFieldGEP = compiler->builder->CreateStructGEP(
                progType, thisArg, threadIdx, "thread_field");
            compiler->builder->CreateCall(
                threadJoinFn->getFunctionType(), threadJoinFn, {threadFieldGEP});

            compiler->CreateReturnCall(nullptr);
            compiler->CreateBlockBreak(nullptr, true);
        }

        // ======================================================================
        // EMIT WaitForExit(stop_token): bool WaitForExit(Name* this, stop_token token)
        // Polls until the thread exits or the token is cancelled.
        // Returns true if thread exited; false if cancelled (thread NOT joined).
        // ======================================================================
        {
            auto* stopTokenType = compiler->dataStructures.count("stop_token")
                                  ? compiler->dataStructures["stop_token"].StructType : nullptr;
            auto* waitOrStopFn  = stopTokenType
                                  ? FindMethodOf("__wait_thread_or_stop", "Thread") : nullptr;

            if (stopTokenType && waitOrStopFn)
            {
                LLVMBackend::TypeAndValue boolReturn;   boolReturn.TypeName = "bool";
                LLVMBackend::DeclTypeAndValue thisParam;
                thisParam.TypeName = name;  thisParam.VariableName = name + "__";  thisParam.Pointer = true;
                LLVMBackend::DeclTypeAndValue tokenParam;
                tokenParam.TypeName = "stop_token";  tokenParam.VariableName = "token";

                RejectIfProgramMemberSlotTaken(ctx, name, "WaitForExit", "bool WaitForExit(stop_token)",
                    boolReturn, {thisParam, tokenParam});
                auto* waitFn = compiler->CreateFunctionDefinition("WaitForExit", boolReturn, {thisParam, tokenParam});

                auto* thisArg  = waitFn->getArg(0);
                auto* tokenArg = waitFn->getArg(1);

                auto* threadFieldGEP = compiler->builder->CreateStructGEP(
                    progType, thisArg, threadIdx, "thread_field");

                auto* result = compiler->builder->CreateCall(
                    waitOrStopFn->getFunctionType(), waitOrStopFn,
                    {threadFieldGEP, tokenArg}, "wait_result");

                compiler->builder->CreateRet(result);
                compiler->CreateBlockBreak(nullptr, true);
            }
        }

        // ======================================================================
        // EMIT WaitForExit(int): bool WaitForExit(Name* this, int timeoutMs)
        // Single try_join call with the given timeout. Returns true if the thread
        // exited within the timeout; false if still running (handles intact).
        // ======================================================================
        {
            auto* threadTryJoinFn = FindMethodOf("try_join", "Thread");
            if (threadTryJoinFn)
            {
                LLVMBackend::TypeAndValue boolReturn;  boolReturn.TypeName = "bool";
                LLVMBackend::DeclTypeAndValue thisParam;
                thisParam.TypeName = name;  thisParam.VariableName = name + "__";  thisParam.Pointer = true;
                LLVMBackend::DeclTypeAndValue msParam;
                msParam.TypeName = "int";  msParam.VariableName = "timeoutMs";

                RejectIfProgramMemberSlotTaken(ctx, name, "WaitForExit", "bool WaitForExit(int)",
                    boolReturn, {thisParam, msParam});
                auto* waitFn = compiler->CreateFunctionDefinition("WaitForExit", boolReturn, {thisParam, msParam});

                auto* thisArg = waitFn->getArg(0);
                auto* msArg   = waitFn->getArg(1);

                auto* threadFieldGEP = compiler->builder->CreateStructGEP(
                    progType, thisArg, threadIdx, "thread_field");

                auto* result = compiler->builder->CreateCall(
                    threadTryJoinFn->getFunctionType(), threadTryJoinFn,
                    {threadFieldGEP, msArg}, "try_join_result");

                compiler->builder->CreateRet(result);
                compiler->CreateBlockBreak(nullptr, true);
            }
        }

        // ======================================================================
        // EMIT RequestStop(): void RequestStop(Name* this)
        // Signals the program's _stop_source so main() can observe it via
        // _stop_source.get_token().stop_requested(). Cooperative - main() must check.
        // ======================================================================
        {
            if (stopSrcRequestStopFn && stopSrcType)
            {
                LLVMBackend::TypeAndValue voidReturn;  voidReturn.TypeName = "void";
                LLVMBackend::DeclTypeAndValue thisParam;
                thisParam.TypeName = name;  thisParam.VariableName = name + "__";  thisParam.Pointer = true;

                RejectIfProgramMemberSlotTaken(ctx, name, "RequestStop", "void RequestStop()",
                    voidReturn, {thisParam});
                compiler->CreateFunctionDefinition("RequestStop", voidReturn, {thisParam});

                auto* thisArg = compiler->builder->GetInsertBlock()->getParent()->getArg(0);

                auto* stopSrcGEP = compiler->builder->CreateStructGEP(
                    progType, thisArg, stopSrcIdx, "stop_src_gep");
                compiler->builder->CreateCall(
                    stopSrcRequestStopFn->getFunctionType(), stopSrcRequestStopFn, {stopSrcGEP});

                compiler->CreateReturnCall(nullptr);
                compiler->CreateBlockBreak(nullptr, true);
            }
        }

        // ======================================================================
        // EMIT Kill(): void Kill(Name* this)
        // Signals RequestStop() first (cooperative), then forcibly terminates
        // via TerminateThread. Leaks allocator state and thread-held resources.
        // ======================================================================
        {
            auto* threadTerminateFn = FindMethodOf("terminate", "Thread");
            if (threadTerminateFn)
            {
                LLVMBackend::TypeAndValue voidReturn;  voidReturn.TypeName = "void";
                LLVMBackend::DeclTypeAndValue thisParam;
                thisParam.TypeName = name;  thisParam.VariableName = name + "__";  thisParam.Pointer = true;

                RejectIfProgramMemberSlotTaken(ctx, name, "Kill", "void Kill()", voidReturn, {thisParam});
                compiler->CreateFunctionDefinition("Kill", voidReturn, {thisParam});

                auto* thisArg = compiler->builder->GetInsertBlock()->getParent()->getArg(0);

                // Signal the stop token first - gives cooperative loops a chance to observe it.
                if (stopSrcRequestStopFn && stopSrcType)
                {
                    auto* stopSrcGEP = compiler->builder->CreateStructGEP(
                        progType, thisArg, stopSrcIdx, "stop_src_gep");
                    compiler->builder->CreateCall(
                        stopSrcRequestStopFn->getFunctionType(), stopSrcRequestStopFn, {stopSrcGEP});
                }

                auto* threadFieldGEP = compiler->builder->CreateStructGEP(
                    progType, thisArg, threadIdx, "thread_field");
                compiler->builder->CreateCall(
                    threadTerminateFn->getFunctionType(), threadTerminateFn, {threadFieldGEP});

                compiler->CreateReturnCall(nullptr);
                compiler->CreateBlockBreak(nullptr, true);
            }
        }

        // ======================================================================
        // EMIT ~Name(): void ~Name(Name* this)
        // The program always has exactly one compiler-owned destructor that ends with
        // the builtin field teardown (free _allocator, dispose _stop_source, free the
        // consumer-owned inbox arena_channel - see EmitProgramSyntheticTeardown).
        //
        // When the user wrote their own ~Name(), ParseProgramDestructorDefinition already
        // emitted it with the teardown appended at the end and set Destructor, so we skip
        // this block. Otherwise we synthesize a ~Name() that is just the teardown.
        // Null-checks make it safe to call even if run() was never called.
        // ======================================================================
        if (compiler->dataStructures[name].Destructor == nullptr)
        {
            LLVMBackend::TypeAndValue voidReturn;  voidReturn.TypeName = "void";
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;  thisParam.VariableName = name + "__";  thisParam.Pointer = true;

            auto* dtorFn = compiler->CreateFunctionDefinition("~" + name, voidReturn, {thisParam});
            compiler->RegisterDestructor(name, dtorFn);

            EmitProgramSyntheticTeardown(name, dtorFn->getArg(0));

            compiler->CreateReturnCall(nullptr);
            compiler->CreateBlockBreak(nullptr, true);
        }

        // ======================================================================
        // EMIT exitCode(): int exitCode(Name* this)
        // Returns the exitCode field - satisfies the IProcess interface contract.
        // ======================================================================
        {
            LLVMBackend::TypeAndValue intReturn;  intReturn.TypeName = "int";
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;  thisParam.VariableName = name + "__";  thisParam.Pointer = true;

            RejectIfProgramMemberSlotTaken(ctx, name, "exitCode", "int exitCode()", intReturn, {thisParam});
            auto* exitCodeFn = compiler->CreateFunctionDefinition("exitCode", intReturn, {thisParam});

            auto* thisArg = exitCodeFn->getArg(0);
            auto* exitCodeGEP = compiler->builder->CreateStructGEP(
                progType, thisArg, exitCodeIdx, "exit_code_gep");
            auto* exitCodeVal = compiler->builder->CreateLoad(i32Type, exitCodeGEP, "exit_code");
            compiler->builder->CreateRet(exitCodeVal);
            compiler->CreateBlockBreak(nullptr, true);
        }
    }

void MainListener::ParseImportedProgramDefinition(const std::string& name) {
        auto* compiler = compilerLLVM;
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);

        if (compiler->IsVerbose())
            std::cout << "[verbose]     parse imported program: " << name << "\n";

        // No user-declared fields - only synthetic fields
        std::vector<LLVMBackend::DeclTypeAndValue> declList;

        unsigned exitCodeFieldIndex     = (unsigned)declList.size();
        unsigned threadFieldIndex       = exitCodeFieldIndex + 1;
        unsigned allocatorFieldIndex    = threadFieldIndex + 1;
        unsigned onStdoutFieldIndex      = allocatorFieldIndex + 1;
        unsigned onStdinFieldIndex       = onStdoutFieldIndex + 1;
        unsigned onStdinReturnFieldIndex = onStdinFieldIndex + 1;
        unsigned stopSrcFieldIndex       = onStdinReturnFieldIndex + 1;
        unsigned trackHandlesFieldIndex  = stopSrcFieldIndex + 1;
        unsigned useChannelFieldIndex    = trackHandlesFieldIndex + 1;
        unsigned fpConfigFieldIndex      = useChannelFieldIndex + 1;
        unsigned outFieldIndex           = (unsigned)-1;
        unsigned inStreamFieldIndex      = (unsigned)-1;
        unsigned inboxArenaFieldIndex    = (unsigned)-1;
        unsigned outboxFieldIndex        = (unsigned)-1;
        bool     hasStreamType           = compiler->dataStructures.count("stream") > 0;
        bool     hasArenaChannelType     = EnsureArenaChannelInstantiated(compiler);
        {
            LLVMBackend::DeclTypeAndValue exitCodeField;
            exitCodeField.TypeName     = "int";
            exitCodeField.VariableName = "exitCode";
            declList.push_back(exitCodeField);

            LLVMBackend::DeclTypeAndValue threadField;
            threadField.TypeName     = "Thread";
            threadField.VariableName = "_thread";
            declList.push_back(threadField);

            LLVMBackend::DeclTypeAndValue allocatorField;
            allocatorField.TypeName     = "IAllocator";
            allocatorField.VariableName = "_allocator";
            allocatorField.IsInterface  = true;
            allocatorField.Pointer      = true;
            declList.push_back(allocatorField);

            LLVMBackend::DeclTypeAndValue onStdoutField;
            onStdoutField.VariableName          = "onStdout";
            onStdoutField.IsFunctionPointer     = true;
            onStdoutField.Rare.mut().FuncPtrReturnTypeName = "void";
            onStdoutField.Rare.mut().FuncPtrParams         = {{"char", true}, {"int", false}};
            declList.push_back(onStdoutField);

            LLVMBackend::DeclTypeAndValue onStdinField;
            onStdinField.VariableName          = "onStdin";
            onStdinField.IsFunctionPointer     = true;
            onStdinField.Rare.mut().FuncPtrReturnTypeName = "char";
            onStdinField.FuncPtrReturnPointer  = true;
            if (onStdinField.Rare.engaged()) onStdinField.Rare.mut().FuncPtrParams = {};
            declList.push_back(onStdinField);

            LLVMBackend::DeclTypeAndValue onStdinReturnField;
            onStdinReturnField.VariableName          = "onStdinReturn";
            onStdinReturnField.IsFunctionPointer     = true;
            onStdinReturnField.Rare.mut().FuncPtrReturnTypeName = "void";
            onStdinReturnField.Rare.mut().FuncPtrParams         = {{"char", true}};
            declList.push_back(onStdinReturnField);

            LLVMBackend::DeclTypeAndValue stopSrcField;
            stopSrcField.TypeName     = "stop_source";
            stopSrcField.VariableName = "_stop_source";
            declList.push_back(stopSrcField);

            LLVMBackend::DeclTypeAndValue trackHandlesField;
            trackHandlesField.TypeName     = "int";
            trackHandlesField.VariableName = "trackHandles";
            declList.push_back(trackHandlesField);

            LLVMBackend::DeclTypeAndValue useChannelField;
            useChannelField.TypeName     = "int";   // int not bool - avoids i1-in-ConstantStruct assertion
            useChannelField.VariableName = "useChannel";
            declList.push_back(useChannelField);

            LLVMBackend::DeclTypeAndValue fpConfigField;
            fpConfigField.TypeName     = "int";   // per-thread FP environment knob applied on the program thread
            fpConfigField.VariableName = "_fpConfig";
            declList.push_back(fpConfigField);

            if (hasStreamType) {
                LLVMBackend::DeclTypeAndValue outField;
                outField.TypeName     = "stream";
                outField.VariableName = "_out";
                outField.Pointer      = true;
                outFieldIndex = (unsigned)declList.size();
                declList.push_back(outField);

                LLVMBackend::DeclTypeAndValue inField;
                inField.TypeName     = "stream";
                inField.VariableName = "_in";
                inField.Pointer      = true;
                inStreamFieldIndex = (unsigned)declList.size();
                declList.push_back(inField);
            }

            // inbox / outbox: program-owned arena_channel handles for `a >> b` rich piping
            // (see ParseProgramDefinition for the full rationale). Both default null.
            if (hasArenaChannelType) {
                LLVMBackend::DeclTypeAndValue inboxArenaField;
                inboxArenaField.TypeName     = ArenaChannelTypeName(*compiler);
                inboxArenaField.VariableName = "inbox";
                inboxArenaField.Pointer      = true;
                inboxArenaFieldIndex = (unsigned)declList.size();
                declList.push_back(inboxArenaField);

                LLVMBackend::DeclTypeAndValue outboxField;
                outboxField.TypeName     = ArenaChannelTypeName(*compiler);
                outboxField.VariableName = "outbox";
                outboxField.Pointer      = true;
                outboxFieldIndex = (unsigned)declList.size();
                declList.push_back(outboxField);
            }
        }

        auto* structType = compiler->CreateStructType(name, declList);
        if (structType->isOpaque())
            structType->setBody(llvm::ArrayRef<llvm::Type*>());
        compiler->FlushPendingFunctionDeclarations(false);

        // Create default constructor
        {
            LLVMBackend::TypeAndValue returnType;
            returnType.TypeName = name;
            compiler->CreateFunctionDefinition(name, returnType, {});

            std::vector<llvm::Value*> initializers;
            std::vector<char> initializerUnsigned;
            for (auto& typeValue : declList)
            {
                llvm::Value* rvalue = nullptr;
                bool fieldSrcUnsigned = false;
                auto* initializer = typeValue.Initializer;
                // Unreachable today: this emitter's declList is entirely synthetic; wired for symmetry.
                auto* braceList = FieldDefaultBraceList(typeValue);
                if (braceList != nullptr || FieldHasEmptyCxxBraceInitializer(typeValue))
                {
                    // Emitting a real function body; clear the stale file-scope global_scope
                    // so the brace list's stores and calls lower as ordinary instructions.
                    GlobalScopeGuard defaultCtorScope(global_scope);
                    rvalue = ParseFieldDefaultBraceInitializer(name, typeValue, braceList);
                }
                else if (initializer)
                {
                    if (auto* ae = initializer->assignmentExpression())
                        rvalue = ParseFieldDefaultInitializer(name, typeValue, ae, &fieldSrcUnsigned);
                    else if (initializer->Default())
                    {
                        // Synthetic default-ctor body: clear the stale file-scope global_scope so a
                        // struct-typed field's `= default` runs that field's own default constructor
                        // (its field initializers) rather than zero-filling. See GenerateDefaultValue.
                        GlobalScopeGuard defaultCtorScope(global_scope);
                        rvalue = GenerateDefaultValue(typeValue);
                    }
                }
                if (rvalue == nullptr && compiler->GetType(typeValue)->isArrayTy())
                {
                    GlobalScopeGuard defaultCtorScope(global_scope);
                    rvalue = GenerateDefaultValue(typeValue);
                }
                initializers.push_back(rvalue);
                initializerUnsigned.push_back(fieldSrcUnsigned ? 1 : 0);
            }

            // Seed with zero (not undef) so fields lacking an explicit initializer read as
            // 0/null after `= default` / `= {}` instead of leaking stack garbage. Fields that
            // do have an initializer are overwritten by CreateInsertValue below, so a
            // fully-initialized struct optimizes to the same IR as the old undef seed.
            llvm::Value* structVal = llvm::Constant::getNullValue(structType);
            unsigned int idx = 0;
            for (auto* rvalue : initializers)
            {
                if (rvalue)
                {
                    auto* destType = structType->getTypeAtIndex(idx);
                    rvalue = compiler->Upconvert(rvalue, destType,
                        idx < initializerUnsigned.size() && initializerUnsigned[idx] != 0);
                    if (rvalue->getType() != destType && destType->isStructTy())
                    {
                        std::string fieldTypeName = declList[idx].TypeName;
                        // forceRoot: the GetFunction guard is an exact-key lookup, so a namespace walk
                        // here would call a same-named sibling type's ctor (layer 3).
                        if (compiler->GetFunction(fieldTypeName))
                            rvalue = compiler->CreateOverloadedFunctionCall(fieldTypeName, {}, true);
                        else
                            rvalue = llvm::Constant::getNullValue(destType);
                    }
                    structVal = compiler->CreateInsertValue(structVal, rvalue, idx);
                }
                idx++;
            }

            // exitCode = -1
            {
                auto* minusOne = llvm::ConstantInt::getSigned(
                    llvm::Type::getInt32Ty(*compiler->context), -1);
                structVal = compiler->CreateInsertValue(structVal, minusOne, exitCodeFieldIndex);
            }

            // _thread = Thread()
            if (auto* threadCtorFn = compiler->GetFunction("Thread"))
            {
                auto* threadInitVal = compiler->builder->CreateCall(
                    threadCtorFn->getFunctionType(), threadCtorFn, {}, "thread_init");
                structVal = compiler->CreateInsertValue(structVal, threadInitVal, threadFieldIndex);
            }

            // _allocator = zero (null fat-ptr)
            {
                auto* fatTy = compiler->GetFatPtrType();
                structVal = compiler->CreateInsertValue(
                    structVal, llvm::Constant::getNullValue(fatTy), allocatorFieldIndex);
            }

            // onStdout = nullptr
            {
                auto& onStdoutDecl = declList[onStdoutFieldIndex];
                auto* fieldType = compiler->GetType(onStdoutDecl);
                structVal = compiler->CreateInsertValue(
                    structVal, llvm::Constant::getNullValue(fieldType), onStdoutFieldIndex);
            }

            // onStdin = nullptr
            {
                auto& onStdinDecl = declList[onStdinFieldIndex];
                auto* fieldType = compiler->GetType(onStdinDecl);
                structVal = compiler->CreateInsertValue(
                    structVal, llvm::Constant::getNullValue(fieldType), onStdinFieldIndex);
            }

            // onStdinReturn = nullptr
            {
                auto& onStdinReturnDecl = declList[onStdinReturnFieldIndex];
                auto* fieldType = compiler->GetType(onStdinReturnDecl);
                structVal = compiler->CreateInsertValue(
                    structVal, llvm::Constant::getNullValue(fieldType), onStdinReturnFieldIndex);
            }

            // _stop_source = stop_source()
            if (auto* stopSrcCtorFn = compiler->GetFunction("stop_source"))
            {
                auto* stopSrcInitVal = CallNoArgCtorValue(compiler, stopSrcCtorFn, "stop_src_zero");
                structVal = compiler->CreateInsertValue(structVal, stopSrcInitVal, stopSrcFieldIndex);
            }

            // trackHandles = 0
            structVal = compiler->CreateInsertValue(
                structVal,
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(*compiler->context), 0),
                trackHandlesFieldIndex);

            // useChannel = 0 (opt-in; `p1 >> p2` only wires the arena channel when both are set)
            structVal = compiler->CreateInsertValue(
                structVal,
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(*compiler->context), 0),
                useChannelFieldIndex);

            // _fpConfig = 0 (no-op; user sets `prog._fpConfig = FP_*` to arm the program thread)
            structVal = compiler->CreateInsertValue(
                structVal,
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(*compiler->context), 0),
                fpConfigFieldIndex);

            // _out / _in = nullptr (only when stream.cb is imported)
            if (outFieldIndex != (unsigned)-1)
            {
                auto* streamTy = compiler->GetDataStructureType("stream");
                auto* nullStream = llvm::Constant::getNullValue(cflat_llvm::PointerTo(streamTy));
                structVal = compiler->CreateInsertValue(structVal, nullStream, outFieldIndex);
                structVal = compiler->CreateInsertValue(structVal, nullStream, inStreamFieldIndex);
            }

            // Allocate a non-null arena_channel shell: send/recv are no-ops on the uninitialized shell,
            // but a non-null `this` prevents crashes if recv/send is called before `>>` wires the channel.
            if (inboxArenaFieldIndex != (unsigned)-1)
            {
                auto* arenaTy = compiler->GetDataStructureType(
                    ArenaChannelTypeName(*compiler));
                llvm::Value* shell = EmitArenaChannelShellAlloc(compiler);
                if (!shell) shell = llvm::Constant::getNullValue(cflat_llvm::PointerTo(arenaTy));
                structVal = compiler->CreateInsertValue(structVal, shell, inboxArenaFieldIndex);
                structVal = compiler->CreateInsertValue(structVal, shell, outboxFieldIndex);
            }

            compiler->CreateReturnCall(structVal);
            compiler->CreateBlockBreak(nullptr, true);
        }

        ProcessPendingInstantiations();

        compiler->programTable[name].StructType          = structType;
        compiler->programTable[name].ConfigFields        = declList;
        compiler->programTable[name].ExitCodeFieldIndex  = exitCodeFieldIndex;
        compiler->programTable[name].ThreadFieldIndex    = threadFieldIndex;
        compiler->programTable[name].AllocatorFieldIndex = allocatorFieldIndex;
        compiler->programTable[name].OnStdoutFieldIndex       = onStdoutFieldIndex;
        compiler->programTable[name].OnStdinFieldIndex        = onStdinFieldIndex;
        compiler->programTable[name].OnStdinReturnFieldIndex  = onStdinReturnFieldIndex;
        compiler->programTable[name].StopSourceFieldIndex    = stopSrcFieldIndex;
        compiler->programTable[name].TrackHandlesFieldIndex  = trackHandlesFieldIndex;
        compiler->programTable[name].UseChannelFieldIndex    = useChannelFieldIndex;
        compiler->programTable[name].FpConfigFieldIndex      = fpConfigFieldIndex;
        compiler->programTable[name].OutFieldIndex           = outFieldIndex;
        compiler->programTable[name].InStreamFieldIndex      = inStreamFieldIndex;
        compiler->programTable[name].InboxArenaFieldIndex    = inboxArenaFieldIndex;
        compiler->programTable[name].OutboxFieldIndex        = outboxFieldIndex;
        // IsImportedProgram and MainFunction were already set by LLVMBackend.cpp pre-scan

        // All imported programs implicitly implement IProcess.
        compiler->programTable[name].Interfaces = { "IProcess" };

        EmitProgramRunWrapper(name);
    }

void MainListener::ParseProgramDefinition(CFlatParser::ProgramDefinitionContext* ctx) {
        auto* compiler = Compiler(ctx);
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        if (ctx->children.empty() || ctx->children[0]->getText() != "program")
            compiler->LogError("expected 'program' at the start of a program definition");
        std::string name = ctx->directDeclarator()->getText();

        if (compiler->IsVerbose())
            std::cout << "[verbose]     parse program: " << name << "\n";

        // Queue generic types used in field declarations and function parameters
        if (activeTypeSubstitutions.empty())
        {
            for (auto decl : ctx->declaration())
                ScanAndQueueGenericTypeUses(decl, true, nullptr, false, false, true);
            for (auto func : ctx->functionDefinition())
                ScanAndQueueGenericTypeUses(func, true, nullptr, false, false, true);
            ProcessPendingInstantiations();
        }

        auto declList = ParseDeclarationList(ctx->declaration());

        // Guard against user fields clashing with auto-injected synthetic fields
        for (auto& field : declList)
        {
            if (field.VariableName == "exitCode" || field.VariableName == "_thread"
                || field.VariableName == "_allocator" || field.VariableName == "onStdout"
                || field.VariableName == "onStdin" || field.VariableName == "onStdinReturn"
                || field.VariableName == "_stop_source" || field.VariableName == "inbox"
                || field.VariableName == "outbox" || field.VariableName == "useChannel"
                || field.VariableName == "trackHandles" || field.VariableName == "_out" || field.VariableName == "_in"
                || field.VariableName == "_fpConfig")
                compiler->LogError(std::format(
                    "program '{}': field name '{}' is reserved", name, field.VariableName));
        }

        // Inject synthetic fields after user-declared ones. trackHandles is i32 to avoid i1-in-ConstantStruct
        // LLVM assertion. stream and arena_channel fields only injected when their .cb is imported.
        unsigned exitCodeFieldIndex     = (unsigned)declList.size();
        unsigned threadFieldIndex       = exitCodeFieldIndex + 1;
        unsigned allocatorFieldIndex    = threadFieldIndex + 1;
        unsigned onStdoutFieldIndex      = allocatorFieldIndex + 1;
        unsigned onStdinFieldIndex       = onStdoutFieldIndex + 1;
        unsigned onStdinReturnFieldIndex = onStdinFieldIndex + 1;
        unsigned stopSrcFieldIndex       = onStdinReturnFieldIndex + 1;
        unsigned trackHandlesFieldIndex  = stopSrcFieldIndex + 1;
        unsigned useChannelFieldIndex    = trackHandlesFieldIndex + 1;
        unsigned fpConfigFieldIndex      = useChannelFieldIndex + 1;
        unsigned outFieldIndex           = (unsigned)-1;  // set below if stream.cb is imported
        unsigned inStreamFieldIndex      = (unsigned)-1;  // set below if stream.cb is imported
        unsigned inboxArenaFieldIndex    = (unsigned)-1;  // set below if arena_channel.cb is imported
        unsigned outboxFieldIndex        = (unsigned)-1;  // set below if arena_channel.cb is imported
        bool     hasStreamType           = compiler->dataStructures.count("stream") > 0;
        bool     hasArenaChannelType     = EnsureArenaChannelInstantiated(compiler);
        {
            LLVMBackend::DeclTypeAndValue exitCodeField;
            exitCodeField.TypeName     = "int";
            exitCodeField.VariableName = "exitCode";
            declList.push_back(exitCodeField);

            LLVMBackend::DeclTypeAndValue threadField;
            threadField.TypeName     = "Thread";
            threadField.VariableName = "_thread";
            declList.push_back(threadField);

            LLVMBackend::DeclTypeAndValue allocatorField;
            allocatorField.TypeName     = "IAllocator";
            allocatorField.VariableName = "_allocator";
            allocatorField.IsInterface  = true;
            allocatorField.Pointer      = true;
            declList.push_back(allocatorField);

            LLVMBackend::DeclTypeAndValue onStdoutField;
            onStdoutField.VariableName          = "onStdout";
            onStdoutField.IsFunctionPointer     = true;
            onStdoutField.Rare.mut().FuncPtrReturnTypeName = "void";
            onStdoutField.Rare.mut().FuncPtrParams         = {{"char", true}, {"int", false}};
            declList.push_back(onStdoutField);

            LLVMBackend::DeclTypeAndValue onStdinField;
            onStdinField.VariableName          = "onStdin";
            onStdinField.IsFunctionPointer     = true;
            onStdinField.Rare.mut().FuncPtrReturnTypeName = "char";
            onStdinField.FuncPtrReturnPointer  = true;
            if (onStdinField.Rare.engaged()) onStdinField.Rare.mut().FuncPtrParams = {};
            declList.push_back(onStdinField);

            LLVMBackend::DeclTypeAndValue onStdinReturnField;
            onStdinReturnField.VariableName          = "onStdinReturn";
            onStdinReturnField.IsFunctionPointer     = true;
            onStdinReturnField.Rare.mut().FuncPtrReturnTypeName = "void";
            onStdinReturnField.Rare.mut().FuncPtrParams         = {{"char", true}};
            declList.push_back(onStdinReturnField);

            LLVMBackend::DeclTypeAndValue stopSrcField;
            stopSrcField.TypeName     = "stop_source";
            stopSrcField.VariableName = "_stop_source";
            declList.push_back(stopSrcField);

            LLVMBackend::DeclTypeAndValue trackHandlesField;
            trackHandlesField.TypeName     = "int";
            trackHandlesField.VariableName = "trackHandles";
            declList.push_back(trackHandlesField);

            LLVMBackend::DeclTypeAndValue useChannelField;
            useChannelField.TypeName     = "int";   // int not bool - avoids i1-in-ConstantStruct assertion
            useChannelField.VariableName = "useChannel";
            declList.push_back(useChannelField);

            LLVMBackend::DeclTypeAndValue fpConfigField;
            fpConfigField.TypeName     = "int";   // per-thread FP environment knob applied on the program thread
            fpConfigField.VariableName = "_fpConfig";
            declList.push_back(fpConfigField);

            if (hasStreamType) {
                LLVMBackend::DeclTypeAndValue outField;
                outField.TypeName     = "stream";
                outField.VariableName = "_out";
                outField.Pointer      = true;
                outFieldIndex = (unsigned)declList.size();
                declList.push_back(outField);

                LLVMBackend::DeclTypeAndValue inField;
                inField.TypeName     = "stream";
                inField.VariableName = "_in";
                inField.Pointer      = true;
                inStreamFieldIndex = (unsigned)declList.size();
                declList.push_back(inField);
            }

            // inbox / outbox: program-owned arena_channel handles - the messaging mailbox and
            // the `a >> b` rich-piping endpoints. Consumer owns inbox (lazily allocated by >>);
            // producer's outbox is bound to the consumer's inbox. Both default null - programs
            // that never message pay nothing.
            if (hasArenaChannelType) {
                LLVMBackend::DeclTypeAndValue inboxArenaField;
                inboxArenaField.TypeName     = ArenaChannelTypeName(*compiler);
                inboxArenaField.VariableName = "inbox";
                inboxArenaField.Pointer      = true;
                inboxArenaFieldIndex = (unsigned)declList.size();
                declList.push_back(inboxArenaField);

                LLVMBackend::DeclTypeAndValue outboxField;
                outboxField.TypeName     = ArenaChannelTypeName(*compiler);
                outboxField.VariableName = "outbox";
                outboxField.Pointer      = true;
                outboxFieldIndex = (unsigned)declList.size();
                declList.push_back(outboxField);
            }
        }

        // Build struct type with user fields + synthetic fields
        auto* structType = compiler->CreateStructType(name, declList);
        if (structType->isOpaque())
            structType->setBody(llvm::ArrayRef<llvm::Type*>());
        compiler->FlushPendingFunctionDeclarations(false);

        // Create default constructor (same pattern as ParseStructDefinition)
        {
            LLVMBackend::TypeAndValue returnType;
            returnType.TypeName = name;
            compiler->CreateFunctionDefinition(name, returnType, {});

            // The whole program is built in the caller's sret slot when it returns indirectly:
            // user fields are constructed in place (as the struct default ctor does), so a
            // self-referential C++ field is never bit-copied out of a temporary (T156).
            llvm::Value* sretDest = nullptr;
            if (compiler->currentFunctionAbiRecipe.retSlot.kind
                == LLVMBackend::AbiSlot::SRetReturn)
                sretDest = compiler->currentFunction->getArg(
                    compiler->SRetArgIndex(compiler->currentFunctionAbiRecipe));

            // User fields share the struct default ctor's field walk (a field initializer that
            // unwinds destroys the fields already built); synthetic fields are written below.
            llvm::Value* structVal = EmitAggregateFieldInitialization(name, structType, declList,
                                                                      exitCodeFieldIndex, sretDest);
            // Synthetic fields: a store through StructGEP into the sret slot, else an insertvalue.
            auto setSynthetic = [&](unsigned index, llvm::Value* value) {
                if (sretDest != nullptr)
                    compiler->builder->CreateStore(value, compiler->builder->CreateStructGEP(
                        structType, sretDest, index));
                else
                    structVal = compiler->CreateInsertValue(structVal, value, index);
            };

            // Synthetic field: exitCode = -1
            setSynthetic(exitCodeFieldIndex, llvm::ConstantInt::getSigned(
                llvm::Type::getInt32Ty(*compiler->context), -1));

            // Synthetic field: _thread = Thread()
            if (auto* threadCtorFn = compiler->GetFunction("Thread"))
            {
                auto* threadInitVal = compiler->builder->CreateCall(
                    threadCtorFn->getFunctionType(), threadCtorFn, {}, "thread_init");
                setSynthetic(threadFieldIndex, threadInitVal);
            }

            // Synthetic field: _allocator = zero (null IAllocator fat-ptr)
            setSynthetic(allocatorFieldIndex, llvm::Constant::getNullValue(compiler->GetFatPtrType()));

            // Synthetic field: onStdout = nullptr (fat closure struct {i8*, i8*})
            setSynthetic(onStdoutFieldIndex, llvm::Constant::getNullValue(
                compiler->GetType(declList[onStdoutFieldIndex])));

            // Synthetic field: onStdin = nullptr (fat closure struct {i8*, i8*})
            setSynthetic(onStdinFieldIndex, llvm::Constant::getNullValue(
                compiler->GetType(declList[onStdinFieldIndex])));

            // Synthetic field: onStdinReturn = nullptr (fat closure struct {i8*, i8*})
            setSynthetic(onStdinReturnFieldIndex, llvm::Constant::getNullValue(
                compiler->GetType(declList[onStdinReturnFieldIndex])));

            // Synthetic field: _stop_source = stop_source() (zero-init; init() called in run())
            if (auto* stopSrcCtorFn = compiler->GetFunction("stop_source"))
            {
                auto* stopSrcInitVal = CallNoArgCtorValue(compiler, stopSrcCtorFn, "stop_src_zero");
                setSynthetic(stopSrcFieldIndex, stopSrcInitVal);
            }

            // Synthetic field: trackHandles = 0 (int, not bool - avoids i1-in-ConstantStruct assertion)
            setSynthetic(trackHandlesFieldIndex,
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(*compiler->context), 0));

            // Synthetic field: useChannel = 0 (opt-in arena-channel gate for `p1 >> p2`)
            setSynthetic(useChannelFieldIndex,
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(*compiler->context), 0));

            // Synthetic field: _fpConfig = 0 (no-op; user arms the program thread via `prog._fpConfig = FP_*`)
            setSynthetic(fpConfigFieldIndex,
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(*compiler->context), 0));

            // Synthetic fields: _out = nullptr, _in = nullptr (stream*; only present when stream.cb is imported)
            if (outFieldIndex != (unsigned)-1)
            {
                auto* streamTy = compiler->GetDataStructureType("stream");
                auto* nullStream = llvm::Constant::getNullValue(cflat_llvm::PointerTo(streamTy));
                setSynthetic(outFieldIndex, nullStream);
                setSynthetic(inStreamFieldIndex, nullStream);
            }

            // Allocate a non-null arena_channel shell: send/recv are no-ops on the uninitialized shell,
            // but a non-null `this` prevents crashes if recv/send is called before `>>` wires the channel.
            if (inboxArenaFieldIndex != (unsigned)-1)
            {
                auto* arenaTy = compiler->GetDataStructureType(
                    ArenaChannelTypeName(*compiler));
                llvm::Value* shell = EmitArenaChannelShellAlloc(compiler);
                if (!shell) shell = llvm::Constant::getNullValue(cflat_llvm::PointerTo(arenaTy));
                setSynthetic(inboxArenaFieldIndex, shell);
                setSynthetic(outboxFieldIndex, shell);
            }

            compiler->CreateReturnCall(sretDest != nullptr ? nullptr : structVal);
            compiler->CreateBlockBreak(nullptr, true);
        }

        // Register class fields in LSP index for dot-completion
        if (auto* s = compiler->GetSymbolSink())
        {
            auto sd = compiler->GetDataStructure(name);
            for (const auto& field : sd.StructFields)
            {
                if (field.VariableName.empty() || field.IsPadding
                    || field.IsAnonymousMember) continue;
                std::string annSig;
                for (const auto& ann : field.Annotations)
                {
                    annSig += "[" + ann.Name;
                    if (!ann.Value.empty()) annSig += "(" + ann.Value + ")";
                    annSig += "] ";
                }
                std::string typeSig = SpellTypeForSymbolDump(*compiler, field);
                LLVMBackend::TypeAndValue ownerType;
                ownerType.TypeName = name;
                const std::string displayFieldName = SpellType(*compiler, ownerType) + "." + field.VariableName;
                s->Register(SymbolKind::Field, name + "." + field.VariableName,
                            compiler->GetSourceFilePath(),
                            (int)ctx->getStart()->getLine(),
                            (int)ctx->getStart()->getCharPositionInLine(),
                            annSig + typeSig + " " + displayFieldName, {}, {}, displayFieldName);
            }
            std::unordered_set<std::string> promoted;
            std::function<void(const std::string&)> registerPromoted = [&](const std::string& nestedName)
            {
                const auto nested = compiler->GetDataStructure(nestedName);
                for (const auto& field : nested.StructFields)
                {
                    if (field.IsAnonymousMember)
                    {
                        registerPromoted(field.TypeName);
                        continue;
                    }
                    if (field.VariableName.empty() || !promoted.insert(field.VariableName).second) continue;
                    LLVMBackend::TypeAndValue ownerType{ .TypeName = name };
                    const std::string displayName = SpellType(*compiler, ownerType)
                        + "." + field.VariableName;
                    s->Register(SymbolKind::Field, name + "." + field.VariableName,
                        compiler->GetSourceFilePath(), (int)ctx->getStart()->getLine(),
                        (int)ctx->getStart()->getCharPositionInLine(),
                        SpellTypeForSymbolDump(*compiler, field) + " " + displayName,
                        {}, {}, displayName);
                }
            };
            for (const auto& field : sd.StructFields)
                if (field.IsAnonymousMember)
                    registerPromoted(field.TypeName);
        }

        // Parse member functions (includes user's main)
        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto func : ctx->functionDefinition())
            {
                global_scope = false;
                // Same rejection as the scanner - a constructor is ONLY a function with
                // no declarationSpecifiers (a same-named method is NOT one).
                if (func->declarationSpecifiers() == nullptr && getFunctionName(func) == name)
                    Compiler(func)->LogError(std::format(
                        "program '{}' does not support a user-defined constructor", name));
                else
                    ParseFunctionDefinition(func, name);
            }
        }

        // Set programTable field indices BEFORE parsing the destructor: a user ~Name()
        // is emitted as one destructor with the builtin field teardown appended at the
        // end (ParseProgramDestructorDefinition -> EmitProgramSyntheticTeardown), and the
        // teardown reads these indices.
        compiler->programTable[name].StructType          = structType;
        compiler->programTable[name].ConfigFields        = declList;
        compiler->programTable[name].ExitCodeFieldIndex  = exitCodeFieldIndex;
        compiler->programTable[name].ThreadFieldIndex    = threadFieldIndex;
        compiler->programTable[name].AllocatorFieldIndex = allocatorFieldIndex;
        compiler->programTable[name].OnStdoutFieldIndex       = onStdoutFieldIndex;
        compiler->programTable[name].OnStdinFieldIndex        = onStdinFieldIndex;
        compiler->programTable[name].OnStdinReturnFieldIndex  = onStdinReturnFieldIndex;
        compiler->programTable[name].StopSourceFieldIndex    = stopSrcFieldIndex;
        compiler->programTable[name].TrackHandlesFieldIndex  = trackHandlesFieldIndex;
        compiler->programTable[name].UseChannelFieldIndex    = useChannelFieldIndex;
        compiler->programTable[name].FpConfigFieldIndex      = fpConfigFieldIndex;
        compiler->programTable[name].OutFieldIndex           = outFieldIndex;
        compiler->programTable[name].InStreamFieldIndex      = inStreamFieldIndex;
        compiler->programTable[name].InboxArenaFieldIndex    = inboxArenaFieldIndex;
        compiler->programTable[name].OutboxFieldIndex        = outboxFieldIndex;

        // A `program X : IFace` implements the interface's fields out of its config fields
        // (user fields come first, synthetics are appended), so verify them here - eagerly,
        // at the program definition, exactly as a class does.
        for (const auto& iface : compiler->programTable[name].Interfaces)
            compiler->VerifyInterfaceFields(name, iface, compiler->programTable[name].ConfigFields);

        // Parse the user destructor if present (at most one). Emitted as a single
        // compiler-owned ~Name() whose user body runs first, then the builtin teardown.
        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto dtor : ctx->destructorDefinition())
            {
                global_scope = false;
                ParseProgramDestructorDefinition(dtor, name);
            }
        }

        // Flush instantiations (e.g. list$string from main's params) before emitting run()
        ProcessPendingInstantiations();

        // Emit auto-generated run(), WaitForExit(), and __program_run_Name trampoline
        EmitProgramRunWrapper(name, ctx);
    }

void MainListener::ParseClassDefinition(CFlatParser::ClassDefinitionContext* ctx, const std::string& nameOverride, const std::string& namespaceName) {
        ResolvedMembersScope memberScope_(resolvedMembers_, (const void*)ctx);
        auto* compiler = Compiler(ctx);
        const size_t deferredBodiesAtEntry = deferredGenericMemberBodies_.size();
        auto decl = ctx->directDeclarator();
        std::string baseName = decl->getText();
        std::string structName;
        // Set for the whole instance: its inline bodies name their own instance (see SharedStaticOwnerAt).
        LLVMBackend::ActiveAggregateInstanceScope instanceScope(*compiler, ctx, nameOverride);

        // Apply nameOverride first (for generic instantiations), then namespace
        if (!nameOverride.empty())
        {
            structName = nameOverride;
        }
        else if (!namespaceName.empty())
        {
            structName = namespaceName + "." + baseName;
        }
        else
        {
            structName = baseName;
        }
        // Nested members of a nest with statics wait for them (see EmitSharedStatics).
        // A generic instance drained while completing a later aggregate compiles as usual.
        llvm::SaveAndRestore<bool> ahead(completingAhead_,
            nameOverride.empty() ? completingAhead_ : layingOutAhead_ && NestHasStaticMembers(ctx));
        llvm::SaveAndRestore<std::string> requestOwner(aheadRequestOwner_,
            layingOutAhead_ && !layoutOnly_ && (!nameOverride.empty() || aheadRequestOwner_.empty())
                ? structName : aheadRequestOwner_);
        llvm::SaveAndRestore<bool> pastStatics(aheadPastStatics_, nameOverride.empty() && aheadPastStatics_);
        // An instance queues its field types and drains them later; a plain aggregate drains first.
        llvm::SaveAndRestore<bool> ownerIsInstance(aheadOwnerIsInstance_,
            !nameOverride.empty() || aheadOwnerIsInstance_);
        if (layingOutAhead_ && aheadRequestOwner_ == structName) aheadRequests_[structName];
        NestFrameScope nestFrameScope(*this, ctx, structName, !nameOverride.empty());
        const bool deferNestBodies = MustWaitForNestStatics(ctx, structName);
        bool deferBodiesForIncompleteTypeArgument = !nameOverride.empty()
            && std::any_of(activeTypeSubstitutions.begin(), activeTypeSubstitutions.end(),
                [&](const auto& substitution)
                {
                    const auto& arg = substitution.second;
                    if (compiler->gts.scannedTypeNames.count(arg) == 0
                        || compiler->gts.scannedInterfaceNames.count(arg) != 0) return false;
                    auto found = compiler->dataStructures.find(arg);
                    return found != compiler->dataStructures.end() && found->second.StructType != nullptr
                        && found->second.StructType->isOpaque();
                });
        auto hasInstantiatedGenericAncestor = [&](std::string scope)
        {
            while (!scope.empty())
            {
                if (instantiatedGenerics.count(scope) != 0) return true;
                auto parent = aggregateParentScopes_.find(scope);
                if (parent == aggregateParentScopes_.end() || parent->second == scope) break;
                scope = parent->second;
            }
            return false;
        };
        const bool predeclareConcreteMembers = !nameOverride.empty()
            || hasInstantiatedGenericAncestor(namespaceName);
        // Until the layout of an instance is set, drains build only what it needs.
        llvm::SaveAndRestore pendingLayout(layoutPending_,
            !nameOverride.empty() || (layoutPending_ && predeclareConcreteMembers));
        llvm::SaveAndRestore onDemand(layoutsOnDemand_, layoutPending_);
        llvm::SaveAndRestore stopAtLayout(layoutOnly_, layoutOnly_ && predeclareConcreteMembers);
        // Bodies of inline aggregate fields, emitted once this instance has its layout.
        std::vector<InlineAggregateBody> inlineBodies;
        llvm::SaveAndRestore inlineTarget(inlineBodies_, predeclareConcreteMembers ? &inlineBodies : nullptr);
        const bool deferNestedBodiesForIncompleteParent = HasEnclosingAggregateContext(ctx)
            && LacksMembers(namespaceName);
        // Mid-definition marker, as in ParseStructDefinition: nested flushes must not drain a
        // pointer-only record that names this class while its body is still being parsed.
        struct BeingDefinedScope
        {
            std::unordered_set<std::string>& names;
            std::string name;
            bool owned;
            ~BeingDefinedScope() { if (owned) names.erase(name); }
        } beingDefined{ compiler->gts.structsBeingDefined, structName,
            compiler->gts.structsBeingDefined.insert(structName).second };
        // The full pass of an instance laid out before: its members are declared after its fields.
        const bool laidOutBefore = !layoutOnly_ && !nameOverride.empty() && !LacksMembers(structName)
            && compiler->GetDataStructureType(structName) != nullptr;
        if (laidOutBefore) membersUndeclared_.insert(structName);
        auto membersDeclared = llvm::make_scope_exit([&] { if (laidOutBefore) membersUndeclared_.erase(structName); });
        if (compiler->TrackAggregateDefinitionSite(structName, DefinitionSiteText(compiler, ctx),
                ctx->genericTypeParameters() != nullptr))
            LogErrorContext(ctx, std::format("redefinition of '{}'", baseName));
        if (nameOverride.empty() || !aggregateParentScopes_.contains(structName))
            aggregateParentScopes_[structName] = !namespaceName.empty()
                ? namespaceName : NamespaceNameFromContext(compiler, ctx);
        aggregateDefinitionContexts_[structName] = ctx;

        // If this is a generic template definition (not an instantiation), store it and return.
        if (nameOverride.empty() && ctx->genericTypeParameters() != nullptr)
        {
            if (ctx->genericTypeParameters()->typeParameterList()->typeParameterEntry().empty())
                LogErrorContext(ctx, "generic definition needs at least one type parameter");
            RefuseConstTemplateParameters(ctx->genericTypeParameters());
            if (Compiler()->gts.scannedGenericInterfaceNames.count(structName) != 0
                || genericInterfaceTemplates.count(structName) != 0)
                LogErrorContext(ctx, std::format(
                    "generic class '{}' conflicts with a generic interface of the same name",
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = structName })));
            std::vector<std::string> valueParams;
            std::vector<std::string> valueDefaults;
            auto typeParams = ParseGenericTypeParameters(ctx->genericTypeParameters(), &valueParams,
                                                         &valueDefaults);
            genericClassTemplates[structName] = ctx;
            if (HasEnclosingAggregateContext(ctx))
                genericLexicalAliasScopes_[structName] = compiler->aliasScopeStack_;
            // Origin marker: a template DECLARED in a core library file. Read by
            // IsBorrowingContainerElementSink so a user type of the same name is not mistaken
            // for the core container.
            if (Compiler()->CurrentSourceIsCoreLibrary())
                Compiler()->gts.coreGenericTemplates.insert(structName);
            else
                Compiler()->gts.coreGenericTemplates.erase(structName);
            Compiler()->gts.genericTemplateNamespace[structName] = Compiler()->GetCurrentNamespace();
            Compiler()->RevokeGenericInterfaceInstances(structName);
            genericStructTypeParams[structName] = typeParams;
            genericStructValueParams[structName] = valueParams;
            Compiler()->gts.genericStructValueDefaults[structName] = valueDefaults;
            genericClassConstraints[structName] = ParseWhereClause(ctx->whereClause());
            ValidateGenericAggregateAliasNames(ctx, structName);
            return;
        }

        ValidateAnonymousMemberNames(ResolveAggregateMembers(ctx));
        // Validate type-level annotations against the registry (errors on unknown) and keep them
        // for storage on the StructData below. winrt/uuid are ordinary annotations from com.cb.
        auto classAnnotations = ParseAnnotationList(ctx->annotationList());

        // [winrt] class: lower to a thin COM object (vtable ptr + refcount + fields) instead of
        // the fat-ptr interface path. Exactly one interface is supported in this milestone. The
        // vtable struct is created up front so the injected lpVtbl field type resolves.
        bool isWinrt = std::any_of(classAnnotations.begin(), classAnnotations.end(),
                                   [](const auto& a) { return a.Name == "winrt"; });
        std::string winrtIface;
        std::string winrtVtblName;
        if (isWinrt)
        {
            auto ids = ctx->baseSpecifier();
            if (ids.empty() || BaseSpecifierName(ids[0]).empty())
            {
                LogErrorContext(ctx, "[winrt] class '"
                    + SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = structName })
                    + "' must implement exactly one interface");
                return;
            }
            if (ids.size() > 1)
            {
                LogErrorContext(ctx, "[winrt] class '"
                    + SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = structName })
                    + "' may implement only one interface in this milestone");
                return;
            }
            // Passed through verbatim: a WinMD projected interface is registered under its own
            // fully qualified spelling and must not go through CFlat namespace resolution.
            winrtIface = BaseSpecifierName(ids[0]);
            winrtVtblName = compiler->CreateWinrtVtableStruct(structName, winrtIface);

            // The value-returning member-call sugar `recv->Method()` produces an HResult<T>, a
            // type never spelled in user source - so prime its instantiation here (we have the
            // method return types) and record the mangled name for EmitWinrtSlotCall to build.
            if (const auto* methods = compiler->FindInterface(winrtIface))
                for (const auto& m : *methods)
                {
                    if (m.ReturnType.TypeName == "void" && !m.ReturnType.Pointer) continue;
                    std::string arg = m.ReturnType.TypeName + (m.ReturnType.Pointer ? "*" : "");
                    std::string mangled = MangledGenericName("HResult", { arg });
                    compiler->winrtSlotHResultType_[structName + "::" + m.Name] = mangled;
                    if (!instantiatedGenerics.count(mangled))
                    {
                        QueuePendingInstantiation("HResult", { arg }, mangled);
                        instantiatedGenerics.insert(mangled);
                    }
                }
            ProcessPendingInstantiations();
        }

        // Re-emission guard: if this struct was already fully emitted via a transitive import,
        // CreateFunctionDefinition's duplicate-skip leaves the builder out of scope - skip the walk.
        {
            auto sd = compiler->GetDataStructure(structName);
            if (sd.StructType != nullptr && !sd.StructType->isOpaque())
            {
                if (auto* existing = compiler->GetFunction(structName);
                    existing != nullptr && compiler->FunctionHasDefinition(existing))
                {
                    if (compiler->IsVerbose())
                        std::cout << "[verbose]     skipping duplicate struct definition: " << structName << "\n";
                    return;
                }
            }
        }

        if (compiler->IsVerbose())
            std::cout << "[verbose]     parse decl list: " << structName << "\n";

        LLVMBackend::AliasScopeGuard aliasScope(compiler);
        for (auto* nestedStruct : MemberStructDefinitions(ctx))
            if (nestedStruct->genericTypeParameters() != nullptr)
                ParseStructDefinition(nestedStruct, {}, structName);
        for (auto* nestedClass : MemberClassDefinitions(ctx))
            if (nestedClass->genericTypeParameters() != nullptr)
                ParseClassDefinition(nestedClass, {}, structName);
        CollectAggregateAliases(ctx, structName);
        for (auto* nestedStruct : MemberStructDefinitions(ctx))
            if (nestedStruct->genericTypeParameters() != nullptr)
            {
                const std::string key = structName + "." + nestedStruct->directDeclarator()->getText();
                auto it = genericStructTemplates.find(key);
                if (it != genericStructTemplates.end() && it->second == nestedStruct)
                    genericLexicalAliasScopes_[key] = compiler->aliasScopeStack_;
            }
        for (auto* nestedClass : MemberClassDefinitions(ctx))
            if (nestedClass->genericTypeParameters() != nullptr)
            {
                const std::string key = structName + "." + nestedClass->directDeclarator()->getText();
                auto it = genericClassTemplates.find(key);
                if (it != genericClassTemplates.end() && it->second == nestedClass)
                    genericLexicalAliasScopes_[key] = compiler->aliasScopeStack_;
            }
        compiler->SaveAggregateAliasScope(structName);
        RecordAggregateValueMembers(structName, ResolveAggregateMembers(ctx));

        // Nested bodies need the concrete owner's generic templates and static signatures.
        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto* func : MemberFunctionDefinitions(ctx))
            {
                if (func->genericTypeParameters() == nullptr
                    || (!FunctionDeclaresReturnType(func) && getFunctionName(func) == baseName))
                    continue;
                global_scope = false;
                if (func->genericTypeParameters()->typeParameterList()
                    ->typeParameterEntry().empty())
                    LogErrorContext(func->genericTypeParameters(),
                        "generic definition needs at least one type parameter");
                RefuseConstTemplateParameters(func->genericTypeParameters());
                const std::string key = structName + "." + getFunctionName(func);
                const std::string signature = GenericMemberTemplateSignature(func, compiler);
                const std::string scopeIdentity = "aggregate:" + structName;
                Compiler()->RecordGenericTemplateOrigin(key, signature, scopeIdentity,
                    func->getStart()->getLine(), func->getStart()->getCharPositionInLine());
                const size_t candidateIndex = Compiler()->gts.RegisterGenericFunctionTemplate(key, func);
                const std::string candidateKey =
                    GenericTemplateState::GenericFunctionCandidateKey(key, candidateIndex);
                Compiler()->gts.genericTemplateNamespace[candidateKey] = Compiler()->GetCurrentNamespace();
                if (candidateIndex == 0)
                    Compiler()->gts.genericTemplateNamespace[key] = Compiler()->GetCurrentNamespace();
                std::vector<std::string> valueParams;
                std::vector<std::string> valueDefaults;
                auto typeParams = ParseGenericTypeParameters(
                    func->genericTypeParameters(), &valueParams, &valueDefaults);
                genericFunctionTypeParams[candidateKey] = typeParams;
                genericFunctionValueParams[candidateKey] = valueParams;
                Compiler()->gts.genericFunctionValueDefaults[candidateKey] = valueDefaults;
                genericFunctionConstraints[candidateKey] = ParseWhereClause(func->whereClause());
                if (candidateIndex == 0)
                {
                    genericFunctionTypeParams[key] = typeParams;
                    genericFunctionValueParams[key] = valueParams;
                    Compiler()->gts.genericFunctionValueDefaults[key] = valueDefaults;
                    genericFunctionConstraints[key] = ParseWhereClause(func->whereClause());
                }
                const auto entries = func->genericTypeParameters()->typeParameterList()
                    ->typeParameterEntry();
                const bool hasPack = !entries.empty() && entries.back()->Ellipsis() != nullptr;
                Compiler()->gts.genericFunctionPackIndex[candidateKey] = hasPack
                    ? typeParams.size() - 1 : std::string::npos;
                if (candidateIndex == 0)
                    Compiler()->gts.genericFunctionPackIndex[key] = hasPack
                        ? typeParams.size() - 1 : std::string::npos;
            }
        }

        if (predeclareConcreteMembers)
        {
            for (auto* nestedStruct : MemberStructDefinitions(ctx))
                if (nestedStruct->genericTypeParameters() == nullptr)
                    compiler->CreateStructType(structName + "."
                        + nestedStruct->directDeclarator()->getText(), {});
            for (auto* nestedClass : MemberClassDefinitions(ctx))
                if (nestedClass->genericTypeParameters() == nullptr)
                    compiler->CreateStructType(structName + "."
                        + nestedClass->directDeclarator()->getText(), {});
            LLVMBackend::TypeAndValue outerType{ .TypeName = structName };
            AggregateTypeScopeGuard typeScope(structScopeStack, structName);
            PreDeclareInstantiationMembers(compiler, MemberFunctionDefinitions(ctx),
                baseName, structName, outerType, true);
        }

        // Process nested struct/class definitions before fields so their types are available
        std::vector<antlr4::ParserRuleContext*> nestedDefinitions;
        for (auto* nestedStruct : MemberStructDefinitions(ctx))
        {
            const std::string key = structName + "." + nestedStruct->directDeclarator()->getText();
            auto it = genericStructTemplates.find(key);
            if (nestedStruct->genericTypeParameters() == nullptr
                || it == genericStructTemplates.end() || it->second != nestedStruct)
                nestedDefinitions.push_back(nestedStruct);
        }
        for (auto* nestedClass : MemberClassDefinitions(ctx))
        {
            const std::string key = structName + "." + nestedClass->directDeclarator()->getText();
            auto it = genericClassTemplates.find(key);
            if (nestedClass->genericTypeParameters() == nullptr
                || it == genericClassTemplates.end() || it->second != nestedClass)
                nestedDefinitions.push_back(nestedClass);
        }
        {
            // This instance has no members yet: a nested definition builds only the instances it names.
            HeldInstances held(*this, predeclareConcreteMembers && !layoutOnly_ && !nestedDefinitions.empty());
            for (auto* nested : OrderNestedDefinitions(nestedDefinitions, structName, namespaceName))
                if (auto* nestedStruct = RuleAs<CFlatParser::StructDefinitionContext>(nested))
                    ParseStructDefinition(nestedStruct, {}, structName);
                else
                    ParseClassDefinition(RuleAs<CFlatParser::ClassDefinitionContext>(nested), {}, structName);
        }

        // Push scope so unqualified nested type names resolve (e.g. Inner -> Outer.Inner)
        structScopeStack.push_back(structName);

        auto declarationList = MemberDeclarations(ctx);
        std::vector<llvm::Type*> types;

        // Queue generic types named by field declarations and initializers before they are emitted.
        // A declaration naming an active pack is skipped: its element types are not known yet.
        for (auto decl : declarationList)
            if (!NamesActivePack(decl, activePackSubstitutions))
                ScanAndQueueGenericTypeUses(decl, true, nullptr, false, false, true);
        // A generic instance only queues: the body it sits in is still being built.
        if (activeTypeSubstitutions.empty())
            ProcessPendingInstantiations();

        // Build field list, expanding pack fields (T... fieldName -> fieldName_0, fieldName_1, ...)
        std::vector<LLVMBackend::DeclTypeAndValue> declList;
        SharedStaticMembers sharedStatics;
        auto rejectFixedArrayMemberPrototype = [&](CFlatParser::DeclarationContext* decl) {
            auto* specs = decl->declarationSpecifiers();
            if (specs == nullptr || decl->initDeclaratorList() == nullptr) return;
            std::string element;
            for (auto* spec : specs->declarationSpecifier())
            {
                if (auto* dims = ArrayDimsOf(spec); dims != nullptr && !dims->assignmentExpression().empty())
                {
                    if (spec->typeSpecifier() != nullptr)
                        element = CanonicalDeclarationTypeName(specs->declarationSpecifier(), spec->typeSpecifier()->getText());
                    break;
                }
            }
            if (element.empty()) return;
            for (auto* init : decl->initDeclaratorList()->initDeclarator())
            {
                auto* declarator = init->declarator();
                if (declarator == nullptr
                    || (declarator->parameterTypeList() == nullptr && declarator->children.size() <= 1)) continue;
                LogErrorContext(decl, std::format(
                    "member '{}' cannot return the fixed array '{}[N]' by value; return a struct with the array as a field or take an out-parameter",
                    declarator->directDeclarator()->getText(), element));
            }
        };
        unsigned anonymousMemberIndex = 0;
        for (auto* member : ResolveAggregateMembers(ctx))
        {
            auto* decl = member->declaration();
            if (decl == nullptr)
            {
                if (member->anonymousAggregateMember() != nullptr
                    || member->nestedAggregateField() != nullptr)
                    declList.push_back(ParseInlineAggregateField(structName, member, anonymousMemberIndex));
                continue;
            }
            rejectFixedArrayMemberPrototype(decl);
            std::string packParamName;
            if (decl->declarationSpecifiers())
            {
                for (auto* ds : decl->declarationSpecifiers()->declarationSpecifier())
                {
                    auto* ts = ds->typeSpecifier();
                    if (!ts || !ts->genericIdentifier() || ts->genericIdentifier()->genericTypeParameters()) continue;
                    auto* gid = ts->genericIdentifier();
                    if (!gid->Identifier()) continue;
                    std::string n = gid->Identifier()->getText();
                    if (activePackSubstitutions.count(n)) { packParamName = n; break; }
                }
            }

            if (packParamName.empty())
            {
                auto fields = ParseDeclarationList({decl});
                if (CollectSharedStatic(ctx, decl, fields, structName, declarationList, sharedStatics))
                    continue;
                for (auto& f : fields)
                    declList.push_back(f);
                continue;
            }

            std::string baseFieldName;
            if (auto* idl = decl->initDeclaratorList())
                if (!idl->initDeclarator().empty())
                    if (auto* d = idl->initDeclarator()[0]->declarator())
                        if (auto* dd = d->directDeclarator())
                            baseFieldName = getDirectDeclName(dd);

            auto& packTypes = activePackSubstitutions.at(packParamName);
            auto savedPackItemSubst = activeTypeSubstitutions;
            for (size_t i = 0; i < packTypes.size(); i++)
            {
                activeTypeSubstitutions.Bind(packParamName, packTypes[i]);
                auto expanded = ParseDeclarationList({decl});
                for (auto& f : expanded)
                {
                    f.VariableName = baseFieldName + "_" + std::to_string(i);
                    declList.push_back(f);
                }
            }
            activeTypeSubstitutions = savedPackItemSubst;
        }

        // Process lock field groups: each group annotates its fields with GuardedBy.
        for (auto* lfg : MemberLockFieldGroups(ctx))
        {
            if (!NamesActivePack(lfg, activePackSubstitutions))
                ScanAndQueueGenericTypeUses(lfg, true, nullptr, false, false, true);

            auto groupArgs = lfg->lockClause()->lockArgList()->expression();
            if (groupArgs.empty()) continue;
            std::string guardianName = GetLockArgCanonical(groupArgs[0]);

            for (auto* decl : lfg->declaration())
            {
                auto groupFields = ParseDeclarationList({decl});
                if (CollectSharedStatic(ctx, decl, groupFields, structName, declarationList, sharedStatics, true))
                    continue;
                for (auto& f : groupFields)
                {
                    if (!guardianName.empty() || f.Rare.engaged()) f.Rare.mut().GuardedBy = guardianName;
                    declList.push_back(f);
                }
            }
        }

        auto incompleteEnclosingFieldType = [&](const LLVMBackend::DeclTypeAndValue& field) {
            if (!HasEnclosingAggregateContext(ctx)) return std::string{};
            auto* incomplete = compiler->FindIncompleteByValueAggregate(field, {}, false);
            if (incomplete == nullptr) return std::string{};
            std::string enclosingName = namespaceName;
            std::unordered_set<std::string> visited;
            while (!enclosingName.empty() && visited.insert(enclosingName).second
                && aggregateDefinitionContexts_.contains(enclosingName))
            {
                auto data = compiler->dataStructures.find(enclosingName);
                if (data != compiler->dataStructures.end()
                    && data->second.StructType == incomplete)
                    return enclosingName;
                auto parent = aggregateParentScopes_.find(enclosingName);
                if (parent == aggregateParentScopes_.end()
                    || !aggregateDefinitionContexts_.contains(parent->second)) break;
                enclosingName = parent->second;
            }
            return std::string{};
        };
        for (const auto& field : declList)
        {
            const std::string enclosingName = incompleteEnclosingFieldType(field);
            if (enclosingName.empty()) continue;
            const std::string enclosingType = SpellType(*compiler,
                LLVMBackend::TypeAndValue{ .TypeName = enclosingName });
            LogErrorContext(ctx, std::format(
                "nested field '{}' stores enclosing aggregate '{}' by value while it is incomplete; "
                "this can form a by-value cycle if the enclosing aggregate also stores this nested type. "
                "Use a pointer instead.", field.VariableName, enclosingType));
        }

        // Prepend the COM header fields (vtable pointer @0, refcount @1) so the user fields
        // follow. `new` wires lpVtbl/refcount after the constructor; both are zero meanwhile.
        if (isWinrt)
        {
            LLVMBackend::DeclTypeAndValue lpVtbl;
            lpVtbl.VariableName = "lpVtbl";
            lpVtbl.TypeName = winrtVtblName;
            lpVtbl.Pointer = true;
            LLVMBackend::DeclTypeAndValue refcount;
            refcount.VariableName = "__refcount";
            refcount.TypeName = "u32";
            declList.insert(declList.begin(), refcount);
            declList.insert(declList.begin(), lpVtbl);
        }

        if (compiler->IsVerbose())
            std::cout << "[verbose]     decl list has " << declList.size() << " fields\n";

        if (compiler->IsVerbose())
            std::cout << "[verbose]     create struct type: " << structName << "\n";
        // Capture `class alignas(N) Foo { ... }` before layout so trailing
        // padding can be inserted atomically by CreateStructType.
        uint64_t userAlign = 0;
        if (auto* alignSpec = ctx->alignmentSpecifier())
            userAlign = ParseAlignmentSpecifier(alignSpec);
        // A by-value member still queued gets its layout first: this one is padded and sized from it.
        if (!LayOutByValueMembers(declList))
        {
            structScopeStack.pop_back();
            return;
        }
        // `alignas(N)` on a MEMBER: synthetic `__padN` slots align the member's slot, and the
        // strictest member alignment becomes the class's own (raising alignof and sizeof).
        uint64_t fieldAlign = 0;
        declList = compiler->PadFieldsForAlignment(declList, fieldAlign, nullptr, userAlign);
        if (fieldAlign > userAlign) userAlign = fieldAlign;
        auto structType = compiler->CreateStructType(structName, declList, userAlign);
        // A class with zero fields still needs a sized (non-opaque) type
        // so that alloca/sizeof work correctly (e.g. when passed via interface).
        if (structType->isOpaque())
            structType->setBody(llvm::ArrayRef<llvm::Type*>());
        // Also in a layout alone: a holder built before this instance's members may cache the full destructor.
        if (!MemberDestructorDefinitions(ctx).empty()) PreRegisterDestructor(structName);
        PreRegisterInlineDestructors(inlineBodies);
        // Record validated type-level annotations for annotationof(Type,"Ann") queries.
        compiler->SetTypeAnnotations(structName, classAnnotations);
        // If the user wrote an explicit no-arg constructor, skip the auto-generated one.
        bool hasBareNoArgCtor = [&]() {
            for (auto* f : MemberFunctionDefinitions(ctx))
                if (!FunctionDeclaresReturnType(f) && getFunctionName(f) == baseName && !f->parameterTypeList())
                    return true;
            return false;
        }();
        // An all-defaulted ctor is ALSO a no-arg ctor: its cutoff-0 wrapper claims the same
        // symbol, so emitting the synthetic one too collides (see AllParametersDefaulted).
        bool hasAllDefaultedCtor = !hasBareNoArgCtor && [&]() {
            for (auto* f : MemberFunctionDefinitions(ctx))
                if (!FunctionDeclaresReturnType(f) && getFunctionName(f) == baseName && AllParametersDefaulted(f->parameterTypeList()))
                    return true;
            return false;
        }();
        bool hasExplicitNoArgCtor = hasBareNoArgCtor || hasAllDefaultedCtor;
        if (hasExplicitNoArgCtor)
            explicitNoArgConstructors_.insert(structName);
        // Known with the layout, as the no-arg fact: brace lists over it keep construct-then-replace.
        for (auto* f : MemberFunctionDefinitions(ctx))
            if (!FunctionDeclaresReturnType(f) && getFunctionName(f) == baseName)
                compiler->NoteUserConstructor(structName, hasExplicitNoArgCtor,
                                              f->constructorInitializerList() != nullptr, IsNoArgListConstructor(f));
        // Known with the layout: a body built while this instance waits asks for its interfaces.
        auto resolveImplsTypeArgs = [&](CFlatParser::GenericTypeParametersContext* gtp) -> std::vector<std::string>
        {
            std::vector<std::string> args;
            for (auto* entry : gtp->typeParameterList()->typeParameterEntry())
            {
                if (entry->Ellipsis() != nullptr)
                {
                    // Pack: expand T... -> [int, float, ...] via the pack substitution (keyed by the
                    // bare parameter name). A non-substituted element keeps its `*`/`unique` suffix.
                    std::string name = entry->typeSpecifier()
                        ? CanonicalTemplateTypeArgument(entry) : entry->getText();
                    auto packIt = activePackSubstitutions.find(name);
                    if (packIt != activePackSubstitutions.end())
                        for (const auto& t : packIt->second)
                            args.push_back(t);
                    else
                        args.push_back(ResolveTypeArgEntry(entry));
                }
                else
                {
                    // Reconstruct the full type-arg spelling (element + `*`/`[]` + `unique`/`alias`)
                    // via the canonical path; the bare typeSpecifier text dropped the declarator
                    // suffix and `unique` on the explicit base-clause form (class PB : IB<R*>).
                    args.push_back(ResolveTypeArgEntry(entry));
                }
            }
            return args;
        };

        std::vector<std::string> ifaceNames;
        struct GenericInterfaceBase
        {
            std::string TemplateName;
            std::string InstanceName;
            std::vector<std::string> TypeArgs;
        };
        std::vector<GenericInterfaceBase> genericInterfaceBases;
        {
            for (auto* spec : ctx->baseSpecifier())
            {
                std::string ifaceBaseName = BaseSpecifierName(spec);
                if (ifaceBaseName.empty()) continue;
                std::string ifaceName = ifaceBaseName;
                if (spec->genericTypeParameters() != nullptr)
                {
                    // A base clause names the TEMPLATE, so the spelling resolves through the
                    // generic key space (a bare 'IV<T>' inside namespace NS means NS.IV).
                    auto concreteTypeArgs = resolveImplsTypeArgs(spec->genericTypeParameters());
                    ifaceBaseName = compiler->ResolveGenericBaseAlias(ifaceBaseName);
                    ifaceName = MangledGenericName(ifaceBaseName, concreteTypeArgs);
                    // Built before the next body, so the list includes what it inherits from.
                    if (genericInterfaceTemplates.count(ifaceBaseName) != 0
                        && instantiatedGenerics.insert(ifaceName).second)
                        QueuePendingInstantiation(ifaceBaseName, concreteTypeArgs, ifaceName);
                    genericInterfaceBases.push_back(
                        GenericInterfaceBase{ ifaceBaseName, ifaceName, std::move(concreteTypeArgs) });
                }
                else
                {
                    ifaceName = compiler->ResolveInterfaceName(ifaceBaseName);
                }
                ifaceNames.push_back(ifaceName);
            }
            if (!ifaceNames.empty() && !isWinrt)
                compiler->RegisterStructInterfaces(structName, ifaceNames);
        }
        NoteDefaultedComparisons(MemberFunctionDefinitions(ctx), structName);
        if (layoutOnly_)
        {
            compiler->FlushPendingFunctionDeclarations(false);
            structScopeStack.pop_back();
            return;
        }
        layoutPending_ = false;
        if (laidOutBefore) membersUndeclared_.erase(structName);
        DeclareInlineAggregateMembers(inlineBodies);

        LLVMBackend::TypeAndValue returnType{ .TypeName = structName };
        auto functionList = MemberFunctionDefinitions(ctx);
        auto declaredFunctions = functionList;
        for (auto* group : MemberLockFieldGroups(ctx))
            for (auto* func : group->functionDefinition())
                declaredFunctions.push_back(func);
        // A static initializer that uses a queued instance (`Ot<T>.f()`) needs it whole, members included.
        const bool drainBeforeStatics = !nameOverride.empty() && !completingAhead_
            && StaticsNeedPendingInstances(sharedStatics);
        if (drainBeforeStatics)
        {
            PreDeclareInstantiationMembers(compiler, declaredFunctions, baseName, structName, returnType,
                false, true);
            // Only those: another one may use these statics.
            llvm::SaveAndRestore onlyNeeded(layoutPending_, true);
            auto savedSubst = activeTypeSubstitutions;
            ProcessPendingInstantiations();
            activeTypeSubstitutions = savedSubst;
        }
        if (nameOverride.empty())
            compiler->dataStructures[structName].StaticTraits = ComputeStaticTraits(compiler, ctx, structName);
        if (completingAhead_)
            DeferSharedStatics(ctx, structName, sharedStatics, declList, {}, deferredBodiesAtEntry,
                               !nameOverride.empty());
        else
            EmitSharedStatics(ctx, structName, sharedStatics, declList, {});
        layoutsOnDemand_ = false;
        if (aheadRequestOwner_ == structName) aheadPastStatics_ = true;
        compiler->FlushPendingFunctionDeclarations(false);
        RecheckPendingNontrivialCxxUnionMembers(structName);
        if (deferBodiesForIncompleteTypeArgument)
            for (const auto& field : declList)
                if (!field.Pointer && !field.ElemPointer && !field.IsArrayView
                    && std::any_of(activeTypeSubstitutions.begin(), activeTypeSubstitutions.end(),
                        [&](const auto& substitution)
                        { return field.TypeName == substitution.second; }))
                {
                    deferBodiesForIncompleteTypeArgument = false;
                    break;
                }
        if (compiler->IsVerbose())
            std::cout << "[verbose]     create default ctor: " << structName << "\n";
        // Member functions of this class. Pre-declare their signatures (for
        // instantiations) BEFORE the dependency flush below, so a sibling
        // instantiation pulled in by the flush can resolve calls back into this
        // type's methods to a forward declaration. See PreDeclareInstantiationMembers.
        auto needsDeferredMemberBody = [&](antlr4::ParserRuleContext* member)
        {
            return deferBodiesForIncompleteTypeArgument
                || GenericMemberNeedsDeferredBody(member);
        };
        // Deferred even without statics in the nest, as for any incomplete type.
        const bool deferNestedInstanceBodies = !nameOverride.empty() && InDeepInstanceRecursion();
        auto deferredOnItsOwn = [&](antlr4::ParserRuleContext* member)
        {
            const bool otherwise = preparsingAggregateLayouts_
                || (deferNestedBodiesForIncompleteParent && GenericMemberNeedsDeferredBody(member))
                || (!nameOverride.empty() && needsDeferredMemberBody(member));
            deferringForDepth_ = !otherwise && deferNestedInstanceBodies;
            return otherwise || deferNestedInstanceBodies;
        };
        bool usesImplicitMember = false;
        auto namesMember = [&](const std::string& memberName) {
            const bool fieldName = std::any_of(declList.begin(), declList.end(),
                [&](const auto& field) { return field.VariableName == memberName; });
            const bool methodName = std::any_of(functionList.begin(), functionList.end(),
                [&](auto* function) { return getFunctionName(function) == memberName; });
            return fieldName || methodName
                    || DeclaresBitfieldNamed(compiler, structName, memberName);
        };
        usesImplicitMember = FieldDefaultsNameMember(declList, namesMember);
        if (predeclareConcreteMembers && !drainBeforeStatics)
            PreDeclareInstantiationMembers(compiler, declaredFunctions, baseName, structName, returnType,
                false, true);
        // The class signatures have been pre-declared above, and its resolved interface list is
        // registered with the layout so generic interface ownership can inspect those concrete symbols.
        for (const auto& base : genericInterfaceBases)
        {
            std::unordered_map<std::string, std::string> ifaceSubstitutions;
            std::unordered_map<std::string, std::string> ifaceValueSubstitutions;
            std::unordered_map<std::string, std::vector<std::string>> ifacePackSubstitutions;
            const auto& ifaceTypeParams = genericInterfaceTypeParams[base.TemplateName];
            const auto& ifaceValueParams = genericInterfaceValueParams[base.TemplateName];
            auto ifacePackIdxIt = genericInterfacePackIndex.find(base.TemplateName);
            size_t ifacePackIdx = ifacePackIdxIt != genericInterfacePackIndex.end()
                ? ifacePackIdxIt->second : std::string::npos;
            if (ifacePackIdx == std::string::npos)
            {
                for (size_t i = 0; i < ifaceTypeParams.size() && i < base.TypeArgs.size(); i++)
                {
                    if (i < ifaceValueParams.size() && !ifaceValueParams[i].empty())
                        ifaceValueSubstitutions[ifaceTypeParams[i]] = base.TypeArgs[i];
                    else ifaceSubstitutions[ifaceTypeParams[i]] = base.TypeArgs[i];
                }
            }
            else
            {
                for (size_t i = 0; i < ifacePackIdx && i < base.TypeArgs.size(); i++)
                    ifaceSubstitutions[ifaceTypeParams[i]] = base.TypeArgs[i];
                ifacePackSubstitutions[ifaceTypeParams[ifacePackIdx]] =
                    std::vector<std::string>(base.TypeArgs.begin() + ifacePackIdx, base.TypeArgs.end());
            }
            InstantiateGenericInterface(base.TemplateName, base.InstanceName, ifaceSubstitutions,
                ifacePackSubstitutions, ifaceValueSubstitutions);
        }
        if (nestFrameScope.open && !completingAhead_) CompileWaitingNestMembers(nestFrameScope.deferredAtEntry);
        // Flush any nested generic instantiations queued while parsing field declarations,
        // so their constructors exist before this class's default constructor calls them.
        {
            auto savedSubst = activeTypeSubstitutions;
            ProcessPendingInstantiations();
            activeTypeSubstitutions = savedSubst;
        }
        for (const auto& body : inlineBodies) EmitInlineAggregateBody(body);
        compiler->NoteStructDefinitionWalked(structName, hasExplicitNoArgCtor);

        // Create default constructor (skipped when user provides an explicit no-arg ctor)
        auto emitDefaultCtor = [=, this]() mutable
        {
        if (!hasExplicitNoArgCtor)
        {
            auto funcDef = compiler->CreateFunctionDefinition(structName, returnType, {});
            ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);

            // The struct default ctor's field walk: a field initializer that unwinds destroys the
            // fields already built.
            llvm::Value* sretDest = nullptr;
            if (compiler->currentFunctionAbiRecipe.retSlot.kind
                == LLVMBackend::AbiSlot::SRetReturn)
                sretDest = compiler->currentFunction->getArg(
                    compiler->SRetArgIndex(compiler->currentFunctionAbiRecipe));
            const bool implicitInSlot = usesImplicitMember && sretDest != nullptr
                && HasNativeInPlaceField(declList);
            if (usesImplicitMember && !implicitInSlot)
            {
                llvm::Value* fieldDefaultsThis = sretDest != nullptr ? sretDest
                    : compiler->AllocaAtEntry(structType, nullptr,
                        structName + "__field_defaults");
                compiler->builder->CreateStore(llvm::Constant::getNullValue(structType),
                                               fieldDefaultsThis);
                LLVMBackend::TypeAndValue thisTv;
                thisTv.TypeName = structName;
                thisTv.VariableName = structName + "__";
                thisTv.Pointer = true;
                compiler->RegisterThisPointer(thisTv, fieldDefaultsThis, structType);

                LLVMBackend::UnwindPartialScope partialFields(*compiler);
                for (size_t fieldIndex = 0; fieldIndex < declList.size(); ++fieldIndex)
                {
                    bool fieldSrcUnsigned = false;
                    llvm::Value* rvalue = ComputeAggregateFieldDefault(
                        structName, structType, declList, fieldIndex, fieldSrcUnsigned,
                        fieldDefaultsThis);
                    rvalue = ResolveAggregateFieldValue(
                        structType, declList, fieldIndex, rvalue, fieldSrcUnsigned);
                    if (rvalue != nullptr)
                        compiler->builder->CreateStore(rvalue,
                            compiler->builder->CreateStructGEP(structType, fieldDefaultsThis,
                                                               (unsigned)fieldIndex));
                }
                partialFields.Release();
                compiler->CreateReturnCall(sretDest != nullptr ? nullptr
                    : compiler->builder->CreateLoad(structType, fieldDefaultsThis));
            }
            else
            {
                if (implicitInSlot)
                {
                    LLVMBackend::TypeAndValue thisTv;
                    thisTv.TypeName = structName;
                    thisTv.VariableName = structName + "__";
                    thisTv.Pointer = true;
                    compiler->RegisterThisPointer(thisTv, sretDest, structType);
                }
                llvm::Value* structVal = EmitAggregateFieldInitialization(structName, structType,
                    declList, SIZE_MAX, sretDest, nullptr, false, implicitInSlot);
                compiler->CreateReturnCall(sretDest != nullptr ? nullptr : structVal);
            }
            compiler->CreateBlockBreak(nullptr, true);
            EmitFieldDefaultFunctions(structName, structType, declList);
        } // end if (!hasExplicitNoArgCtor)
        };
        // A nested struct's default ctor may name the nest's statics (`int k = n + 1`).
        // Completed ahead: field defaults may name globals declared above this aggregate.
        if (deferNestBodies || completingAhead_
            || (preparsingAggregateLayouts_ && nameOverride.empty() && !HasEnclosingAggregateContext(ctx)))
        {
            // Holders compiled before the body must find the constructor, or they zero-fill.
            if (!hasExplicitNoArgCtor)
                compiler->CreateFunctionDeclaration(structName, returnType, {});
            DeferredGenericMemberBody deferred = CaptureMemberContext(ctx, structName);
            deferred.kind = DeferredGenericMemberKind::DefaultConstructor;
            deferred.waitForNestStatics = deferNestBodies;
            deferred.defaultConstructor = emitDefaultCtor;
            deferredGenericMemberBodies_.push_back(std::move(deferred));
        }
        else emitDefaultCtor();

        // Register class fields in LSP index for dot-completion
        if (auto* s = compiler->GetSymbolSink())
        {
            auto sd = compiler->GetDataStructure(structName);
            for (const auto& field : sd.StructFields)
            {
                if (field.VariableName.empty() || field.IsPadding
                    || field.IsAnonymousMember) continue;
                std::string annSig;
                for (const auto& ann : field.Annotations)
                {
                    annSig += "[" + ann.Name;
                    if (!ann.Value.empty()) annSig += "(" + ann.Value + ")";
                    annSig += "] ";
                }
                std::string typeSig = SpellTypeForSymbolDump(*compiler, field);
                LLVMBackend::TypeAndValue ownerType;
                ownerType.TypeName = structName;
                const std::string displayFieldName = SpellType(*compiler, ownerType) + "." + field.VariableName;
                s->Register(SymbolKind::Field, structName + "." + field.VariableName,
                            compiler->GetSourceFilePath(),
                            (int)ctx->getStart()->getLine(),
                            (int)ctx->getStart()->getCharPositionInLine(),
                            annSig + typeSig + " " + displayFieldName, {}, {}, displayFieldName);
            }
            std::unordered_set<std::string> promoted;
            std::function<void(const std::string&)> registerPromoted = [&](const std::string& nestedName)
            {
                const auto nested = compiler->GetDataStructure(nestedName);
                for (const auto& field : nested.StructFields)
                {
                    if (field.IsAnonymousMember)
                    {
                        registerPromoted(field.TypeName);
                        continue;
                    }
                    if (field.VariableName.empty() || !promoted.insert(field.VariableName).second) continue;
                    LLVMBackend::TypeAndValue ownerType{ .TypeName = structName };
                    const std::string displayName = SpellType(*compiler, ownerType)
                        + "." + field.VariableName;
                    s->Register(SymbolKind::Field, structName + "." + field.VariableName,
                        compiler->GetSourceFilePath(), (int)ctx->getStart()->getLine(),
                        (int)ctx->getStart()->getCharPositionInLine(),
                        SpellTypeForSymbolDump(*compiler, field) + " " + displayName,
                        {}, {}, displayName);
                }
            };
            for (const auto& field : sd.StructFields)
                if (field.IsAnonymousMember)
                    registerPromoted(field.TypeName);
        }

        // Member function signatures were pre-declared above (before the flush).

        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto func : functionList)
            {
                global_scope = false;
                std::string funcName = getFunctionName(func);
                if (compiler->IsVerbose())
                    std::cout << "[verbose]     parse member: " << structName << "." << funcName << "\n";
                // Constructor - same name as class (no-arg or with parameters)
                if (!FunctionDeclaresReturnType(func) && funcName == baseName)
                {
                    // This ctor IS the type's no-arg ctor when every parameter is defaulted and
                    // no bare 'T()' was written - it must seed fields itself, not self-delegate.
                    bool suppliesNoArgCtor = !hasBareNoArgCtor
                        && AllParametersDefaulted(func->parameterTypeList());
                    if (const bool onItsOwn = deferredOnItsOwn(func); onItsOwn || deferNestBodies)
                    {
                        DeferGenericMemberBody(func, ctx, structName,
                            DeferredGenericMemberKind::Constructor, {}, suppliesNoArgCtor,
                            SIZE_MAX, hasExplicitNoArgCtor, deferNestedBodiesForIncompleteParent || deferNestBodies);
                        deferredGenericMemberBodies_.back().waitForNestStatics = !onItsOwn;
                    }
                    else
                        ParseConstructorDefinition(func, structName, suppliesNoArgCtor, SIZE_MAX,
                                                   hasExplicitNoArgCtor);
                    continue;
                }
                // A generic member method - static or instance - is stored as a template keyed by
                // its owner ("Owner.method"). InstantiateGenericFunction re-derives the owner from
                // that key and emits an instance method with its implicit `this` parameter, so the
                // monomorphized body resolves the owner's fields like any other member.
                if (func->genericTypeParameters() != nullptr)
                {
                    continue;
                }
                else if (const bool onItsOwn = deferredOnItsOwn(func); onItsOwn || deferNestBodies)
                {
                    DeferGenericMemberBody(func, ctx, structName,
                        DeferredGenericMemberKind::Function,
                        (funcName == "operator new" || funcName == "operator delete" || isFunctionStatic(func))
                            ? structName + "." + funcName : std::string{}, false, SIZE_MAX, false,
                        deferNestedBodiesForIncompleteParent || deferNestBodies);
                    deferredGenericMemberBodies_.back().waitForNestStatics = !onItsOwn;
                }
                else if (funcName == "operator new" || funcName == "operator delete" || isFunctionStatic(func))
                {
                    ParseFunctionDefinition(func, {}, {}, structName + "." + funcName);
                }
                else
                    ParseFunctionDefinition(func, structName);
            }
        }

        // Parse functions declared inside positional lock groups.
        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto* lfg : MemberLockFieldGroups(ctx))
            {
                for (auto* func : lfg->functionDefinition())
                {
                    global_scope = false;
                    // Same rejection as the scanner - a constructor is ONLY a function
                    // with no declarationSpecifiers (a same-named method is NOT one).
                    if (func->declarationSpecifiers() == nullptr && getFunctionName(func) == baseName)
                        Compiler(func)->LogError(std::format(
                            "constructor '{}' is not allowed inside a lock field group", baseName));
                    else if (const bool onItsOwn = deferredOnItsOwn(func); onItsOwn || deferNestBodies)
                    {
                        DeferGenericMemberBody(func, ctx, structName,
                            DeferredGenericMemberKind::Function, {}, false, SIZE_MAX, false,
                            deferNestedBodiesForIncompleteParent || deferNestBodies);
                        deferredGenericMemberBodies_.back().waitForNestStatics = !onItsOwn;
                    }
                    else
                        ParseFunctionDefinition(func, structName);
                }
            }
        }

        // Parse destructor
        {
            GlobalScopeGuard scopeGuard(global_scope);
            for (auto dtor : MemberDestructorDefinitions(ctx))
            {
                global_scope = false;
                if (const bool onItsOwn = deferredOnItsOwn(dtor); onItsOwn || deferNestBodies)
                {
                    DeferGenericMemberBody(dtor, ctx, structName,
                        DeferredGenericMemberKind::Destructor, {}, false, SIZE_MAX, false,
                        deferNestedBodiesForIncompleteParent || deferNestBodies);
                    deferredGenericMemberBodies_.back().waitForNestStatics = !onItsOwn;
                }
                else
                    ParseDestructorDefinition(dtor, structName);
            }
        }

        // A [winrt] class emits COM runtime functions + the static vtable, else the fat-ptr vtables
        // are verified against the interface instances the method bodies resolved above.
        if (isWinrt)
        {
            compiler->EmitWinrtRuntime(structName, winrtIface, winrtVtblName);
        }
        else
        {
            compiler->RegisterStructInterfaces(structName, ifaceNames);
            // Before the walk a method naming a later type is not declared yet: checked at the class.
            const auto methods = MemberFunctionDefinitions(ctx);
            if (ctx->parent == nullptr || RuleAs<CFlatParser::ExternalDeclarationContext>(ctx->parent) == nullptr
                || std::ranges::none_of(methods, [&](auto* method) { return undeclaredMethods_.contains(method); }))
                for (const auto& interfaceName : ifaceNames)
                    compiler->VerifyInterfaceImplementation(structName, interfaceName);
            else
                uncheckedInterfaces_[structName] = ifaceNames;
        }

        // Process any generic instantiations that were queued during this class definition
        // ProcessPendingInstantiations();

        structScopeStack.pop_back();
        if (!preparsingAggregateLayouts_ && !deferNestedBodiesForIncompleteParent && !deferNestBodies)
            ProcessDeferredGenericMemberBodies(deferredBodiesAtEntry, true);
    }

std::vector<std::string> MainListener::ParseGenericTypeParameters(
    CFlatParser::GenericTypeParametersContext* genericParams, std::vector<std::string>* valueTypes,
    std::vector<std::string>* valueDefaults) {
        std::vector<std::string> typeParams;
        if (valueTypes != nullptr) valueTypes->clear();
        if (valueDefaults != nullptr) valueDefaults->clear();
        if (!genericParams)
            return typeParams;

        auto typeParamList = genericParams->typeParameterList();
        if (!typeParamList)
            return typeParams;

        bool seenPack = false;
        for (auto* entry : typeParamList->typeParameterEntry())
        {
            if (IsValueParameterDeclaration(entry))
            {
                if (ValueParameterTypeSpelling(entry).empty())
                {
                    LogErrorContext(entry, "value parameter must use an integral type: char, short, int, long, bool, i8, i16, i32, i64, i128, u8, u16, u32, u64, u128");
                    continue;
                }
                if (seenPack)
                {
                    LogErrorContext(entry, "Only the last type parameter may be a pack (T...)");
                    continue;
                }
                typeParams.push_back(entry->valueParameterDeclaration()->Identifier()->getText());
                if (valueTypes != nullptr) valueTypes->push_back(ValueParameterTypeSpelling(entry));
                if (valueDefaults != nullptr)
                {
                    std::string defaultSpelling;
                    if (auto* defExpr = entry->valueParameterDeclaration()->shiftExpression())
                    {
                        auto folded = FoldCompileTimeValueArgSpelling(Compiler(entry), defExpr);
                        if (!folded)
                            LogErrorContext(entry, std::format(
                                "default for value parameter '{}' must be a compile-time constant "
                                "(got '{}')", typeParams.back(), defExpr->getText()));
                        else
                            defaultSpelling = *folded;
                    }
                    valueDefaults->push_back(defaultSpelling);
                }
                continue;
            }
            auto* typeSpec = entry->typeSpecifier();
            // Generic type parameters must be simple identifiers, not built-in types
            if (!typeSpec || !typeSpec->genericIdentifier() || !typeSpec->genericIdentifier()->Identifier())
            {
                LogErrorContext(entry, "Generic type parameter must be an identifier, not a built-in type");
                continue;
            }
            if (seenPack)
            {
                LogErrorContext(entry, "Only the last type parameter may be a pack (T...)");
                continue;
            }
            typeParams.push_back(typeSpec->genericIdentifier()->Identifier()->getText());
            if (valueTypes != nullptr) valueTypes->push_back("");
            if (valueDefaults != nullptr) valueDefaults->push_back("");
            if (entry->Ellipsis() != nullptr)
            {
                seenPack = true;
                // The pack machinery binds every parameter through the TYPE substitution map, so
                // a value parameter alongside it would silently never be bound. Say so here
                // rather than let the body fail with "Undefined variable N".
                if (valueTypes != nullptr)
                    for (const auto& vt : *valueTypes)
                        if (!vt.empty())
                        {
                            LogErrorContext(entry, "a compile-time value parameter cannot be "
                                "combined with a parameter pack (T...) in the same generic");
                            break;
                        }
            }
        }

        // A default is only meaningful on a TRAILING parameter: a use site fills omitted
        // arguments from the right, so a defaulted parameter followed by a non-defaulted one
        // could never be omitted.
        if (valueDefaults != nullptr)
        {
            bool seenDefault = false;
            for (size_t i = 0; i < valueDefaults->size(); i++)
            {
                if (!(*valueDefaults)[i].empty()) { seenDefault = true; continue; }
                if (seenDefault)
                {
                    LogErrorContext(genericParams, std::format(
                        "generic parameter '{}' has no default but follows a parameter that does; "
                        "only trailing parameters may carry a default", typeParams[i]));
                    valueDefaults->assign(valueDefaults->size(), std::string{});
                    break;
                }
            }
        }

        return typeParams;
    }

std::unordered_map<std::string, std::vector<std::string>>
    MainListener::ParseWhereClause(CFlatParser::WhereClauseContext* wc) {
        std::unordered_map<std::string, std::vector<std::string>> result;
        if (!wc) return result;
        for (auto* constraint : wc->typeParameterConstraint())
        {
            if (constraint->assignmentExpression() != nullptr) continue;
            auto* target = constraint->genericIdentifier();
            auto* typeParam = constraint->Identifier();
            if (target == nullptr || typeParam == nullptr) continue;
            result[typeParam->getText()].push_back(target->getText());
        }
        return result;
    }

bool MainListener::CheckValueConstraints(
    const std::string& templateName,
    CFlatParser::WhereClauseContext* whereClause,
    const std::vector<std::string>& typeParams,
    const std::vector<std::string>& valueParams,
    const std::vector<std::string>& typeArgs) {
        if (whereClause == nullptr) return true;
        // The caller bound the type arguments: `sizeof(T)` in a constraint measures the bound type.
        const FoldTypeParamResolver resolveType = [this](const std::string& name) { return SubstitutedFoldType(name); };
        FoldTypeParamScope typeParamScope(&resolveType);

        auto findValueParam = [&](antlr4::tree::ParseTree* node) {
            std::string found;
            auto visit = [&](auto&& self, antlr4::tree::ParseTree* current) -> void {
                if (current == nullptr || !found.empty()) return;
                if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(current))
                {
                    for (size_t i = 0; i < typeParams.size() && i < valueParams.size(); i++)
                        if (!valueParams[i].empty() && terminal->getText() == typeParams[i])
                        {
                            found = typeParams[i];
                            return;
                        }
                }
                for (auto* child : current->children)
                    self(self, child);
            };
            visit(visit, node);
            return found;
        };

        std::string instantiation = templateName + "<";
        for (size_t i = 0; i < typeArgs.size(); i++)
        {
            if (i != 0) instantiation += ", ";
            instantiation += typeArgs[i];
        }
        instantiation += ">";

        for (auto* constraint : whereClause->typeParameterConstraint())
        {
            auto* predicate = constraint->assignmentExpression();
            if (predicate == nullptr) continue;

            auto folded = FoldCompileTimeIntWide(Compiler(), predicate);
            std::string constraintText = "where " + CollapsedSourceText(constraint);
            if (!folded)
            {
                Compiler()->LogError(std::format(
                    "constraint '{}' on '{}' does not fold to a compile-time constant",
                    constraintText, templateName));
                return false;
            }
            if (*folded != 0) continue;

            std::string valueName = findValueParam(predicate);
            std::string value = "0";
            for (size_t i = 0; i < typeParams.size() && i < valueParams.size(); i++)
                if (!valueName.empty() && typeParams[i] == valueName && i < typeArgs.size())
                    value = typeArgs[i];
            Compiler()->LogError(std::format(
                "constraint '{}' is not satisfied by '{}' ({} = {})",
                constraintText, instantiation, valueName.empty() ? "value" : valueName, value));
            return false;
        }
        return true;
    }

bool MainListener::CheckConstraints(
        const std::string& templateName,
        const std::vector<std::string>& typeParams,
        const std::vector<std::string>& typeArgs,
        const std::unordered_map<std::string, std::unordered_map<std::string, std::vector<std::string>>>& constraintMap,
        antlr4::ParserRuleContext* ctx) {
        auto cit = constraintMap.find(templateName);
        if (cit == constraintMap.end()) return true;

        std::unordered_map<std::string, std::string> substitutions;
        for (size_t i = 0; i < typeParams.size() && i < typeArgs.size(); i++)
            substitutions[typeParams[i]] = typeArgs[i];

        auto splitGeneric = [](const std::string& spelling, std::string& base,
                               std::vector<std::string>& args) {
            size_t lt = spelling.find('<');
            if (lt == std::string::npos || spelling.empty() || spelling.back() != '>')
                return false;
            base = spelling.substr(0, lt);
            args = SplitTopLevelTypeArgs(spelling.substr(lt + 1, spelling.size() - lt - 2));
            return !base.empty();
        };

        std::function<std::string(const std::string&)> substituteType;
        substituteType = [&](const std::string& spelling) {
            auto it = substitutions.find(spelling);
            if (it != substitutions.end()) return it->second;

            std::string base;
            std::vector<std::string> args;
            if (!splitGeneric(spelling, base, args)) return spelling;

            std::string result = base + "<";
            for (size_t i = 0; i < args.size(); i++)
            {
                if (i > 0) result += ",";
                result += substituteType(args[i]);
            }
            return result + ">";
        };

        std::function<std::string(const std::string&)> mangleType;
        mangleType = [&](const std::string& spelling) {
            std::string substituted = substituteType(spelling);
            std::string base;
            std::vector<std::string> args;
            if (!splitGeneric(substituted, base, args))
                return MangleTypeArg(Compiler(), substituted);

            std::vector<std::string> mangledArgs;
            for (const auto& arg : args)
            {
                std::string nestedBase;
                std::vector<std::string> nestedArgs;
                if (splitGeneric(arg, nestedBase, nestedArgs))
                    mangledArgs.push_back(mangleType(arg));
                else
                    mangledArgs.push_back(MangleTypeArg(Compiler(), arg));
            }
            return MangledGenericName(base, mangledArgs);
        };

        for (size_t i = 0; i < typeParams.size() && i < typeArgs.size(); i++)
        {
            auto pit = cit->second.find(typeParams[i]);
            if (pit == cit->second.end()) continue;
            for (const auto& iface : pit->second)
            {
                std::string sourceIface = substituteType(iface);
                std::string concreteIface = iface;
                std::string base;
                std::vector<std::string> args;
                if (splitGeneric(sourceIface, base, args))
                {
                    std::vector<std::string> mangledArgs;
                    mangledArgs.reserve(mangledArgs.size() + args.size());
                    for (const auto& arg : args)
                        mangledArgs.push_back(mangleType(arg));
                    concreteIface = MangledGenericName(base, mangledArgs);
                }

                if (!Compiler()->TypeImplementsInterface(typeArgs[i], concreteIface))
                {
                    Compiler()->LogError(std::format(
                        "type '{}' does not implement '{}', required by constraint 'where {} : {}'",
                        typeArgs[i], sourceIface, typeParams[i], iface));
                    return false;
                }
            }
        }
        return true;
    }

void MainListener::EmitCppStructConstructorThunk(
    antlr4::ParserRuleContext* ctx, CFlatParser::BlockItemListContext* body,
    const std::string& structName,
    const std::vector<LLVMBackend::DeclTypeAndValue>& fields,
    const std::vector<LLVMBackend::DeclTypeAndValue>& params,
    size_t ctorIndex)
{
        auto* compiler = Compiler(ctx);
        LLVMBackend::DeclTypeAndValue thisParam;
        thisParam.TypeName = structName;
        thisParam.VariableName = structName + "__";
        thisParam.Pointer = true;
        std::vector<LLVMBackend::TypeAndValue> allParams{ thisParam };
        allParams.insert(allParams.end(), params.begin(), params.end());
        LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
        const std::string thunkName = "__cflat_ctor_" + CppStructThunkStem(structName)
            + "_" + std::to_string(ctorIndex);
        compiler->definingCppStructCtorThunk_ = true;
        auto fn = compiler->CreateFunctionDefinition(thunkName, voidReturn, allParams,
                                                      true, false, ctx->getStart()->getLine());
        compiler->definingCppStructCtorThunk_ = false;
        if (fn->isMaterializable()
            || (!fn->empty() && cflat_llvm::GetTerminatorOrNull(&fn->getEntryBlock()) != nullptr))
            return;
        ActiveLocalEnumFunctionScope localEnumFunctionScope(compiler, fn->getName().str());
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        compiler->InitializeBlock(&fn->front(), false);
        LLVMBackend::AliasScopeGuard functionAliasScope(compiler);
        ReturnFlagGuard functionReturnFlagGuard(&straightLineReturned_);
        straightLineReturned_ = false;
        GlobalScopeGuard functionScope(global_scope);
        global_scope = false;

        auto* structType = compiler->GetDataStructureType(structName);
        auto* dstArg = compiler->FindLiveNamedVariable(structName + "__");
        llvm::Value* dst = nullptr;
        if (dstArg != nullptr)
            dst = dstArg->Storage != nullptr
                ? compiler->CreateLoad(dstArg->BaseType, dstArg->Storage) : dstArg->Primary;
        if (structType == nullptr || dst == nullptr)
        {
            compiler->LogErrorMessage("C++ struct constructor thunk has no destination storage");
            compiler->CreateReturnCall(nullptr);
            compiler->CreateBlockBreak(nullptr, true);
            compiler->ClearCurrentSubprogram();
            return;
        }
        compiler->RegisterThisPointer(thisParam, dst, structType);
        uint64_t fieldStart = 0;
        uint64_t fieldBytes = 0;
        if (compiler->GetGeneratedCxxFieldBlock(structName, fieldStart, fieldBytes))
        {
            auto* bytePtr = compiler->builder->CreateBitCast(
                dst, llvm::PointerType::get(compiler->builder->getInt8Ty(), 0));
            auto* blockPtr = compiler->builder->CreateInBoundsGEP(
                compiler->builder->getInt8Ty(), bytePtr,
                compiler->builder->getInt64(fieldStart), "cflat_ctor_fields");
            compiler->builder->CreateMemSet(blockPtr, compiler->builder->getInt8(0),
                compiler->builder->getInt64(fieldBytes), llvm::Align(1));
        }

        // The C++ constructor never completes if a field initializer or the body throws, so C++
        // runs no destructor thunk: an unwind destroys the CFlat fields already built here.
        LLVMBackend::UnwindPartialScope builtFields(*compiler);
        for (size_t fieldIndex = 0; fieldIndex < fields.size(); ++fieldIndex)
        {
            if (fieldIndex >= structType->getNumElements()) break;
            const auto& field = fields[fieldIndex];
            if (!field.IsCflatOwned || field.IsPadding) continue;
            auto* destinationType = structType->getTypeAtIndex((unsigned)fieldIndex);
            auto* fieldPtr = compiler->builder->CreateStructGEP(structType, dst,
                (unsigned)fieldIndex, field.VariableName);
            auto* fieldInit = field.Initializer;
            const bool defaultOnly = fieldInit == nullptr
                || fieldInit->Default() != nullptr;
            if (defaultOnly && !destinationType->isArrayTy()
                && EmitNontrivialCxxDefaultAt(fieldPtr, field))
            {
                compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                            fieldPtr, field.TypeName);
                continue;
            }
            // A CFlat struct holding a C++ member, with no initializer or an empty `{}`/`= default`,
            // is value-initialized in its slot by its own default constructor.
            if ((defaultOnly || FieldIsEmptyBraceDefault(field)) && destinationType->isStructTy()
                && !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
                && field.ConstArraySize == 0 && !compiler->IsCxxRecord(field.TypeName)
                && compiler->GetFunction(field.TypeName) != nullptr)
            {
                if (EmitStructDefaultInto(fieldPtr, field.TypeName) == nullptr)
                {
                    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                fieldPtr, field.TypeName);
                    continue;
                }
            }
            // A native ctor field (or array of them) is built in its slot, never copied in.
            const bool nativeField = HasNativeInPlaceField({ field });
            // An array of C++ class elements with no initializer, `= default` or `= {}` is seeded
            // element by element in its own slot.
            const bool cxxElementArray = destinationType->isArrayTy()
                && (fieldInit == nullptr || fieldInit->Default() != nullptr
                    || (fieldInit->LeftBrace() != nullptr && fieldInit->initializerList() == nullptr
                        && [&]() {
                            if (compiler->IsLoweredCFlatOnlyStruct(field.TypeName)) return true;
                            std::string bindError;
                            compiler->TryBindCxxImplicitDefaultCtor(field.TypeName, bindError);
                            return compiler->FindCxxDefaultCtor(field.TypeName) != nullptr;
                        }()))
                && !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
                && field.ConstArraySize > 0 && (compiler->IsCxxRecord(field.TypeName)
                    || compiler->IsLoweredCFlatOnlyStruct(field.TypeName));
            if ((nativeField && fieldInit == nullptr || cxxElementArray) && destinationType->isArrayTy()
                && FieldDefaultBraceList(field) == nullptr)
            {
                EmitFixedArrayDefaultInit(fieldPtr, field);
                llvm::Type* elemTy = nullptr;
                const uint64_t n = compiler->PeelFixedArrayType(destinationType, elemTy);
                compiler->NoteUnwindArrayPrefix(fieldPtr, elemTy,
                                                compiler->builder->getInt64(n), field.TypeName);
                continue;
            }
            // A C++ class field with an initializer is built in its slot, as the synthesized ctor
            // does: a temporary would be bit-copied, and a self-referential member would dangle.
            const bool cxxSlot = fieldInit != nullptr && !field.Pointer && !field.ElemPointer
                && !field.IsAlias && !field.IsArrayView && field.ConstArraySize == 0
                && destinationType->isStructTy()
                && (compiler->IsCxxRecord(field.TypeName) || FieldTakesLocalCxxRules(field));
            // A brace-built array of C++ class elements is built in the field's slot as well.
            const bool cxxArraySlot = fieldInit != nullptr && destinationType->isArrayTy()
                && !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
                && field.ConstArraySize > 0 && (compiler->IsCxxRecord(field.TypeName)
                    || compiler->IsLoweredCFlatOnlyStruct(field.TypeName))
                && (FieldDefaultBraceList(field) != nullptr || FieldHasEmptyCxxBraceInitializer(field));
            // An expression default is never armed whole: an inner call of it would take the slot.
            const bool armFieldSret = cxxArraySlot
                || (cxxSlot && (FieldDefaultBraceList(field) != nullptr
                    || FieldHasEmptyCxxBraceInitializer(field)))
                || (!cxxSlot && nativeField && destinationType->isStructTy()
                    && (fieldInit == nullptr || FieldDefaultBuildsInSlot(field)));
            if (armFieldSret)
            {
                compiler->pendingCxxSretDest_ = fieldPtr;
                compiler->pendingCxxSretTypeName_ = field.TypeName;
                compiler->pendingCxxSretReturn_ = true;
                compiler->pendingCxxSretForFixedArray_ = true;
            }
            llvm::Value* value = nullptr;
            bool valueUnsigned = false;
            bool fromBraceList = false;
            auto* brace = FieldDefaultBraceList(field);
            if (brace != nullptr || FieldHasEmptyCxxBraceInitializer(field))
            {
                value = ParseFieldDefaultBraceInitializer(structName, field, brace,
                                                          armFieldSret ? fieldPtr : nullptr);
                fromBraceList = true;
            }
            else if (field.Initializer != nullptr)
            {
                if (auto* assignment = field.Initializer->assignmentExpression())
                {
                    bool constructedInPlace = false;
                    value = ParseFieldDefaultInitializer(structName, field, assignment,
                        &valueUnsigned, cxxSlot ? fieldPtr : nullptr, &constructedInPlace);
                    if (constructedInPlace)
                    {
                        compiler->pendingCxxSretDest_ = nullptr;
                        compiler->pendingCxxSretTypeName_.clear();
                        compiler->pendingCxxSretReturn_ = false;
                        compiler->pendingCxxSretForFixedArray_ = false;
                        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                    fieldPtr, field.TypeName);
                        continue;
                    }
                }
                else if (field.Initializer->Default() != nullptr)
                    value = GenerateDefaultValue(field);
            }
            if (armFieldSret && value == nullptr && fieldInit == nullptr
                && compiler->GetFunction(field.TypeName) != nullptr)
                value = compiler->CreateOverloadedFunctionCall(field.TypeName, {}, true);
            if (armFieldSret)
            {
                const bool builtInSlot = compiler->pendingCxxSretDest_ == nullptr;
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                compiler->pendingCxxSretReturn_ = false;
                compiler->pendingCxxSretForFixedArray_ = false;
                if (builtInSlot)
                {
                    if (destinationType->isArrayTy())
                    {
                        // Every element was built in the slot: the whole prefix is live.
                        llvm::Type* elemTy = nullptr;
                        const uint64_t n = compiler->PeelFixedArrayType(destinationType, elemTy);
                        compiler->NoteUnwindArrayPrefix(fieldPtr, elemTy,
                                                        compiler->builder->getInt64(n), field.TypeName);
                    }
                    else
                        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                    fieldPtr, field.TypeName);
                    continue;
                }
            }
            if (value == nullptr && (destinationType->isStructTy() || destinationType->isArrayTy()))
                value = GenerateDefaultValue(field);
            if (value == nullptr) continue;
            if (!fromBraceList)
                value = compiler->Upconvert(value, destinationType, valueUnsigned);
            if (value->getType() != destinationType)
            {
                if (destinationType->isStructTy())
                    value = GenerateDefaultValue(field);
                else
                {
                    compiler->RefuseImplicitFloatToInt(value, destinationType, field.IsUnsignedInteger() != -1);
                    value = compiler->CreateCast(value, destinationType, false, field.IsUnsignedInteger() != -1);
                }
            }
            if (value != nullptr && value->getType() == destinationType)
            {
                compiler->builder->CreateStore(value, fieldPtr);
                if (destinationType->isArrayTy())
                {
                    llvm::Type* elemTy = nullptr;
                    const uint64_t n = compiler->PeelFixedArrayType(destinationType, elemTy);
                    compiler->NoteUnwindArrayPrefix(fieldPtr, elemTy,
                                                    compiler->builder->getInt64(n), field.TypeName);
                }
                else if (destinationType->isStructTy())
                    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                fieldPtr, field.TypeName);
            }
        }

        if (body != nullptr)
        {
            LLVMBackend::ConstructingScope constructing(compiler, dst);
            ParseBlockItemList(body);
        }
        compiler->CreateReturnCall(nullptr);
        compiler->CreateBlockBreak(nullptr, true);
        compiler->ClearCurrentSubprogram();
}

void MainListener::EmitCppStructDestructorThunk(
    antlr4::ParserRuleContext* ctx, const std::string& structName)
{
        auto* compiler = Compiler(ctx);
        LLVMBackend::DeclTypeAndValue thisParam;
        thisParam.TypeName = structName;
        thisParam.VariableName = structName + "__";
        thisParam.Pointer = true;
        LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
        const std::string thunkName = "__cflat_dtor_" + CppStructThunkStem(structName);
        auto fn = compiler->CreateFunctionDefinition(thunkName, voidReturn, { thisParam },
                                                      true, false, ctx->getStart()->getLine());
        if (fn->isMaterializable()
            || (!fn->empty() && cflat_llvm::GetTerminatorOrNull(&fn->getEntryBlock()) != nullptr))
            return;
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        compiler->InitializeBlock(&fn->front(), false);
        LLVMBackend::AliasScopeGuard functionAliasScope(compiler);
        ReturnFlagGuard functionReturnFlagGuard(&straightLineReturned_);
        straightLineReturned_ = false;
        GlobalScopeGuard functionScope(global_scope);
        global_scope = false;
        auto* dstArg = compiler->FindLiveNamedVariable(structName + "__");
        llvm::Value* dst = dstArg != nullptr
            ? (dstArg->Storage != nullptr
                ? compiler->CreateLoad(dstArg->BaseType, dstArg->Storage) : dstArg->Primary)
            : nullptr;
        auto* structType = compiler->GetDataStructureType(structName);
        if (dst == nullptr || structType == nullptr)
            compiler->LogErrorMessage("C++ struct destructor thunk has no destination storage");
        else
        {
            compiler->RegisterThisPointer(thisParam, dst, structType);
            if (auto* userDtor = compiler->GetFunction("~" + structName))
                compiler->builder->CreateCall(userDtor->getFunctionType(), userDtor, { dst });
            if (cflat_llvm::GetTerminatorOrNull(compiler->builder->GetInsertBlock()) == nullptr)
                compiler->EmitCflatOwnedFieldsDestruction(*compiler->builder, structName, dst);
        }
        compiler->CreateReturnCall(nullptr);
        compiler->CreateBlockBreak(nullptr, true);
        compiler->ClearCurrentSubprogram();
}

void MainListener::EmitCppStructMoveThunk(antlr4::ParserRuleContext* ctx,
                                          const std::string& structName)
{
        auto* compiler = Compiler(ctx);
        LLVMBackend::DeclTypeAndValue dstParam;
        dstParam.TypeName = structName;
        dstParam.VariableName = "dst";
        dstParam.Pointer = true;
        LLVMBackend::DeclTypeAndValue srcParam = dstParam;
        srcParam.VariableName = "src";
        LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
        const std::string thunkName = "__cflat_move_" + CppStructThunkStem(structName);
        auto fn = compiler->CreateFunctionDefinition(thunkName, voidReturn,
                                                      { dstParam, srcParam }, true, false,
                                                      ctx->getStart()->getLine());
        if (fn->isMaterializable()
            || (!fn->empty() && cflat_llvm::GetTerminatorOrNull(&fn->getEntryBlock()) != nullptr))
            return;
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        compiler->InitializeBlock(&fn->front(), false);
        LLVMBackend::AliasScopeGuard functionAliasScope(compiler);
        auto getPointer = [&](const char* name) -> llvm::Value* {
            auto* arg = compiler->FindLiveNamedVariable(name);
            if (arg == nullptr) return nullptr;
            return arg->Storage != nullptr
                ? compiler->CreateLoad(arg->BaseType, arg->Storage) : arg->Primary;
        };
        auto* dst = getPointer("dst");
        auto* src = getPointer("src");
        auto* structType = compiler->GetDataStructureType(structName);
        if (dst == nullptr || src == nullptr || structType == nullptr)
        {
            compiler->LogErrorMessage("C++ struct move thunk has no source or destination storage");
        }
        else
        {
            uint64_t fieldStart = 0;
            uint64_t fieldBytes = 0;
            const bool memberwise = compiler->NeedsCxxLoweringType(structName);
            llvm::Function* recordMove = nullptr;
            if (compiler->GetGeneratedCxxFieldBlock(structName, fieldStart, fieldBytes)
                && compiler->CppStructFieldsNeedClangMove(structName))
                recordMove = compiler->RequestCppStructRecordMove(structName);
            if (recordMove != nullptr)
            {
                // Clang's implicit move of the same fields (RULED 2026-11-18), source left as
                // clang leaves it.
                auto* i8 = compiler->builder->getInt8Ty();
                auto* offset = compiler->builder->getInt64(fieldStart);
                compiler->builder->CreateCall(recordMove->getFunctionType(), recordMove,
                    { compiler->builder->CreateInBoundsGEP(i8, dst, offset, "cflat_move_dst"),
                      compiler->builder->CreateInBoundsGEP(i8, src, offset, "cflat_move_src") });
            }
            else if (memberwise
                && compiler->GetGeneratedCxxFieldBlock(structName, fieldStart, fieldBytes))
            {
                // A C++ field that is not trivially relocatable is move-constructed, never
                // bit-copied (plan cflat-struct-nontrivial-cxx-fields, rule A).
                compiler->EmitLoweredMemberwiseMove(structName, structType, dst, src,
                                                    "in the generated move constructor",
                                                    fieldStart, fieldStart + fieldBytes);
            }
            else if (compiler->GetGeneratedCxxFieldBlock(structName, fieldStart, fieldBytes))
            {
                auto* dstBytes = compiler->builder->CreateBitCast(
                    dst, llvm::PointerType::get(compiler->builder->getInt8Ty(), 0));
                auto* srcBytes = compiler->builder->CreateBitCast(
                    src, llvm::PointerType::get(compiler->builder->getInt8Ty(), 0));
                auto* dstBlock = compiler->builder->CreateInBoundsGEP(
                    compiler->builder->getInt8Ty(), dstBytes,
                    compiler->builder->getInt64(fieldStart), "cflat_move_dst");
                auto* srcBlock = compiler->builder->CreateInBoundsGEP(
                    compiler->builder->getInt8Ty(), srcBytes,
                    compiler->builder->getInt64(fieldStart), "cflat_move_src");
                auto size = llvm::ConstantInt::get(compiler->builder->getInt64Ty(), fieldBytes);
                compiler->builder->CreateMemCpy(dstBlock, llvm::Align(1), srcBlock,
                                                 llvm::Align(1), size);
                compiler->builder->CreateMemSet(srcBlock, compiler->builder->getInt8(0),
                                                size, llvm::Align(1));
            }
        }
        compiler->CreateReturnCall(nullptr);
        compiler->CreateBlockBreak(nullptr, true);
        compiler->ClearCurrentSubprogram();
}

bool MainListener::CollectCtorFieldInits(CFlatParser::FunctionDefinitionContext* func,
        const std::string& structName, CtorFieldInits& out)
{
    auto* compiler = Compiler(func);
    const auto data = compiler->GetDataStructure(structName);
    const std::string ctorName = getFunctionName(func);
    auto spellStruct = [&]() {
        return SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = structName });
    };
    for (auto* entry : func->constructorInitializerList()->constructorInitializer())
    {
        const std::string name = CtorInitializerFieldName(entry);
        const std::string lastName = entry->baseSpecifier()->Identifier().back()->getText();
        const auto field = std::find_if(data.StructFields.begin(), data.StructFields.end(),
            [&](const auto& value) { return !name.empty() && value.VariableName == name; });
        const bool isField = field != data.StructFields.end();
        const bool isBitfield = std::any_of(data.Bitfields.begin(), data.Bitfields.end(),
            [&](const auto& value) { return value.Name == name; });
        std::vector<unsigned> path;
        const bool isAnonymousMember = !isField && !isBitfield && !name.empty()
            && FindTransparentAnonFieldPath(structName, name, path) && !path.empty();
        if (!isField && !isBitfield && !isAnonymousMember && lastName == ctorName)
        {
            LogErrorContext(entry, "delegating constructors are not supported");
            return false;
        }
        if (!isField && !isBitfield && !isAnonymousMember)
        {
            LogErrorContext(entry, std::format(
                "'{}' has no field named '{}'; a base initializer is only valid in a [cpp] struct",
                spellStruct(), entry->baseSpecifier()->getText()));
            return false;
        }
        if (data.IsUnion)
        {
            LogErrorContext(entry, "a constructor initializer list is not supported on a union constructor");
            return false;
        }
        if (isAnonymousMember)
        {
            LogErrorContext(entry, std::format(
                "a constructor initializer list cannot initialize the anonymous member field '{}' yet",
                name));
            return false;
        }
        if (!out.emplace(name, entry).second)
        {
            LogErrorContext(entry, std::format("Duplicate field initializer for '{}'", name));
            return false;
        }
        const auto args = entry->argumentExpressionList()->argumentNamedExpression();
        bool cxxClass = false;
        if (isField)
        {
            if (field->IsAlias)
            {
                LogErrorContext(entry, std::format(
                    "a constructor initializer list cannot initialize the alias field '{}' yet", name));
                return false;
            }
            const bool fixedArray = !field->Pointer && !field->ElemPointer && !field->IsArrayView
                && !field->IsSimd && (field->ConstArraySize > 0
                    || !field->Rare.get().ConstInnerDimensions.empty());
            if (fixedArray && !args.empty())
            {
                LogErrorContext(entry, std::format(
                    "a constructor initializer list cannot initialize the fixed array field '{}' "
                    "from a value; only '{}()' is supported", name, name));
                return false;
            }
            cxxClass = !field->Pointer && !field->ElemPointer && !field->IsArrayView
                && !fixedArray && compiler->IsCxxRecord(field->TypeName);
        }
        if (cxxClass) continue;
        // Several arguments build a native struct field through its constructor.
        const bool nativeAggregate = isField && !field->Pointer && !field->ElemPointer
            && !field->IsArrayView && !field->IsFunctionPointer
            && compiler->GetDataStructureType(field->TypeName) != nullptr;
        if (args.size() > 1 && !nativeAggregate)
        {
            LogErrorContext(entry, std::format(
                "field '{}' takes exactly one initializer argument", name));
            return false;
        }
        if (std::any_of(args.begin(), args.end(), [](auto* arg) {
                return arg->Identifier() != nullptr || arg->assignmentExpression() == nullptr; }))
        {
            LogErrorContext(entry, std::format(
                "a named or braced initializer argument for field '{}' is not supported yet", name));
            return false;
        }
    }
    return true;
}

bool MainListener::IsNativeStructValueField(const LLVMBackend::TypeAndValue& field)
{
    if (field.Pointer || field.ElemPointer || field.IsAlias || field.IsArrayView
        || field.IsFunctionPointer || field.IsInterface || field.ConstArraySize != 0)
        return false;
    auto* compiler = Compiler();
    const std::string typeName = compiler->ResolveTypeAlias(field.TypeName);
    const std::string base(MangledBase(typeName));
    if (base == "string" || base == "list" || compiler->IsCoreUniqueType(typeName)
        || compiler->IsCxxRecord(typeName))
        return false;
    return compiler->GetDataStructureType(typeName) != nullptr;
}

bool MainListener::CtorListFieldHasParameterizedCtor(const LLVMBackend::TypeAndValue& field)
{
    return IsNativeStructValueField(field)
        && !Compiler()->CFlatStructHasOnlyNoArgCtor(Compiler()->ResolveTypeAlias(field.TypeName));
}

bool MainListener::StructStartsWithPointer(const std::string& typeName, bool orInterface)
{
    auto* compiler = Compiler();
    const auto found = compiler->dataStructures.find(compiler->ResolveTypeAlias(typeName));
    if (found == compiler->dataStructures.end()) return false;
    for (const auto& member : found->second.StructFields)
    {
        // The first element of a fixed array (`const char*[4] names`) takes the pointer.
        auto* type = compiler->GetType(member);
        while (type != nullptr && type->isArrayTy()) type = type->getArrayElementType();
        if (type != nullptr && type->isPointerTy()) return true;
        if (!member.Pointer && type != nullptr && type->isStructTy())
        {
            if (compiler->IsInterfaceType(compiler->ResolveTypeAlias(member.TypeName)))
            {
                if (orInterface) return true;
            }
            else if (StructStartsWithPointer(member.TypeName, orInterface)) return true;
        }
        if (!found->second.IsUnion) break;
    }
    return false;
}

bool MainListener::NativeCtorTakesPointer(const std::string& typeName,
    const LLVMBackend::TypeAndValue& source)
{
    auto* compiler = Compiler();
    const auto ctors = compiler->functionTable.find(compiler->ResolveTypeAlias(typeName));
    return ctors != compiler->functionTable.end()
        && std::any_of(ctors->second.begin(), ctors->second.end(), [&](const auto& ctor) {
            return !ctor.IsMethod && ctor.Parameters.size() == 1 && ctor.Parameters.front().Pointer
                && compiler->ResolveTypeAlias(ctor.Parameters.front().TypeName)
                    == compiler->ResolveTypeAlias(source.TypeName);
        });
}

bool MainListener::NativeStructFieldRefusesPointer(const LLVMBackend::TypeAndValue& field,
    const LLVMBackend::TypeAndValue& source)
{
    if (!source.Pointer || source.IsAlias || !IsNativeStructValueField(field)) return false;
    return CtorListFieldHasParameterizedCtor(field) || !StructStartsWithPointer(field.TypeName);
}

// A pointer is no value of a native struct field (`B b = p` is refused): its bits would be stored and B's
// constructor skipped. The message is the declaration's for a class with a constructor.
void MainListener::RefuseNativeStructFieldSource(const LLVMBackend::TypeAndValue& field,
    const std::string& fieldName, const LLVMBackend::TypeAndValue& source, antlr4::ParserRuleContext* site)
{
    auto* compiler = Compiler(site);
    if (CtorListFieldHasParameterizedCtor(field))
        LogErrorContext(site, std::format(
            "cannot initialize value of type '{}' with a pointer of type '{}'; "
            "no implicit conversion applies here - construct it as '{}(...)'",
            SpellType(*compiler, field), SpellType(*compiler, source), SpellType(*compiler, field)));
    else
        LogErrorContext(site, std::format(
            "cannot initialize field '{}' of type '{}' from a value of type '{}' - a pointer is not a number; "
            "set the fields of '{}' by name",
            fieldName, SpellType(*compiler, field), SpellType(*compiler, source), SpellType(*compiler, field)));
}

bool MainListener::CtorListArgumentIsFieldClass(CFlatParser::AssignmentExpressionContext* expr,
    const LLVMBackend::DeclTypeAndValue& field)
{
    auto* compiler = Compiler();
    bool same = false;
    [[maybe_unused]] auto queried = EvaluateOperandTypeOnly([&]() {
        auto nv = ParseAssignmentExpressionNamed(expr);
        const auto& type = nv.TypeAndValue;
        same = !type.Pointer && !type.IsArrayView && type.ConstArraySize == 0
            && compiler->ResolveTypeAlias(type.TypeName) == compiler->ResolveTypeAlias(field.TypeName);
        return nv;
    });
    return same;
}

// The value `T(a, b)` that the entry `field(a, b)` of a native struct field stands for; null after a
// diagnostic.
CFlatParser::ArgumentNamedExpressionContext* MainListener::CtorListConstructionArgument(
        const LLVMBackend::DeclTypeAndValue& field, const std::string& fieldName,
        CFlatParser::ConstructorInitializerContext* entry)
{
    auto* compiler = Compiler(entry);
    const std::string typeName = compiler->ResolveTypeAlias(field.TypeName);
    auto* list = entry->argumentExpressionList();
    const size_t argumentCount = list->argumentNamedExpression().size();
    const auto ctors = compiler->functionTable.find(typeName);
    const bool takesArity = ctors != compiler->functionTable.end()
        && std::any_of(ctors->second.begin(), ctors->second.end(), [&](const LLVMBackend::FunctionSymbol& ctor) {
            return !ctor.IsCxx && (ctor.Variadic || ctor.Parameters.size() >= argumentCount); });
    // A parameterized constructor is called as the declaration `T f = T(a)` calls it: a mismatch is
    // that call's own refusal, not a count check here.
    const bool hasParameterizedCtor = CtorListFieldHasParameterizedCtor(field);
    auto* argument = takesArity || hasParameterizedCtor
        ? ConstructionCallArgument(entry, list, typeName) : nullptr;
    if (argument == nullptr)
        LogErrorContext(entry, std::format(
            "field '{}' cannot be built from {} arguments: '{}' has no constructor taking {} arguments",
            fieldName, argumentCount, SpellType(*compiler,
                LLVMBackend::TypeAndValue{ .TypeName = typeName }), argumentCount));
    return argument;
}

void MainListener::EmitCtorListFieldInit(llvm::Value* structPtr, const std::string& structName,
        const std::string& fieldName, CFlatParser::ConstructorInitializerContext* entry)
{
    auto* compiler = Compiler(entry);
    compiler->SetCurrentDebugLocation(entry->getStart()->getLine());
    // By value: binding a std member or instantiating a template below can touch the struct table.
    const LLVMBackend::StructData data = compiler->GetDataStructure(structName);
    auto* list = entry->argumentExpressionList();
    const auto args = list->argumentNamedExpression();
    unsigned fieldIndex = 0;
    while (fieldIndex < data.StructFields.size()
        && data.StructFields[fieldIndex].VariableName != fieldName)
        ++fieldIndex;
    const LLVMBackend::DeclTypeAndValue* field = fieldIndex < data.StructFields.size()
        ? &data.StructFields[fieldIndex] : nullptr;
    const bool cxxClass = field != nullptr && !field->Pointer && !field->ElemPointer
        && !field->IsAlias && !field->IsArrayView && field->ConstArraySize == 0
        && compiler->IsCxxRecord(field->TypeName);
    {
        auto* sole = args.size() == 1 && args[0]->Identifier() == nullptr
            ? args[0]->assignmentExpression() : nullptr;
        auto yieldsFieldClass = [&](CFlatParser::AssignmentExpressionContext* expr) {
            if (!FieldInitializerIsSingleCall(expr) && SoleTernaryExpression(expr) == nullptr) return false;
            bool same = false;
            [[maybe_unused]] auto queried = EvaluateOperandTypeOnly([&]() {
                auto nv = ParseAssignmentExpressionNamed(expr);
                const auto& type = nv.TypeAndValue;
                same = !type.Pointer && !type.IsAlias && !type.IsArrayView && type.ConstArraySize == 0
                    && compiler->ResolveTypeAlias(type.TypeName) == compiler->ResolveTypeAlias(field->TypeName);
                return nv;
            });
            return same;
        };
        FullExpressionPostfixScope entryPostfix(this, ExpressionHasPostfixIncDec(entry));
        if (args.empty())
            EmitEmptyFieldInit(structPtr, data, structName, fieldName, entry, true, false,
                               /*copyListInit*/ false);
        // C++ direct-initialization: explicit constructors apply. A call or `?:` that yields the class
        // itself by value is built into the field, which the brace arm already does.
        else if (cxxClass && (sole == nullptr || !yieldsFieldClass(sole)))
        {
            llvm::Value* slot = compiler->CreateCxxFieldGEP(data, structPtr, fieldIndex,
                                                             fieldName + "_ctor_init");
            if (EmitCxxParenConstructorArgs(field->TypeName, slot, list, entry,
                                            entry->getStart()->getLine(), false))
                compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                            slot, field->TypeName);
        }
        else
        {
            // `f(a, b)` on a native struct field is `f(T(a, b))`; so is `f(a)` when T has a parameterized
            // constructor (the declaration `T f = T(a)`). `f(o)` of the field's own class and `f(default)` stay.
            const bool builtByCtor = field != nullptr && CtorListFieldHasParameterizedCtor(*field)
                && (args.size() != 1 || args[0]->getText() != "default")
                && (args.size() != 1 || !CtorListArgumentIsFieldClass(args[0]->assignmentExpression(), *field));
            auto* argument = args.size() == 1 && !builtByCtor ? args[0]
                : CtorListConstructionArgument(*field, fieldName, entry);
            if (argument == nullptr) return;
            // The callee is not written in the source: the diagnostics of its call name the field.
            llvm::SaveAndRestore fieldNote(compiler->constructedFieldNote_, args.size() == 1
                ? compiler->constructedFieldNote_ : std::format(" (initializing field '{}')", fieldName));
            if (args.size() != 1)
                compiler->RefuseUnavailableNestedCxxDefault(compiler->ResolveTypeAlias(field->TypeName), true);
            // The argument is the store's site: it holds the expression as a field initializer does.
            llvm::SaveAndRestore<const antlr4::tree::ParseTree*> fieldArgument(ctorFieldArgument_, argument);
            EmitExpressionFieldInit(structPtr, data, structName, fieldName,
                                    argument->assignmentExpression(), argument, true, false,
                                    [](const std::string*) {}, []() {});
        }
    }
    ProcessPlusPlus();
    compiler->FlushOwnedTemps();
    compiler->FlushIndirectNullSets();
}

void MainListener::ParseConstructorDefinition(CFlatParser::FunctionDefinitionContext* func,
                                               const std::string& structName,
                                               bool suppliesNoArgCtor,
                                               size_t cppCtorIndex,
                                               bool hasExplicitNoArgCtor) {
        auto* compiler = Compiler(func);
        LexicalLocalTypeScope lexicalLocalTypeScope(compiler);
        auto* ctorInitializers = func->constructorInitializerList();
        if (ctorInitializers != nullptr && func->compoundStatement() == nullptr)
        {
            LogErrorContext(ctorInitializers,
                "a constructor initializer list is only valid on a constructor with a body");
            return;
        }
        // '= default' is the no-argument constructor with an empty body: fields keep their defaults.
        if (func->compoundStatement() == nullptr && func->parameterTypeList() != nullptr)
        {
            LogErrorContext(func, "only a constructor with no parameters can be '= default'; "
                "give the parameters a body that assigns the fields");
            return;
        }
        if (func->compoundStatement() == nullptr && cppCtorIndex != SIZE_MAX)
        {
            LogErrorContext(func, "'= default' is not supported on a [cpp] struct constructor yet");
            return;
        }
        // A constructor initializes its object, so it can never be const (C++ rule).
        if (func->trailingConst() != nullptr)
        {
            LogErrorContext(func->trailingConst(), "a constructor cannot be declared const");
            return;
        }
        auto params = ParseParameterTypeList(func->parameterTypeList());
        CtorFieldInits ctorFieldInits;
        if (ctorInitializers != nullptr && cppCtorIndex == SIZE_MAX
            && !CollectCtorFieldInits(func, structName, ctorFieldInits))
            return;
        if (ctorInitializers != nullptr && cppCtorIndex != SIZE_MAX)
        {
            const auto data = compiler->GetDataStructure(structName);
            for (auto* entry : ctorInitializers->constructorInitializer())
            {
                const std::string name = CtorInitializerFieldName(entry);
                std::vector<unsigned> path;
                if (name.empty()
                    || (std::none_of(data.StructFields.begin(), data.StructFields.end(),
                            [&](const auto& value) { return value.VariableName == name; })
                        && std::none_of(data.Bitfields.begin(), data.Bitfields.end(),
                            [&](const auto& value) { return value.Name == name; })
                        && !(FindTransparentAnonFieldPath(structName, name, path) && !path.empty())))
                    continue;
                LogErrorContext(entry, std::format(
                    "a constructor initializer list cannot initialize the [cpp] struct field '{}' yet",
                    name));
                return;
            }
        }
        if (cppCtorIndex != SIZE_MAX)
        {
            LLVMBackend::CppStructAccessScope cppStructAccessScope(compiler, structName);
            auto fields = compiler->GetDataStructure(structName).StructFields;
            EmitCppStructConstructorThunk(func, func->compoundStatement()->blockItemList(),
                                           structName, fields, params, cppCtorIndex);
            return;
        }
        size_t line = func->getStart()->getLine();
        bool varargs = func->parameterTypeList() && func->parameterTypeList()->Ellipsis() != nullptr;

        // Parameter types first: a tuple parameter's body must exist before the signature is built.
        // ParseFunctionDefinition scans the parameter list the same way.
        const auto& ctorLocalEnumNames = FunctionLocalEnumNames(func);
        if (auto* paramTypeList = func->parameterTypeList())
            ScanAndQueueGenericTypeUses(paramTypeList, true, &ctorLocalEnumNames, false, false, true);
        // Pre-scan body for generic instantiations (same as ParseFunctionDefinition)
        if (ctorInitializers != nullptr)
            ScanAndQueueGenericTypeUses(ctorInitializers, true, &ctorLocalEnumNames, false, false, true);
        if (auto* blockItemList = func->compoundStatement() != nullptr
                ? func->compoundStatement()->blockItemList() : nullptr)
        {
            ScanAndQueueGenericTypeUses(blockItemList, true, nullptr, false, false, true);
            ProcessPendingInstantiations();
        }
        ProcessPendingInstantiations();

        LLVMBackend::DeclTypeAndValue returnType;
        returnType.TypeName = structName;
        std::vector<LLVMBackend::TypeAndValue> allParams(params.begin(), params.end());

        // Open constructor function - no this* parameter; returns the struct by value
        auto fn = compiler->CreateFunctionDefinition(structName, returnType, allParams, false, varargs, line);

        // CreateFunctionDefinition took its !fn->empty() early return, so no function scope was
        // pushed. Continuing would index one. Same guard as ParseFunctionDefinition.
        if (fn->isMaterializable()
            || (!fn->empty() && cflat_llvm::GetTerminatorOrNull(&fn->getEntryBlock()) != nullptr))
            return;

        ActiveLocalEnumFunctionScope localEnumFunctionScope(compiler, fn->getName().str());
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        compiler->InitializeBlock(&fn->front(), false);
        LLVMBackend::AliasScopeGuard functionAliasScope(compiler);
        // Fresh straight-line for this function/lambda body; restore the enclosing walk's flag on
        // exit so a nested lambda's return does not leak into the surrounding expression.
        ReturnFlagGuard functionReturnFlagGuard(&straightLineReturned_);
        straightLineReturned_ = false;

        // Get the struct's LLVM type (without pointer)
        auto* structLLVMType = llvm::cast<llvm::StructType>(compiler->GetType(returnType, nullptr, false));

        // Classified values are built in their caller-owned sret slot.
        llvm::Value* thisAlloca = nullptr;
        const bool sretCtor = compiler->currentFunctionAbiRecipe.hasLowering
            && compiler->currentFunctionAbiRecipe.retSlot.kind
                == LLVMBackend::AbiSlot::SRetReturn;
        if (!sretCtor || compiler->IsInPlaceConstructedStruct(structName))
            compiler->NoteThisClosureCopySite(structName, LLVMBackend::ThisClosureCopyKind::CtorReturn,
                                              sretCtor);
        if (sretCtor && compiler->currentFunction != nullptr)
            thisAlloca = compiler->currentFunction->getArg(
                compiler->SRetArgIndex(compiler->currentFunctionAbiRecipe));
        else
            thisAlloca = compiler->AllocaAtEntry(structLLVMType, nullptr, structName + "__");

        // As in a function: a by-value owner the body writes is copied, never the caller's value.
        CopyWrittenCopyableParams(func, allParams);

        // Field defaults run inside this constructor and use the object under construction as this.
        LLVMBackend::TypeAndValue thisTv;
        thisTv.TypeName = structName;
        thisTv.VariableName = structName + "__";
        thisTv.Pointer = true;
        compiler->RegisterThisPointer(thisTv, thisAlloca, structLLVMType);

        // An unwind out of a field initializer destroys the fields already built; one out of
        // the body destroys every member but never runs the user ~T (construction never ended).
        LLVMBackend::UnwindPartialScope partialCtor(*compiler);
        // A list entry may capture `this` in a closure, so the capture scope opens before the walk.
        std::optional<LLVMBackend::CtorThisClosureScope> ctorClosures;
        // suppliesNoArgCtor: this ctor's own cutoff-0 wrapper IS structName(), so delegating to
        // it would be self-recursive exactly as in the bare no-arg case. Seed fields in line.
        // A field this constructor does not list needs a default that builds its C++ members. The check at
        // the call covers types without lists; a type with a listed no-argument constructor skips it.
        if (!ctorFieldInits.empty() || (cppCtorIndex == SIZE_MAX && compiler->HasNoArgListConstructor(structName)))
        {
            const auto fields = compiler->GetDataStructure(structName).StructFields;
            for (const auto& field : fields)
            {
                std::string unavailableType;
                // A listed constructor reports its own omitted C++ class members.
                if (field.Pointer || field.ElemPointer || field.IsAlias || field.IsArrayView
                    || (!ctorFieldInits.empty() && compiler->IsCxxRecord(field.TypeName))
                    || ctorFieldInits.count(field.VariableName) != 0
                    || field.BraceInitializer != nullptr || field.HasEmptyBareBraceInitializer
                    || (field.Initializer != nullptr && field.Initializer->Default() == nullptr)
                    || !compiler->HasUnavailableNestedCxxDefault(field.TypeName, &unavailableType, true))
                    continue;
                const auto* info = compiler->GetCxxClassInfo(unavailableType);
                LogErrorContext(func, std::format("C++ class '{}' has no default constructor cflat can call{}",
                    compiler->DisplayCxxClassName(unavailableType),
                    info != nullptr && info->hasDeletedDefaultCtor ? " (it is deleted)" : ""));
            }
        }
        if (!ctorFieldInits.empty())
        {
            // Listed fields and defaults run once each, in declaration order, in their slots.
            ctorClosures.emplace(compiler, structName, thisAlloca);
            auto fields = compiler->GetDataStructure(structName).StructFields;
            EmitAggregateFieldInitialization(structName, structLLVMType, fields, fields.size(),
                thisAlloca, nullptr, true, true, SIZE_MAX, &ctorFieldInits);
        }
        else if (allParams.empty() || suppliesNoArgCtor)
        {
            // No-arg constructor: calling structName() would be self-recursive.
            // Zero-initialize the struct, then apply field defaults from the data structure.
            compiler->builder->CreateStore(llvm::Constant::getNullValue(structLLVMType), thisAlloca);
            auto structData = compiler->GetDataStructure(structName);
            unsigned fieldIdx = 0;
            // A C++-field array default is built element by element in place; a bit-copied temp
            // would move a self-referential member (std::list sentinel). Same rule as :200-260.
            auto seedsCxxArrayInPlace = [&](const LLVMBackend::DeclTypeAndValue& f) {
                const bool emptyAssignBrace = f.Initializer != nullptr
                    && f.Initializer->LeftBrace() != nullptr && f.Initializer->initializerList() == nullptr;
                return (f.Initializer == nullptr || f.Initializer->Default() != nullptr || emptyAssignBrace)
                    && !f.Pointer && !f.IsArrayView && f.ConstArraySize > 0
                    && !compiler->HasUnavailableNestedCxxDefault(f.TypeName)
                    && HasGlobalCxxFieldDefaultConstruction(f);
            };
            // A CFlat struct field default-constructed straight into its slot (see EmitStructDefaultInto).
            auto seedsCflatStructInPlace = [&](const LLVMBackend::DeclTypeAndValue& f) {
                return (f.Initializer == nullptr || f.Initializer->Default() != nullptr)
                    && !f.Pointer && !f.IsAlias && !f.IsArrayView && f.ConstArraySize == 0
                    && !compiler->IsCxxRecord(f.TypeName) && compiler->GetFunction(f.TypeName) != nullptr;
            };
            auto seedFixedArrayInPlace = [&](llvm::Value* ptr, const LLVMBackend::DeclTypeAndValue& f) {
                GlobalScopeGuard fieldInitScope(global_scope);
                EmitFixedArrayDefaultInit(ptr, f);
                llvm::Type* elemTy = nullptr;
                const uint64_t n = compiler->PeelFixedArrayType(compiler->GetType(f), elemTy);
                compiler->NoteUnwindArrayPrefix(ptr, elemTy, compiler->builder->getInt64(n),
                                                f.TypeName);
            };
            // A field built in its slot (by any path) must unwind exactly once: a later throwing
            // field then destroys every element already built, not just a single object.
            auto noteInPlaceFieldUnwind = [&](llvm::Value* ptr, const LLVMBackend::DeclTypeAndValue& f) {
                if (compiler->GetType(f)->isArrayTy())
                {
                    llvm::Type* elemTy = nullptr;
                    const uint64_t n = compiler->PeelFixedArrayType(compiler->GetType(f), elemTy);
                    compiler->NoteUnwindArrayPrefix(ptr, elemTy, compiler->builder->getInt64(n),
                                                    f.TypeName);
                }
                else
                    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                ptr, f.TypeName);
            };
            // Every field-default form the synthesized default constructors seed must be seeded
            // here too, or a user-written no-arg ctor silently leaves fields zeroed (see :271).
            for (const auto& field : structData.StructFields)
            {
                // A union's members all alias one storage slot, so StructFields outnumbers the
                // LLVM elements; indexing past the end would be out of range.
                if (fieldIdx >= structLLVMType->getNumElements())
                    break;
                auto* destType = structLLVMType->getTypeAtIndex(fieldIdx);
                auto* fieldPtr = compiler->builder->CreateStructGEP(
                    structLLVMType, thisAlloca, fieldIdx, field.VariableName);
                llvm::Value* fieldVal = nullptr;
                bool fieldValSrcUnsigned = false;
                bool fromBraceList = false;
                bool fieldInitializedInPlace = false;
                auto* braceList = FieldDefaultBraceList(field);
                // `{}` on a CFlat struct value-initializes it: its own default constructor, in place.
                const bool emptyStructBrace = braceList == nullptr
                    && FieldIsEmptyBraceDefault(field) && field.ConstArraySize == 0
                    && destType->isStructTy()
                    && !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
                    && !compiler->IsCxxRecord(field.TypeName)
                    && compiler->GetFunction(field.TypeName) != nullptr;
                if (emptyStructBrace)
                {
                    fieldVal = EmitStructDefaultInto(fieldPtr, field.TypeName);
                    if (fieldVal == nullptr)
                    {
                        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                    fieldPtr, field.TypeName);
                        fieldInitializedInPlace = true;
                    }
                }
                else if (braceList != nullptr || FieldHasEmptyCxxBraceInitializer(field))
                {
                    // Same brace-list field default the synthesized ctors honour; a user-written
                    // no-arg ctor must seed its fields identically before its own body runs.
                    // A C++ class member (or an array of one) is built in its own slot: a temp
                    // would be bit-copied, and a self-referential member would dangle.
                    const bool cxxValueSlot = !field.Pointer && !field.ElemPointer
                        && !field.IsAlias && !field.IsArrayView
                        && (destType->isStructTy() || destType->isArrayTy())
                        && (compiler->IsCxxRecord(field.TypeName) || FieldTakesLocalCxxRules(field)
                            || (destType->isArrayTy()
                                && compiler->IsLoweredCFlatOnlyStruct(field.TypeName)));
                    const bool armFieldSret = cxxValueSlot
                        || ((braceList != nullptr || FieldHasEmptyCxxBraceInitializer(field))
                            && destType->isStructTy() && HasNativeInPlaceField({ field }));
                    if (armFieldSret)
                    {
                        compiler->pendingCxxSretDest_ = fieldPtr;
                        compiler->pendingCxxSretTypeName_ = field.TypeName;
                        compiler->pendingCxxSretReturn_ = true;
                        compiler->pendingCxxSretForFixedArray_ = true;
                    }
                    fieldVal = ParseFieldDefaultBraceInitializer(structName, field, braceList,
                        armFieldSret ? fieldPtr : nullptr);
                    if (armFieldSret)
                    {
                        fieldInitializedInPlace = compiler->pendingCxxSretDest_ == nullptr;
                        compiler->pendingCxxSretDest_ = nullptr;
                        compiler->pendingCxxSretTypeName_.clear();
                        compiler->pendingCxxSretReturn_ = false;
                        compiler->pendingCxxSretForFixedArray_ = false;
                    }
                    if (fieldInitializedInPlace)
                    {
                        noteInPlaceFieldUnwind(fieldPtr, field);
                        fieldVal = nullptr;
                    }
                    fromBraceList = true;
                }
                else if (field.Initializer != nullptr)
                {
                    auto* assignExpr = field.Initializer->assignmentExpression();
                    if (assignExpr != nullptr)
                    {
                        // A C++ class field is built in its slot, as the synthesized ctor does: a
                        // temporary would be bit-copied, and a self-referential member would dangle.
                        const bool cxxSlot = fieldPtr != nullptr && !field.Pointer
                            && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
                            && field.ConstArraySize == 0
                            && (compiler->IsCxxRecord(field.TypeName) || FieldTakesLocalCxxRules(field));
                        const bool armFieldSret = !cxxSlot && (fieldPtr != nullptr && !field.Pointer
                            && !field.IsAlias && !field.IsArrayView && field.ConstArraySize == 0
                            && (compiler->ReturnsViaInPlaceSret(field.TypeName)
                                || HasNativeInPlaceField({ field }))
                            && FieldInitializerIsSingleCall(assignExpr));
                        if (armFieldSret)
                        {
                            compiler->pendingCxxSretDest_ = fieldPtr;
                            compiler->pendingCxxSretTypeName_ = field.TypeName;
                            compiler->pendingCxxSretReturn_ = true;
                            compiler->pendingCxxSretForFixedArray_ = true;
                        }
                        bool constructedInPlace = false;
                        fieldVal = ParseFieldDefaultInitializer(structName, field, assignExpr,
                            &fieldValSrcUnsigned, fieldPtr, &constructedInPlace);
                        fieldInitializedInPlace = constructedInPlace || (armFieldSret
                            && compiler->pendingCxxSretDest_ == nullptr);
                        if (armFieldSret)
                        {
                            compiler->pendingCxxSretDest_ = nullptr;
                            compiler->pendingCxxSretTypeName_.clear();
                            compiler->pendingCxxSretReturn_ = false;
                            compiler->pendingCxxSretForFixedArray_ = false;
                        }
                        if (fieldInitializedInPlace)
                        {
                            compiler->NoteUnwindPartial(
                                LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                fieldPtr, field.TypeName);
                            fieldVal = nullptr;
                        }
                    }
                    else if (field.Initializer->Default() != nullptr)
                    {
                        // `= default` on a struct-typed field runs that field type's own default
                        // constructor (its field initializers), exactly as the synthetic ctor does.
                        std::string ctorError;
                        compiler->TryBindCxxImplicitDefaultCtor(field.TypeName, ctorError);
                        if (!ctorError.empty())
                            LogErrorContext(field.Initializer, ctorError);
                        const bool unavailableCxxDefault = !field.Pointer
                            && compiler->IsCxxRecord(field.TypeName)
                            && compiler->FindCxxDefaultCtor(field.TypeName) == nullptr
                            && (compiler->CxxElementNeedsDefaultConstruction(field.TypeName)
                                || compiler->HasNonPublicCxxDefaultCtor(field.TypeName));
                        if (destType->isArrayTy() && seedsCxxArrayInPlace(field))
                        {
                            seedFixedArrayInPlace(fieldPtr, field);
                            fieldInitializedInPlace = true;
                        }
                        else if (destType->isStructTy() && seedsCflatStructInPlace(field))
                        {
                            fieldVal = EmitStructDefaultInto(fieldPtr, field.TypeName);
                            if (fieldVal == nullptr)
                            {
                                compiler->NoteUnwindPartial(
                                    LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                    fieldPtr, field.TypeName);
                                fieldInitializedInPlace = true;
                            }
                        }
                        else if (!unavailableCxxDefault && destType->isStructTy()
                            && !field.Pointer && compiler->IsCxxRecord(field.TypeName))
                        {
                            // A C++ member's `= default` constructs in its own slot: a temporary
                            // would be bit-copied, and a self-referential member would dangle.
                            compiler->pendingCxxSretDest_ = fieldPtr;
                            compiler->pendingCxxSretTypeName_ = field.TypeName;
                            compiler->pendingCxxSretReturn_ = true;
                            compiler->pendingCxxSretForFixedArray_ = true;
                            fieldVal = GenerateDefaultValue(field);
                            const bool builtInSlot = compiler->pendingCxxSretDest_ == nullptr;
                            compiler->pendingCxxSretDest_ = nullptr;
                            compiler->pendingCxxSretTypeName_.clear();
                            compiler->pendingCxxSretReturn_ = false;
                            compiler->pendingCxxSretForFixedArray_ = false;
                            if (builtInSlot && fieldVal == nullptr)
                            {
                                fieldInitializedInPlace = true;
                                compiler->NoteUnwindPartial(
                                    LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                    fieldPtr, field.TypeName);
                            }
                        }
                        else if (!unavailableCxxDefault)
                            fieldVal = GenerateDefaultValue(field);
                    }
                }
                if (!fieldInitializedInPlace && fieldVal == nullptr && field.IsBitfieldStorage
                    && !field.BitfieldDefaults.empty())
                {
                    GlobalScopeGuard bitfieldScope(global_scope);
                    fieldVal = EmitBitfieldStorageDefault(structName, field, destType, fieldPtr);
                }
                // No initializer at all on a struct-typed field - call its default ctor, matching
                // the synthetic default-ctor path.
                if (!fieldInitializedInPlace && fieldVal == nullptr
                    && (destType->isStructTy() || destType->isArrayTy()))
                {
                    // forceRoot: the GetFunction guard is an exact-key lookup, so a namespace walk
                    // here would call a same-named sibling type's ctor (layer 3).
                    if (destType->isArrayTy() && seedsCxxArrayInPlace(field))
                    {
                        seedFixedArrayInPlace(fieldPtr, field);
                        fieldInitializedInPlace = true;
                    }
                    else if (destType->isArrayTy()
                        && !compiler->HasUnavailableNestedCxxDefault(field.TypeName))
                        fieldVal = GenerateDefaultValue(field);
                    else if (destType->isArrayTy())
                        fieldVal = nullptr;
                    else if (compiler->IsCxxRecord(field.TypeName)
                        && (compiler->CxxElementNeedsDefaultConstruction(field.TypeName)
                            || compiler->HasNonPublicCxxDefaultCtor(field.TypeName)))
                    {
                        EmitNontrivialCxxDefaultAt(fieldPtr, field);
                        if (compiler->FindCxxDefaultCtor(field.TypeName) != nullptr)
                        {
                            compiler->NoteUnwindPartial(
                                LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                fieldPtr, field.TypeName);
                        }
                    }
                    else if (destType->isStructTy() && seedsCflatStructInPlace(field))
                    {
                        fieldVal = EmitStructDefaultInto(fieldPtr, field.TypeName);
                        if (fieldVal == nullptr)
                        {
                            compiler->NoteUnwindPartial(
                                LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                fieldPtr, field.TypeName);
                            fieldInitializedInPlace = true;
                        }
                    }
                    else if (compiler->GetFunction(field.TypeName))
                        fieldVal = compiler->CreateOverloadedFunctionCall(field.TypeName, {}, true);
                }
                if (fieldVal != nullptr)
                {
                    fieldVal = SplatFieldDefaultIntoSimd(*compiler, fieldVal, destType,
                        fieldValSrcUnsigned, field.IsUnsignedInteger() != -1);
                    if (!fromBraceList)
                        fieldVal = compiler->Upconvert(fieldVal, destType, fieldValSrcUnsigned);
                    // Same type-mismatch arms the synthetic default ctor runs (:342-369); without
                    // them the store is dropped and the field keeps the seeding zero.
                    if (fieldVal->getType() != destType)
                    {
                        if (destType->isStructTy())
                        {
                            // Initializer type doesn't match a struct-typed field (e.g. integer 0 for
                            // a struct-typed generic field) - default-construct it instead.
                            // forceRoot: the GetFunction guard is an exact-key lookup, so a namespace walk
                            // here would call a same-named sibling type's ctor (layer 3).
                            if (compiler->GetFunction(field.TypeName))
                                fieldVal = compiler->CreateOverloadedFunctionCall(field.TypeName, {}, true);
                            else
                                fieldVal = llvm::Constant::getNullValue(destType);
                        }
                        else
                        {
                            // Narrowing field initializer (e.g. u8 r = 255 has i32 literal).
                            compiler->RefuseImplicitFloatToInt(fieldVal, destType, field.IsUnsignedInteger() != -1);
                            if (ShouldWarnImplicitFieldNarrowing(fieldVal, destType, field.TypeName))
                                compiler->LogWarning(std::format(
                                    "implicit narrowing to '{}' in field '{}' - use an explicit cast",
                                    SpellType(*compiler, field), field.VariableName));
                            fieldVal = compiler->CreateCast(fieldVal, destType, false, field.IsUnsignedInteger() != -1);
                        }
                    }
                    if (fieldVal->getType() == destType)
                    {
                        compiler->builder->CreateStore(fieldVal, fieldPtr);
                        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Value,
                                                    fieldVal, field.TypeName);
                    }
                }
                fieldIdx++;
            }
        }
        else if (hasExplicitNoArgCtor)
        {
            // Built in place in thisAlloca: a whole-struct temporary stored into `this` would
            // bit-copy a self-referential C++ field (std::list sentinel) and dangle it.
            auto fields = compiler->GetDataStructure(structName).StructFields;
            EmitAggregateFieldInitialization(structName, structLLVMType, fields, SIZE_MAX,
                                             thisAlloca, nullptr, true);
        }
        else
        {
            // With no user no-arg ctor, the synthesized ctor remains the field-init path.
            auto* defaultVal = EmitStructDefaultInto(thisAlloca, structName);
            if (defaultVal)
                compiler->builder->CreateStore(defaultVal, thisAlloca);
        }

        partialCtor.Release();
        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Members, thisAlloca,
                                    structName);

        // Parse user-written constructor body; its own const fields are still being built.
        {
            LLVMBackend::ConstructingScope constructing(compiler, thisAlloca);
            if (!ctorClosures)
                ctorClosures.emplace(compiler, structName, thisAlloca);
            if (auto* blockItemList = func->compoundStatement() != nullptr
                    ? func->compoundStatement()->blockItemList() : nullptr)
                ParseBlockItemList(blockItemList);
            // T407: a closure capturing `this` that the object keeps makes its copies dangle.
            if (compiler->CtorThisClosureEscapes(ctorClosures->state))
            {
                if (compiler->dataStructures.count(structName))
                    compiler->dataStructures[structName].StoresThisClosure = true;
            }
            ctorClosures.reset();
        }

        // Classified aggregates already occupy the caller's sret slot.
        if (sretCtor)
            compiler->CreateReturnCall(nullptr);
        else
        {
            auto* resultVal = compiler->CreateLoad(structLLVMType, thisAlloca);
            compiler->CreateReturnCall(resultVal);
        }
        compiler->CreateBlockBreak(nullptr, true);
        compiler->ClearCurrentSubprogram();

        GenerateDefaultParamOverloads(structName, returnType, params, varargs, line);
    }

void MainListener::ParseDestructorDefinition(CFlatParser::DestructorDefinitionContext* ctx, const std::string& structName) {
        auto* compiler = Compiler(ctx);
        LexicalLocalTypeScope lexicalLocalTypeScope(compiler);
        // '= default' is the implicit destructor: an empty body here, the fields tear down as usual.
        if (ctx->compoundStatement() == nullptr && compiler->HasTypeAnnotation(structName, "cpp"))
        {
            LogErrorContext(ctx, "'= default' is not supported on a [cpp] struct destructor yet");
            return;
        }
        // The body is a function body: queue the generic instances it names before any block opens
        // (ParseFunctionDefinition and ParseConstructorDefinition do the same).
        if (auto* body = ctx->compoundStatement() != nullptr
                ? ctx->compoundStatement()->blockItemList() : nullptr)
        {
            const auto localEnumNames = CollectBodyLocalEnumNames(ctx->compoundStatement(), GetTokens());
            ScanAndQueueGenericTypeUses(body, true, &localEnumNames, false, false, true);
            ProcessPendingInstantiations();
        }
        if (compiler->HasTypeAnnotation(structName, "cpp"))
        {
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = structName;
            thisParam.VariableName = structName + "__";
            thisParam.Pointer = true;
            LLVMBackend::TypeAndValue returnType{ .TypeName = "void" };
            const std::string fullName = "~" + structName;
            auto fn = compiler->CreateFunctionDefinition(fullName, returnType, { thisParam },
                                                         false, false,
                                                         static_cast<int>(ctx->getStart()->getLine()));
            ActiveLocalEnumFunctionScope localEnumFunctionScope(compiler, fn->getName().str());
            ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
            compiler->InitializeBlock(&fn->front(), false);
            LLVMBackend::AliasScopeGuard functionAliasScope(compiler);
            LLVMBackend::CppStructAccessScope cppStructAccessScope(compiler, structName);
            ReturnFlagGuard functionReturnFlagGuard(&straightLineReturned_);
            straightLineReturned_ = false;
            if (auto* body = ctx->compoundStatement()->blockItemList())
                ParseBlockItemList(body);
            compiler->CreateReturnCall(nullptr);
            compiler->CreateBlockBreak(nullptr, true);
            compiler->ClearCurrentSubprogram();
            EmitCppStructDestructorThunk(ctx, structName);
            return;
        }
        LLVMBackend::DeclTypeAndValue thisParam;
        thisParam.TypeName = structName;
        thisParam.VariableName = structName + "__";
        thisParam.Pointer = true;

        std::vector<LLVMBackend::TypeAndValue> params = { thisParam };

        LLVMBackend::TypeAndValue returnType;
        returnType.TypeName = "void";

        int line = static_cast<int>(ctx->getStart()->getLine());
        std::string fullName = "~" + structName;

        // A destructor can never be compiler-synthesized with a body, so an occupied slot here is
        // always a genuine user duplicate. Check BEFORE CreateFunctionDefinition: its own early
        // return for an already-defined body pushes no function scope, and continuing on would
        // pop a scope frame that was never pushed (the same-line underflow this guards against).
        std::string clashFile;
        size_t clashLine = 0;
        if (compiler->OverloadSlotIsDefined(fullName, returnType, params, false, &clashFile, &clashLine))
        {
            LogErrorContext(ctx, std::format(
                "redefinition of '{}' - the same overload is already defined at "
                "{}({}). Two parameter lists that differ only in a SPELLING of one type ('int' and "
                "'i32' name the same type) are one overload, not two.",
                fullName, clashFile, clashLine));
        }

        auto fn = compiler->CreateFunctionDefinition(fullName, returnType, params, false, false, line);
        compiler->RegisterDestructor(structName, fn);

        ActiveLocalEnumFunctionScope localEnumFunctionScope(compiler, fn->getName().str());
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        compiler->InitializeBlock(&fn->front(), false);
        LLVMBackend::AliasScopeGuard functionAliasScope(compiler);
        // Fresh straight-line for this function/lambda body; restore the enclosing walk's flag on
        // exit so a nested lambda's return does not leak into the surrounding expression.
        ReturnFlagGuard functionReturnFlagGuard(&straightLineReturned_);
        straightLineReturned_ = false;

        const auto receiver = compiler->GetFunctionArgument(params.front().VariableName);
        if (receiver.Storage != nullptr)
            compiler->RegisterThisPointer(params.front(), receiver.Storage, receiver.BaseType);

        auto blockItemList = ctx->compoundStatement() != nullptr
            ? ctx->compoundStatement()->blockItemList() : nullptr;
        if (blockItemList)
            ParseBlockItemList(blockItemList);

        compiler->CreateReturnCall(nullptr);
        compiler->CreateBlockBreak(nullptr, true);
        compiler->ClearCurrentSubprogram();
    }

void MainListener::ParseProgramDestructorDefinition(CFlatParser::DestructorDefinitionContext* ctx, const std::string& name) {
        auto* compiler = Compiler(ctx);
        LexicalLocalTypeScope lexicalLocalTypeScope(compiler);
        if (ctx->compoundStatement() == nullptr)
        {
            LogErrorContext(ctx, "a program destructor cannot be '= default'; write its teardown body");
            return;
        }
        // Same body scan as ParseDestructorDefinition: a `program` teardown body is a function body too.
        if (auto* body = ctx->compoundStatement()->blockItemList())
        {
            const auto localEnumNames = CollectBodyLocalEnumNames(ctx->compoundStatement(), GetTokens());
            ScanAndQueueGenericTypeUses(body, true, &localEnumNames, false, false, true);
            ProcessPendingInstantiations();
        }
        LLVMBackend::DeclTypeAndValue thisParam;
        thisParam.TypeName = name;
        thisParam.VariableName = name + "__";
        thisParam.Pointer = true;

        std::vector<LLVMBackend::TypeAndValue> params = { thisParam };

        LLVMBackend::TypeAndValue returnType;
        returnType.TypeName = "void";

        int line = static_cast<int>(ctx->getStart()->getLine());
        std::string fullName = "~" + name;

        // Same guard as the struct/class destructor path: a destructor body can never be
        // compiler-synthesized, so an occupied slot here is always a genuine user duplicate.
        std::string clashFile;
        size_t clashLine = 0;
        if (compiler->OverloadSlotIsDefined(fullName, returnType, params, false, &clashFile, &clashLine))
        {
            LogErrorContext(ctx, std::format(
                "redefinition of '{}' - the same overload is already defined at "
                "{}({}). Two parameter lists that differ only in a SPELLING of one type ('int' and "
                "'i32' name the same type) are one overload, not two.",
                fullName, clashFile, clashLine));
        }

        auto fn = compiler->CreateFunctionDefinition(fullName, returnType, params, false, false, line);
        compiler->RegisterDestructor(name, fn);

        ActiveLocalEnumFunctionScope localEnumFunctionScope(compiler, fn->getName().str());
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        compiler->InitializeBlock(&fn->front(), false);
        LLVMBackend::AliasScopeGuard functionAliasScope(compiler);
        // Fresh straight-line for this function/lambda body; restore the enclosing walk's flag on
        // exit so a nested lambda's return does not leak into the surrounding expression.
        ReturnFlagGuard functionReturnFlagGuard(&straightLineReturned_);
        straightLineReturned_ = false;

        auto blockItemList = ctx->compoundStatement()->blockItemList();
        if (blockItemList)
            ParseBlockItemList(blockItemList);

        // The builtin field teardown is appended at the end of the user body. If the body
        // fell through to an already-terminated block (an explicit `return;` at the tail),
        // the teardown would be both unreachable and emitted past a terminator, so reject it
        // with a clear message instead of producing invalid IR / silently skipping cleanup.
        if (cflat_llvm::GetTerminatorOrNull(compiler->builder->GetInsertBlock()) != nullptr)
        {
            LogErrorContext(ctx, std::format(
                "program '{}': ~{}() must not end with an explicit 'return;'. The builtin "
                "field cleanup (allocator, stop_source, inbox) is appended at the end of the "
                "destructor, so the body must fall off the end.", name, name));
        }
        else
        {
            // Builtin program field teardown runs at the end, after the user body falls through.
            EmitProgramSyntheticTeardown(name, fn->getArg(0));
        }

        compiler->CreateReturnCall(nullptr);
        compiler->CreateBlockBreak(nullptr, true);
        compiler->ClearCurrentSubprogram();
    }

void MainListener::LogErrorContext(antlr4::tree::TerminalNode* ctx, std::string errorMessage) {
        auto symbol = ctx->getSymbol();
        compilerLLVM->currentLine = static_cast<int>(symbol->getLine());
        compilerLLVM->currentColumn = static_cast<int>(symbol->getCharPositionInLine());
        compilerLLVM->LogError(std::move(errorMessage));
    }

void MainListener::LogErrorContext(antlr4::ParserRuleContext* ctx, std::string errorMessage) {
        compilerLLVM->currentLine = static_cast<int>(ctx->getStart()->getLine());
        compilerLLVM->currentColumn = static_cast<int>(ctx->getStart()->getCharPositionInLine());
        compilerLLVM->LogError(std::move(errorMessage));
    }

void MainListener::LogCopyInitRefusalContext(LLVMBackend* compiler, antlr4::ParserRuleContext* ctx,
                                             const std::string& why) {
        const auto& origin = compiler->gts.activeInstantiationOrigin;
        if (origin.valid && (compiler->gts.genericStructTemplates.count(origin.templateName) != 0
                             || compiler->gts.genericClassTemplates.count(origin.templateName) != 0))
        {
            LLVMBackend::ReportingFileScope atOrigin(compiler, origin.file, origin.line, origin.column);
            compiler->LogError(why);
            return;
        }
        LogErrorContext(ctx, why);
    }

void MainListener::LogErrorContext(LLVMBackend* compiler, antlr4::ParserRuleContext* ctx,
                                   std::string errorMessage, const std::string& fileName) {
        struct RestoreLocation
        {
            LLVMBackend* Compiler;
            std::string File;
            size_t Line;
            size_t Column;
            ~RestoreLocation()
            {
                Compiler->sourceFileName = std::move(File);
                Compiler->currentLine = Line;
                Compiler->currentColumn = Column;
            }
        } restore{ compiler, compiler->sourceFileName, compiler->currentLine,
                   compiler->currentColumn };
        if (!fileName.empty()) compiler->sourceFileName = fileName;
        compiler->SetSourceLocation(ctx->getStart()->getLine(),
                                     ctx->getStart()->getCharPositionInLine());
        compiler->LogError(std::move(errorMessage));
    }
