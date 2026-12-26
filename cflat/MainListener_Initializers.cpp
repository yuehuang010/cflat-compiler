#include "MainListener.h"
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicInst.h>
#include "MainListener_ExpressionsShared.h"

// The C spelling of an unsigned field for the brace narrowing check: CFlat's `u32` / `u64` names do not map.
static std::string CxxNarrowingFieldSpelling(const LLVMBackend::TypeAndValue& fieldType)
{
    if (fieldType.Pointer || fieldType.IsUnsignedInteger() == -1) return fieldType.TypeName;
    switch (fieldType.IsUnsignedInteger())
    {
    case 8: return "unsigned char";
    case 16: return "unsigned short";
    case 32: return "unsigned int";
    case 64: return "unsigned long long";
    default: return fieldType.TypeName;
    }
}

// Destroys the elements of a constructed fixed-array field before a brace value overwrites them, as
// the scalar field path does. A closure element's brace copy is shallow: destroying the replaced
// element would free an env the new value may share, so closures keep the plain overwrite.
void MainListener::DestroyReplacedFixedArrayElements(LLVMBackend* compiler, llvm::Value* destination,
                                                     const LLVMBackend::TypeAndValue& field)
{
    if (field.Pointer || field.ElemPointer || field.IsAlias || field.IsArrayView
        || field.TypeName == "__closure_fat_ptr" || !compiler->HasNonTrivialDestructor(field.TypeName))
        return;
    auto* dtor = compiler->GetOrCreateFullDestructor(field.TypeName);
    if (dtor == nullptr) return;
    llvm::Type* elementType = nullptr;
    const uint64_t count = compiler->PeelFixedArrayType(compiler->GetType(field), elementType);
    compiler->EmitFixedArrayElementWalk(*compiler->builder, destination, elementType, count,
        [&](llvm::Value* element)
        {
            compiler->EmitReplacementDestructor(dtor, element, field.TypeName);
        });
}

bool MainListener::EmitBitfieldScalarInit(
    const LLVMBackend::StructData& data,
    llvm::Value* object,
    const LLVMBackend::BitfieldInfo& bitfield,
    const LLVMBackend::NamedVariable& source,
    llvm::Value* value,
    antlr4::ParserRuleContext* errCtx)
{
    auto* compiler = Compiler(errCtx);
    const auto& storageField = data.StructFields[bitfield.StorageFieldIndex];
    auto* storageType = compiler->GetType(storageField);
    auto* wordType = compiler->GetBitfieldWordType(storageType);
    if (storageType == nullptr || wordType == nullptr || value == nullptr)
    {
        LogErrorContext(errCtx, "cannot determine bitfield storage type");
        return false;
    }

    auto* storage = data.IsUnion ? object : compiler->builder->CreateStructGEP(
        data.StructType, object, bitfield.StorageFieldIndex, bitfield.Name + "_bf");
    auto* declaredType = compiler->GetType(
        LLVMBackend::TypeAndValue{ .TypeName = bitfield.TypeName });
    llvm::Value* valueAsStorage = nullptr;
    if (declaredType != nullptr && declaredType->isIntegerTy(1))
        valueAsStorage = compiler->builder->CreateZExt(
            compiler->CoerceToBoolCondition(value), wordType);
    else
    {
        if (declaredType != nullptr && declaredType->isIntegerTy())
        {
            LLVMBackend::NativeBraceScope braceScope(*compiler);
            compiler->RefuseNarrowingBraceConstant(source.Primary,
                source.TypeAndValue.IsUnsignedInteger() != -1, declaredType,
                bitfield.IsUnsigned);
        }
        compiler->RefuseImplicitFloatToInt(value, wordType, bitfield.IsUnsigned);
        valueAsStorage = compiler->CreateCast(
            value, wordType, !bitfield.IsUnsigned, bitfield.IsUnsigned);
    }

    const unsigned width = bitfield.BitWidth;
    const unsigned offset = bitfield.BitOffset;
    const uint64_t valueMask = width == 64
        ? ~uint64_t(0) : ((uint64_t(1) << width) - 1);
    const uint64_t windowMask = valueMask << offset;
    auto* valueMasked = compiler->builder->CreateAnd(
        valueAsStorage, cflat_llvm::GetIntTruncated(wordType, valueMask));
    auto* valueShifted = compiler->builder->CreateShl(
        valueMasked, cflat_llvm::GetIntTruncated(wordType, offset));
    auto* word = compiler->LoadBitfieldWord(storage, storageType);
    auto* cleared = compiler->builder->CreateAnd(
        word, cflat_llvm::GetIntTruncated(wordType, ~windowMask));
    compiler->StoreBitfieldWord(storage, storageType,
        compiler->builder->CreateOr(cleared, valueShifted));
    return true;
}

std::string MainListener::UniqueHiddenGlobalName(LLVMBackend* compiler, const std::string& kind)
{
        const std::string prefix = std::string(1, char(1)) + "cflat.array_view." + kind + ".";
        for (uint64_t index = 0;; ++index)
        {
            std::string candidate = prefix + std::to_string(index);
            if (compiler->module->getNamedValue(candidate) == nullptr)
                return candidate;
        }
}

std::string MainListener::ParseTupleTypeSpecifier(
    CFlatParser::TupleTypeSpecifierContext* tupleSpec) {
        auto* compiler = Compiler(tupleSpec);
        auto elementContext = TupleTypeElementContext(tupleSpec);
        std::vector<std::string> typeArgs;
        if (tupleSpec->tupleTypePackEntry() != nullptr)
        {
            auto* packEntry = tupleSpec->tupleTypePackEntry();
            PrimitiveTypeError packError;
            std::string packName = CanonicalTypeSpecifierText(
                packEntry->typeSpecifier(), packEntry->multiWordTypeSuffix(), false, &packError);
            if (HasPrimitiveTypeError(packError))
                LogErrorContext(packEntry, LocalizePrimitiveTypeError(compiler, packError));
            auto packIt = activePackSubstitutions.find(packName);
            if (packIt != activePackSubstitutions.end()) typeArgs = packIt->second;
            else typeArgs.push_back(compiler->ResolveTypeArgBaseName(packName));
        }
        else
        {
            for (auto* entry : tupleSpec->tupleTypeEntry())
            {
                PrimitiveTypeError argError;
                std::string argName = ResolveTupleTypeElementArgName(
                    elementContext, entry, &argError);
                if (HasPrimitiveTypeError(argError))
                    LogErrorContext(entry, LocalizePrimitiveTypeError(compiler, argError));
                auto* typeSpec = entry->typeSpecifier();
                // Silent during the body pre-scan: the expect_error armed after it must catch the report.
                if (memberTypeSilentDepth_ == 0 && typeSpec != nullptr
                    && typeSpec->genericIdentifier() != nullptr
                    && typeSpec->genericIdentifier()->genericTypeParameters() == nullptr
                    && !MentionsSignatureTypeParam(argName)
                    && !TupleElementEntryNamesType(compiler, entry, argName))
                    LogErrorContext(entry, compiler->LocalizeMessage(
                        "unknown type '{}'", { TupleElementBaseName(argName) }));
                typeArgs.push_back(std::move(argName));
            }
        }
        std::string tupleName = MangledGenericName("tuple", typeArgs);
        tupleTypeArgs[tupleName] = typeArgs;
        // A silent pre-scan must not instantiate a tuple holding an unknown element, nested ones
        // included: the shell fails at the next statement. The main pass reports it at its token.
        std::function<bool(CFlatParser::TupleTypeSpecifierContext*)> holdsUnknownElement =
            [&](CFlatParser::TupleTypeSpecifierContext* owner) {
                if (owner->tupleTypePackEntry() != nullptr) return false;
                auto ownerContext = TupleTypeElementContext(owner);
                for (auto* entry : owner->tupleTypeEntry())
                {
                    auto* typeSpec = entry->typeSpecifier();
                    if (typeSpec != nullptr && typeSpec->tupleTypeSpecifier() != nullptr)
                    {
                        if (holdsUnknownElement(typeSpec->tupleTypeSpecifier())) return true;
                        continue;
                    }
                    PrimitiveTypeError argError;
                    const std::string argName = ResolveTupleTypeElementArgName(ownerContext, entry, &argError);
                    if (typeSpec != nullptr && typeSpec->genericIdentifier() != nullptr
                        && typeSpec->genericIdentifier()->genericTypeParameters() == nullptr
                        && !MentionsSignatureTypeParam(argName)
                        && !TupleElementEntryNamesType(compiler, entry, argName))
                        return true;
                }
                return false;
            };
        if (memberTypeSilentDepth_ == 0 || !holdsUnknownElement(tupleSpec))
            EnsureTupleInstantiated(tupleName);
        return tupleName;
    }

TupleTypeElementResolveContext MainListener::TupleTypeElementContext(
    antlr4::ParserRuleContext* site)
{
        auto* compiler = Compiler(site);
        const std::string namespaceName = compiler->GetCurrentNamespace();
        std::unordered_set<std::string> localTypes;
        for (antlr4::tree::ParseTree* parent = site; parent != nullptr; parent = parent->parent)
            if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(parent))
            {
                localTypes = FunctionLocalEnumNames(function);
                break;
            }
        return TupleTypeElementResolveContext{
            .Compiler = compiler,
            .Substitutions = &activeTypeSubstitutions,
            .Namespace = namespaceName,
            .LocalTypes = std::move(localTypes),
            .ResolveType = [this, namespaceName](auto* typeSpec, auto* suffix) {
                return ResolveTupleTypeElementSpecifier(
                    typeSpec, suffix, &activeTypeSubstitutions, namespaceName);
            },
            .ReportError = [this](antlr4::ParserRuleContext* errorSite, std::string message) {
                LogErrorContext(errorSite, std::move(message));
            },
            .ResolveUniqueType = [this](const std::string& pointee, bool isPointer,
                                        antlr4::ParserRuleContext* useSite) {
                auto* compiler = Compiler(useSite);
                std::string cxxError;
                std::string cxxUnique = isPointer
                    ? compiler->CxxUniquePtrForUniqueKeyword(pointee, cxxError) : std::string();
                if (!cxxError.empty()) LogErrorContext(useSite, std::move(cxxError));
                if (!cxxUnique.empty()) return cxxUnique;
                const std::string uniqueType = MangledGenericName("unique", { pointee }, useSite);
                QueueGenericInstantiation("unique", { pointee }, uniqueType, useSite);
                return uniqueType;
            }
        };
}

std::string MainListener::ResolveTupleTypeElementSpecifier(
    CFlatParser::TypeSpecifierContext* typeSpec,
    CFlatParser::MultiWordTypeSuffixContext* suffix,
    const std::unordered_map<std::string, std::string>* substitutions,
    const std::string& namespaceName)
{
        if (typeSpec == nullptr) return {};
        auto* compiler = Compiler(typeSpec);
        LLVMBackend::NamespaceScope scope(compiler, namespaceName);
        if (typeSpec->tupleTypeSpecifier() != nullptr)
            return ParseTupleTypeSpecifier(typeSpec->tupleTypeSpecifier());
        if (typeSpec->functionPointerSpecifier() != nullptr)
            return EncodeClosureCodegen(typeSpec->functionPointerSpecifier());
        std::string genericBase;
        if (auto* generic = GenericSpecOf(typeSpec, genericBase))
        {
            std::vector<std::string> args;
            for (auto* entry : generic->typeParameterList()->typeParameterEntry())
                args.push_back(ResolveTypeArgEntry(entry));
            ResolveEnumTypeArguments(args);
            const std::string spelledBase = genericBase;
            const std::string enclosingScope = !structScopeStack.empty() ? structScopeStack.back()
                : EnclosingAggregateScopeFromContext(compiler, generic);
            genericBase = ResolveGenericTemplateSpellingAtScope(
                compiler, spelledBase, args, enclosingScope, generic, spelledBase, true);
            compiler->CompleteCxxTemplateTypeArgs(genericBase, args);
            std::string resolved = MangledGenericName(genericBase, args);
            if (!compiler->AnyGenericTypeTemplateNamed(genericBase))
            {
                std::string cxxError;
                if (!compiler->TryRequestCxxType(genericBase, args, resolved, cxxError)
                    && !cxxError.empty())
                    LogCxxErrorContext(typeSpec, cxxError);
                resolved = compiler->ResolveTypeAlias(resolved);
            }
            if (!compiler->AnyGenericTypeTemplateNamed(genericBase)
                || !QueueAndProcessLocalEnumInstantiation(
                    generic, genericBase, args, resolved, typeSpec))
                QueueGenericInstantiation(genericBase, args, resolved, typeSpec);
            return resolved;
        }
        if (typeSpec->typeName() != nullptr)
        {
            ConstTypeSyntax shape;
            if (ResolveConstTypeSyntax(compiler, typeSpec->typeName(), shape, substitutions,
                    [this](auto* entry) { return ResolveTypeArgEntry(entry); },
                    [this](auto* member) { return ResolveMemberTypeSpecifier(member); },
                    [this](auto* tuple) { return ParseTupleTypeSpecifier(tuple); },
                    &MainListener::ReportCxxTypeUseError, this))
                return compiler->ResolveTypeAlias(shape.TypeName)
                    + std::string(shape.PointerDepth, '*');
        }
        return compiler->ResolveTypeAlias(ParseTypeSpecifierName(typeSpec, suffix));
    }

std::string MainListener::ParseGenericTypeName(
    CFlatParser::GenericTypeParametersContext* params,
    const std::string& spelledTypeBase,
    antlr4::ParserRuleContext* ctx,
    CFlatParser::TypeSpecifierContext* typeSpec,
    bool processPending) {
        if (params == nullptr || ctx == nullptr) return {};
        auto* compiler = Compiler(ctx);
        std::vector<std::string> args;
        // ResolveTypeArgEntry applies substitutions and recursively resolves nested generics.
        for (auto* entry : params->typeParameterList()->typeParameterEntry())
            args.push_back(ResolveTypeArgEntry(entry));
        ResolveEnumTypeArguments(args);
        std::string base = spelledTypeBase;
        const bool aliasedNestedGenericBase = typeSpec != nullptr
            && (base = ResolveAliasedNestedGenericBase(compiler, typeSpec, base)) != spelledTypeBase;
        if (aliasedNestedGenericBase)
        {
            NeedPendingInstance(base.substr(0, base.rfind('.')));
            LLVMBackend::BuilderStateGuard savedState(compiler);
            ProcessPendingInstantiations();
        }
        const std::string spelledBase = base;
        const std::string enclosingScope = !structScopeStack.empty() ? structScopeStack.back()
            : EnclosingAggregateScopeFromContext(compiler, params);
        base = ResolveGenericTemplateSpellingAtScope(
            compiler, spelledBase, args, enclosingScope, params, spelledBase, true);
        compiler->CompleteCxxTemplateTypeArgs(base, args);
        std::string mangledName = MangledGenericName(base, args);
        if (compiler->AnyGenericTypeTemplateNamed(base))
            QueueAndProcessLocalEnumInstantiation(params, base, args, mangledName, ctx);
        if (aliasedNestedGenericBase && compiler->AnyGenericTypeTemplateNamed(base))
        {
            QueueGenericInstantiation(base, args, mangledName, ctx);
            NeedPendingInstance(mangledName);
            LLVMBackend::BuilderStateGuard savedState(compiler);
            ProcessPendingInstantiations();
            return compiler->ResolveTypeAlias(mangledName);
        }
        if (processPending && compiler->AnyGenericTypeTemplateNamed(base))
        {
            QueueGenericInstantiation(base, args, mangledName, ctx);
            NeedPendingInstance(mangledName);
            LLVMBackend::BuilderStateGuard savedState(compiler);
            ProcessPendingInstantiations();
        }
        return mangledName;
    }

std::string MainListener::ParseTypeSpecifierName(
    CFlatParser::TypeSpecifierContext* ctx,
    CFlatParser::MultiWordTypeSuffixContext* suffix) {
        if (auto* tupleSpec = ctx->tupleTypeSpecifier())
            return ParseTupleTypeSpecifier(tupleSpec);
        std::string base;
        if (auto* genParams = GenericSpecOf(ctx, base))
            return ParseGenericTypeName(genParams, base, ctx, ctx);
        if (auto* memberType = ctx->memberTypeSpecifier())
            return ResolveMemberTypeSpecifier(memberType);
        PrimitiveTypeError canonicalError;
        std::string name = CanonicalTypeSpecifierText(ctx, suffix, false, &canonicalError);
        if (HasPrimitiveTypeError(canonicalError))
            LogErrorContext(ctx, LocalizePrimitiveTypeError(Compiler(), canonicalError));
        // Apply active type substitutions (for generic templates)
        auto it = activeTypeSubstitutions.find(name);
        // A substituted name is already resolved in the caller's scope - resolve it from the root
        // so the template's declaring namespace cannot rebind it (layer 3).
        bool wasSubstituted = it != activeTypeSubstitutions.end();
        if (it != activeTypeSubstitutions.end()) name = it->second;
        StripOwnershipQualifiers(name);  // resolve to the underlying LLVM type; storage markers only
        std::string defaultedAliasType;
        std::string defaultedAliasError;
        if (Compiler(ctx)->TryResolveDefaultedCxxGenericBaseAlias(
                name, defaultedAliasType, defaultedAliasError))
            return defaultedAliasType;
        if (!defaultedAliasError.empty()) LogCxxErrorContext(ctx, defaultedAliasError);
        std::string resolvedName = ResolveQualifiedTypeSpecifierName(
            Compiler(ctx), ctx, name, wasSubstituted);
        if (!wasSubstituted && !IsGlobalScopeQualifiedType(ctx)
            && IsUnparameterizedNamedTypeSpecifier(ctx))
        {
            const auto aggregateScopes = EnclosingAggregateScopesForType(ctx);
            const std::string contextual = ResolveContextualTypeName(Compiler(ctx),
                ctx->getText(), resolvedName, ctx, aggregateScopes,
                NamespaceNameFromContext(Compiler(ctx), ctx));
            if (!contextual.empty()) resolvedName = contextual;
        }
        if (const auto* functionAlias = Compiler(ctx)->FindFunctionTypeAlias(resolvedName))
            return EncodeClosureFromSig(Compiler(ctx), *functionAlias);
        return resolvedName;
    }

int MainListener::SubstitutedConstDepth(CFlatParser::TypeSpecifierContext* ctx,
    CFlatParser::MultiWordTypeSuffixContext* suffix) {
        if (ctx == nullptr || activeTypeSubstitutions.empty() || ctx->tupleTypeSpecifier() != nullptr
            || ctx->memberTypeSpecifier() != nullptr)
            return 0;
        std::string base;
        if (GenericSpecOf(ctx, base) != nullptr) return 0;
        std::string name = CanonicalTypeSpecifierText(ctx, suffix, false, nullptr);
        return activeTypeSubstitutions.ConstDepth(name);
    }

std::string MainListener::ResolveInitializerArgType(
        antlr4::ParserRuleContext* ctx,
        const std::string& functionName,
        int effectiveParamIdx,
        const std::string& namedParam,
        const BraceArgShape& shape) {
        auto* compiler = Compiler(ctx);
        auto it = compiler->functionTable.find(functionName);
        if (it == compiler->functionTable.end())
        {
            LogErrorContext(ctx, std::format("field initializer: unknown function '{}'",
                SpellFunctionSymbol(*compiler, functionName)));
            return "";
        }

        // The parameter of one overload that receives the brace, or null when it has none.
        auto paramFor = [&](const LLVMBackend::FunctionSymbol& sym) -> const LLVMBackend::TypeAndValue* {
            if (!namedParam.empty())
            {
                for (const auto& p : sym.Parameters)
                    if (p.VariableName == namedParam) return &p;
                return nullptr;
            }
            if (effectiveParamIdx >= 0 && effectiveParamIdx < (int)sym.Parameters.size())
                return &sym.Parameters[effectiveParamIdx];
            return nullptr;
        };
        auto addUnique = [](std::vector<std::string>& names, const std::string& name) {
            if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
        };
        // Overloads the call can reach: kind, receiver and arity as the call's own overload search
        // counts them. A parameter with a default may be omitted.
        auto reachable = [&](const LLVMBackend::FunctionSymbol& sym) {
            switch (shape.scope)
            {
            case BraceArgShape::Scope::Member:
                if (!sym.IsMethod) return false;
                if (!shape.receiverType.empty() && (sym.Parameters.empty()
                        || sym.Parameters.front().TypeName != shape.receiverType)) return false;
                break;
            case BraceArgShape::Scope::FreeFunction:
                if (sym.IsMethod) return false;
                break;
            case BraceArgShape::Scope::Any:
                break;
            }
            if (shape.arity == 0 || sym.Variadic) return true;
            if (shape.arity > sym.Parameters.size()) return false;
            for (size_t i = shape.arity; i < sym.Parameters.size(); ++i)
                if (i >= sym.DefaultArguments.size() || sym.DefaultArguments[i].kind.empty()) return false;
            return true;
        };
        auto collectStructs = [&](bool filtered) {
            std::vector<std::string> names;
            for (const auto& sym : it->second)
            {
                if (filtered && !reachable(sym)) continue;
                const LLVMBackend::TypeAndValue* param = paramFor(sym);
                if (param && !param->TypeName.empty() && compiler->IsDataStructure(param->TypeName))
                    addUnique(names, param->TypeName);
            }
            return names;
        };
        // Overloads the call cannot reach are not candidates; when none is left, scan them all as before.
        std::vector<std::string> structs = collectStructs(true);
        if (structs.empty()) structs = collectStructs(false);

        auto joinNames = [&](const std::vector<std::string>& names) {
            std::string out;
            for (size_t i = 0; i < names.size(); ++i)
            {
                if (i != 0) out += i + 1 == names.size() ? " or " : ", ";
                out += "'" + compiler->DisplayDiagnosticName(names[i]) + "'";
            }
            return out;
        };
        auto ambiguous = [&](const std::vector<std::string>& names) {
            LogErrorContext(ctx, namedParam.empty()
                ? std::format("field initializer: ambiguous struct type at argument position {}: {}",
                    effectiveParamIdx, joinNames(names))
                : std::format("field initializer: ambiguous struct type for parameter '{}': {}",
                    namedParam, joinNames(names)));
            return std::string();
        };

        if (structs.empty())
        {
            LogErrorContext(ctx, namedParam.empty()
                ? std::format("field initializer: cannot infer struct type for argument position {}", effectiveParamIdx)
                : std::format("field initializer: parameter '{}' is not a struct type", namedParam));
            return "";
        }
        if (structs.size() == 1) return structs.front();

        // Several structs: keep those that declare every named field of the brace.
        std::vector<std::string> fields;
        if (shape.braceList != nullptr)
            for (auto* entry : shape.braceList->fieldInit())
                if (entry->Identifier() != nullptr) fields.push_back(entry->Identifier()->getText());
        if (fields.empty()) return ambiguous(structs);

        auto hasField = [&](const std::string& structType, const std::string& field) {
            const auto& data = compiler->GetDataStructure(structType).StructFields;
            return std::any_of(data.begin(), data.end(),
                [&](const LLVMBackend::DeclTypeAndValue& f) { return f.VariableName == field; });
        };
        std::vector<std::string> kept;
        for (const auto& name : structs)
            if (std::all_of(fields.begin(), fields.end(),
                    [&](const std::string& field) { return hasField(name, field); }))
                kept.push_back(name);
        if (kept.size() == 1) return kept.front();
        if (kept.size() > 1) return ambiguous(kept);
        for (const auto& field : fields)
        {
            const bool inSome = std::any_of(structs.begin(), structs.end(),
                [&](const std::string& name) { return hasField(name, field); });
            if (!inSome)
            {
                LogErrorContext(ctx, std::format("field initializer: no candidate struct has field '{}'", field));
                return "";
            }
        }
        std::string list;
        for (const auto& field : fields) list += (list.empty() ? "'" : ", '") + field + "'";
        LogErrorContext(ctx, std::format("field initializer: no candidate struct has all of the fields {}", list));
        return "";
    }

bool MainListener::ParseInterfaceBraceArgument(
        CFlatParser::ArgumentNamedExpressionContext* argument,
        const LLVMBackend::TypeAndValue* param,
        const std::string& ifaceName,
        const std::string& methodName,
        size_t position,
        LLVMBackend::NamedVariable& out,
        std::vector<std::pair<llvm::Value*, std::string>>* retainedUnwindSlots) {
        auto* compiler = Compiler(argument);
        const std::string structType = param != nullptr
            ? compiler->ResolveTypeAlias(param->TypeName) : std::string();
        const bool cflatStruct = param != nullptr && !argument->Ellipsis()
            && (!param->Pointer || param->PointerDepth <= 1) && !param->ElemPointer
            && !param->IsArrayView
            && !param->IsInterface && !param->IsFunctionPointer
            && param->ConstArraySize == 0 && param->Rare.get().ConstInnerDimensions.empty()
            && !structType.empty() && compiler->IsDataStructure(structType)
            && !compiler->IsCxxRecord(structType);
        if (!cflatStruct)
        {
            LogErrorContext(argument, std::format(
                "argument {} to interface method '{}.{}' cannot be passed here: a brace list or "
                "'...' binds only a CFlat struct or struct-pointer parameter",
                position, ifaceName, methodName));
            return false;
        }
        LLVMBackend::DeclTypeAndValue paramType;
        paramType.TypeName = structType;
        auto* initList = argument->initializerList();
        llvm::Value* slot = nullptr;
        if (initList != nullptr && CanFreshBraceInitializeAggregate(structType, initList))
        {
            slot = compiler->CreateAlloca(compiler->GetType(paramType));
            if (!EmitFreshBraceInitializeAggregate(slot, structType, initList))
                return false;
        }
        else
        {
            llvm::Value* defaultVal = GenerateDefaultValue(paramType);
            if (defaultVal == nullptr) return false;
            slot = compiler->CreateAlloca(defaultVal->getType());
            compiler->CreateAssignment(defaultVal, slot);
            // An empty brace has no initializerList() child: the default-initialized value.
            if (initList != nullptr)
                EmitConstructedFieldOverrides(slot, structType, initList, true, retainedUnwindSlots);
        }
        llvm::Value* loaded = compiler->CreateLoad(slot);
        out = {};
        out.Primary = loaded;
        out.BaseType = loaded->getType();
        out.TypeAndValue.TypeName = structType;
        out.TypeAndValue.VariableName = argument->Identifier() ? argument->Identifier()->getText()
                                                               : std::string();
        out.IsCFlatBraceInitTemp = true;
        return true;
    }

llvm::Value* MainListener::CoerceInitValueToInterface(
        LLVMBackend::NamedVariable& rightNV,
        llvm::Value* val,
        const std::string& ifaceName,
        antlr4::ParserRuleContext* errCtx) {
        auto* compiler = Compiler(errCtx);
        if (val == nullptr || ifaceName.empty()) return val;

        if (val->getType() == compiler->GetFatPtrType())
        {
            std::string srcIface = compiler->ResolveFatInterfaceSrcName(val,
                rightNV.TypeAndValue.IsInterface ? rightNV.TypeAndValue.TypeName : std::string());
            return compiler->ReboxInterfaceIfNeeded(val, srcIface, ifaceName);
        }

        std::string srcName = rightNV.TypeAndValue.TypeName;
        // Proven BEFORE the implements early-out: a primitive satisfies it never, so a guard
        // placed after it can only ever see class sources (see RejectPrimitiveShapedInterfaceUpcast).
        if (RejectPrimitiveShapedInterfaceUpcast(errCtx, rightNV.TypeAndValue, ifaceName)) return val;
        if (srcName.empty() || !compiler->StructImplementsInterface(srcName, ifaceName)) return val;
        // A FIELD / array-ELEMENT destination: TransferPointerOwnershipOnStore owns the
        // bookkeeping, so this must not adopt (see BoxConcreteIntoInterface's adoptsOwnership).
        return BoxConcreteIntoInterface(errCtx, val, rightNV.TypeAndValue.Pointer, srcName,
                                        ifaceName, &rightNV, false);
    }

void MainListener::CollectJoinArmTrees(antlr4::tree::ParseTree* node,
                                       std::vector<antlr4::tree::ParseTree*>& arms) {
        auto* ctx = TreeAs<antlr4::ParserRuleContext>(node);
        if (auto* join = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
            join != nullptr && (join->Question() != nullptr || join->QuestionQuestion() != nullptr))
        {
            CollectJoinArmTrees(join->Question() != nullptr
                ? static_cast<antlr4::tree::ParseTree*>(join->expression()) : join->logicalOrExpression(), arms);
            CollectJoinArmTrees(join->conditionalExpression(), arms);
            return;
        }
        if (ctx != nullptr && ctx->children.size() == 1 && TreeAs<antlr4::ParserRuleContext>(ctx->children[0]) != nullptr)
            return CollectJoinArmTrees(ctx->children[0], arms);
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node);
            primary != nullptr && primary->expression() != nullptr && primary->children.size() == 3)
            return CollectJoinArmTrees(primary->expression(), arms);
        arms.push_back(node);
    }

bool MainListener::JoinSurrendersEveryArm(antlr4::tree::ParseTree* source, LLVMBackend* compiler) {
        std::vector<antlr4::tree::ParseTree*> arms;
        CollectJoinArmTrees(source, arms);
        if (arms.size() < 2) return false;
        auto owningInterfaceLocal = [&](antlr4::tree::ParseTree* tree) {
            std::vector<antlr4::tree::ParseTree*> leaf;
            CollectJoinArmTrees(tree, leaf);
            auto* name = leaf.size() == 1 ? RuleAs<CFlatParser::GenericIdentifierContext>(leaf.front()) : nullptr;
            if (name == nullptr || name->Identifier() == nullptr || name->children.size() != 1) return false;
            auto* local = compiler->FindLiveNamedVariable(name->Identifier()->getText());
            return local != nullptr && (local->IsOwning || local->OwnsInterfaceBox) && !local->IsBorrowed
                && local->TypeAndValue.IsInterface && !local->TypeAndValue.IsUnique;
        };
        bool surrenders = false;
        for (auto* arm : arms)
        {
            if (IsNullptrLiteralExpressionTree(arm)) continue;
            if (auto* move = TopLevelMoveExpression(arm))
            {
                // `move i` of a borrowed interface hands nothing over: a unique slot or an owning local only.
                if (move->unaryExpression() == nullptr) return false;
                auto operand = EvaluateOperandTypeOnly([&]() {
                    return ParseUnaryExpression(move->unaryExpression(), ResultUse::Value);
                });
                if (!(operand.HasValue && !operand.Type.Pointer && compiler->IsCoreUniqueType(operand.Type.TypeName))
                    && !owningInterfaceLocal(move->unaryExpression()))
                    return false;
            }
            else if (AsDirectNew(arm) == nullptr)
                return false;
            surrenders = true;
        }
        return surrenders;
    }

bool MainListener::RejectValueIntoArrayViewField(
        const LLVMBackend::NamedVariable& rightNV,
        const LLVMBackend::TypeAndValue& fieldType,
        const std::string& displayTypeName,
        const std::string& fieldName,
        antlr4::ParserRuleContext* errCtx) {
        auto* compiler = Compiler(errCtx);
        if (!fieldType.IsArrayView) return false;

        const LLVMBackend::TypeAndValue& src = rightNV.TypeAndValue;
        // ELEMENT axis, ahead of the single-object one. A fixed array, a view or a counted
        // `new T[n]` is a real element source only when its elements ARE the field's interface:
        // 'CA[2]' indexes thin objects, so binding it forges a fat view over them. Master reached
        // this same guard inside BoxConcreteIntoInterface; excluding views from the boxing arm
        // took it away, so spell it here with the identical message.
        LLVMBackend::TypeAndValue shaped = src;
        const bool rawHeapArray = compiler->FindRawArrayResult(rightNV.Primary) != nullptr;
        if (rawHeapArray && !shaped.IsArrayView && shaped.ConstArraySize == 0)
            shaped.IsArrayView = true;
        // Elements already OF the field's interface are the ACCEPTED case; only a different
        // element type is rejected. A raw `new IA[n]` result names the interface without
        // carrying IsInterface, so match on the resolved NAME rather than on the flag.
        if (fieldType.IsInterface
            && compiler->ResolveTypeAlias(shaped.TypeName) != compiler->ResolveTypeAlias(fieldType.TypeName)
            && RejectPointerShapedInterfaceUpcast(errCtx, shaped, fieldType.TypeName))
            return true;
        // Element IDENTITY, not element name: no rebox is emitted per view element, so an 'IB[]'
        // bound here would keep the source's vtables. Same predicate and text as the '=' door.
        if (fieldType.IsInterface && RejectArrayViewElementMismatch(errCtx, fieldType, rightNV))
            return true;
        // ELEMENT axis for a plain 'T[]' field: an array, a view or a counted `new T[n]` whose
        // element differs strides and loads with the wrong shape, exactly as at the '=' door.
        if (!fieldType.IsInterface && !src.IsSimd && !src.TypeName.empty()
            && (shaped.IsArrayView || src.ConstArraySize != 0))
        {
            LLVMBackend::NamedVariable elemNV = rightNV;
            elemNV.TypeAndValue = shaped;
            elemNV.TypeAndValue.IsArrayView = true;
            if (RejectArrayViewElementMismatch(errCtx, fieldType, elemNV))
                return true;
        }
        // Primitive axis for an UNNAMED source, ahead of the unnamed early-out below: the null
        // spellings still bind, a bare non-zero literal is a number the field's elements index.
        if (src.TypeName.empty() && !src.IsArrayView && src.ConstArraySize == 0 && !src.IsSimd
            && !rawHeapArray && RejectPrimitiveValueIntoArrayView(errCtx, fieldType, rightNV))
            return true;
        // A view, a fixed array and a counted `new T[n]` are real element sources; a null or
        // otherwise unnamed source names no type at all and is a null view. None is a single object.
        if (src.IsArrayView || src.ConstArraySize != 0 || src.TypeName.empty() || src.IsSimd)
            return false;
        if (rawHeapArray) return false;
        // Primitive axis of the same door, both field kinds: '{ v = 0 }' is a legal null view,
        // any other primitive value is a number the field's elements would be indexed through.
        if (RejectPrimitiveValueIntoArrayView(errCtx, fieldType, rightNV)) return true;
        // Prove it before rejecting: an INTERFACE field takes only a source that IS the interface
        // or implements it, and a plain 'T[]' field only a class/struct of its own element type -
        // a primitive source keeps its own rules ('{ p = 0 }' is a legal null view).
        if (fieldType.IsInterface)
        {
            if (!src.IsInterface
                && !compiler->StructImplementsInterface(src.TypeName, fieldType.TypeName))
                return false;
        }
        else
        {
            const std::string srcType = compiler->ResolveTypeAlias(src.TypeName);
            if (LLVMBackend::IsPrimitiveTypeName(srcType) || src.IsFunctionPointer) return false;
            // A DIFFERENT struct or interface value is one object of the wrong shape - proven
            // wrong twice over - so it takes the same message, which already names both types.
            if (srcType != compiler->ResolveTypeAlias(fieldType.TypeName)
                && !src.IsInterface && !compiler->IsDataStructure(srcType))
                return false;
        }

        compiler->LogErrorMessage(
            "cannot brace-initialize array-view field '{}.{}' ('{}') from '{}' - a view indexes "
            "whole '{}' elements, so its source must be an array view of '{}' (or a null one), "
            "not a single object",
            { displayTypeName, fieldName, SpellType(*compiler, fieldType),
              SpellType(*compiler, src), fieldType.TypeName, fieldType.TypeName });
        return true;
    }

/*
 * Plan converting-constructors.md point 2: a C++ class's own `operator=(U)` for a non-T source
 * beats building `T(u)` - a standard conversion into U outranks the user-defined one into T.
 * Candidates are the declared overloads whose U is not a class (a class U would be a second
 * user-defined conversion) and an `operator=` template instantiated for this source, offered in
 * C++'s order: a non-template taking exactly the source type, else the template instantiation
 * (an exact deduction), else the non-templates needing a conversion. Viability is decided by
 * the REAL overload call run speculatively (errors suppressed, IR into a throwaway function), so
 * the probe and the call cannot disagree; a null result never leaves a diagnostic behind.
 */
MainListener::CxxAssignReturnKind MainListener::GetCxxAssignReturnKind(
        antlr4::ParserRuleContext* ctx,
        const std::string& typeName,
        const LLVMBackend::TypeAndValue& selectedReturn) {
    if (selectedReturn.TypeName == "void") return CxxAssignReturnKind::Void;
    auto* compiler = Compiler(ctx);
    const auto resolvedType = compiler->ResolveTypeAlias(typeName);
    const auto resolvedReturn = compiler->ResolveTypeAlias(selectedReturn.TypeName);
    if (!selectedReturn.Pointer && !selectedReturn.IsAlias
        && resolvedReturn == resolvedType)
        return CxxAssignReturnKind::ByValue;
    if (selectedReturn.IsAlias && !selectedReturn.Pointer
        && !selectedReturn.ElemPointer && resolvedReturn == resolvedType)
        return CxxAssignReturnKind::Reference;
    return CxxAssignReturnKind::Unsupported;
}

llvm::Value* MainListener::CxxAssignOperatorValue(
        antlr4::ParserRuleContext* ctx,
        const LLVMBackend::NamedVariable& namedVar,
        const std::string& typeName,
        llvm::Value* direct,
        const LLVMBackend::TypeAndValue& selectedReturn,
        LLVMBackend::NamedVariable* assignmentResult,
        llvm::AllocaInst* slot) {
    if (assignmentResult == nullptr) return direct;
    auto* compiler = Compiler(ctx);
    const auto returnKind = GetCxxAssignReturnKind(ctx, typeName, selectedReturn);
    if (returnKind == CxxAssignReturnKind::Void || returnKind == CxxAssignReturnKind::Unsupported)
    {
        if (returnKind == CxxAssignReturnKind::Void)
            LogErrorContext(ctx, std::format(
                "operator= of C++ class '{}' returns void, so the assignment has no value",
                compiler->DisplayCxxClassName(typeName)));
        else
            LogErrorContext(ctx, std::format(
                "cannot use the value of C++ operator= for '{}': return type '{}' is unsupported",
                compiler->DisplayCxxClassName(typeName), selectedReturn.TypeName));
        // `direct` is a void call, a scalar or the global probe's placeholder - never load it.
        compiler->lastCxxRetTemp_ = nullptr;
        compiler->lastCxxRetValue_ = nullptr;
        return nullptr;
    }

    if (returnKind == CxxAssignReturnKind::ByValue)
    {
        llvm::Value* resultStorage = compiler->lastCxxRetTemp_;
        bool isOwnedTemp = resultStorage != nullptr;
        if (resultStorage == nullptr && direct != nullptr && direct->getType()->isPointerTy())
            resultStorage = direct;
        if (resultStorage == nullptr) resultStorage = slot;
        if (resultStorage == nullptr)
        {
            LLVMBackend::TypeAndValue classType;
            classType.TypeName = typeName;
            resultStorage = compiler->AllocaAtEntry(compiler->GetType(classType), nullptr,
                                                     "cxx.assign.result");
            isOwnedTemp = true;
        }
        if (direct != resultStorage && !direct->getType()->isPointerTy())
            compiler->builder->CreateStore(direct, resultStorage);
        if (isOwnedTemp && resultStorage != compiler->lastCxxRetTemp_
            && resultStorage != direct && resultStorage != slot)
            compiler->RegisterOwnedStructTemp(resultStorage, typeName);
        LLVMBackend::TypeAndValue classType;
        classType.TypeName = typeName;
        llvm::Value* loaded = compiler->CreateLoad(compiler->GetType(classType), resultStorage);
        *assignmentResult = {};
        assignmentResult->TypeAndValue = namedVar.TypeAndValue;
        assignmentResult->TypeAndValue.VariableName.clear();
        assignmentResult->TypeAndValue.IsMove = false;
        assignmentResult->TypeAndValue.IsAlias = false;
        assignmentResult->Primary = loaded;
        assignmentResult->BaseType = loaded->getType();
        assignmentResult->Storage = resultStorage;
        assignmentResult->IsRvalue = true;
        compiler->lastCxxRetTemp_ = (resultStorage == direct && direct->getType()->isPointerTy())
            ? nullptr : llvm::dyn_cast<llvm::AllocaInst>(resultStorage);
        compiler->lastCxxRetValue_ = loaded;
        return loaded;
    }

    compiler->lastCxxRetTemp_ = nullptr;
    compiler->lastCxxRetValue_ = nullptr;
    llvm::Value* loaded = compiler->CreateLoad(namedVar.BaseType, direct);
    *assignmentResult = {};
    assignmentResult->TypeAndValue = namedVar.TypeAndValue;
    assignmentResult->TypeAndValue.VariableName.clear();
    assignmentResult->TypeAndValue.IsMove = false;
    assignmentResult->TypeAndValue.IsAlias = true;
    assignmentResult->Primary = loaded;
    assignmentResult->BaseType = loaded->getType();
    assignmentResult->Storage = direct;
    assignmentResult->CallerName = namedVar.CallerName;
    assignmentResult->FieldName = namedVar.FieldName;
    assignmentResult->MovePathKey = namedVar.MovePathKey;
    assignmentResult->MovePathHasDynamicIndex = namedVar.MovePathHasDynamicIndex;
    return loaded;
}

llvm::Value* MainListener::TryDirectCxxAssignOperator(
        antlr4::ParserRuleContext* ctx, const LLVMBackend::NamedVariable& destination,
        const std::string& typeName, const LLVMBackend::NamedVariable& rhsNV,
        std::string& refusal, bool probeOnly,
        LLVMBackend::TypeAndValue* selectedReturn, bool zeroAsNullptr) {
        auto* compiler = Compiler(ctx);
        OperatorCallReinitScope reinitScope(compiler, ctx);
        refusal.clear();
        if (destination.Storage == nullptr || destination.BaseType == nullptr) return nullptr;
        const std::string opName = "operator=";
        // An out-of-line template operator= is refused "no definition" until requested (as the
        // prvalue gate in ParseAssignmentExpression does): request it before the lookup below.
        if (compiler->IsCxxRecord(typeName))
        {
            compiler->EnsureCxxMemberProjected(typeName, opName);
            if (const auto* refusedInfo = compiler->GetCxxClassInfo(typeName);
                refusedInfo != nullptr && refusedInfo->refusedMembers.count(opName) != 0)
                compiler->TryBindRefusedCxxMember(typeName, opName);
        }
        const std::string resolved = compiler->ResolveTypeAlias(typeName);
        LLVMBackend::NamedVariable source = rhsNV;
        auto* right = LoadNamedVariable(source);
        if (right == nullptr) return nullptr;
        LLVMBackend::NamedVariable probeArg = rhsNV;
        probeArg.Primary = right;
        if (probeArg.BaseType == nullptr) probeArg.BaseType = right->getType();
        if (probeArg.LiteralIdentity.empty() && !zeroAsNullptr)
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(ctx);
                assignment != nullptr && assignment->assignmentExpression() != nullptr)
                probeArg.LiteralIdentity = CxxLiteralOperandIdentity(
                    assignment->assignmentExpression());
        // The source's own type; an unnamed literal carries it only in the lowered type.
        LLVMBackend::TypeAndValue sourceType = probeArg.TypeAndValue;
        if (sourceType.TypeName.empty() && !sourceType.Pointer && probeArg.BaseType != nullptr)
            sourceType.TypeName = probeArg.BaseType->isFloatingPointTy()
                ? (probeArg.BaseType->isFloatTy() ? "float" : "double")
                : probeArg.BaseType->isIntegerTy(1) ? "bool"
                : probeArg.BaseType->isIntegerTy(8) ? "char"
                : probeArg.BaseType->isIntegerTy() ? "int" : "";

        auto isThisClass = [&](const LLVMBackend::FunctionSymbol& candidate) {
            return !candidate.Parameters.empty()
                && compiler->ResolveTypeAlias(candidate.Parameters[0].TypeName) == resolved;
        };
        auto classParameter = [&](const LLVMBackend::TypeAndValue& param) {
            const bool byReference = param.Pointer && (param.IsAlias || param.IsRvalueRef)
                && !param.ElemPointer;
            return (!param.Pointer || byReference)
                && (compiler->IsCxxRecord(param.TypeName)
                    || compiler->dataStructures.count(param.TypeName) != 0);
        };
        // U is exactly the source type (a by-value or const-reference U).
        auto exactParameter = [&](const LLVMBackend::TypeAndValue& param) {
            const bool byReference = param.Pointer && (param.IsAlias || param.IsRvalueRef)
                && !param.ElemPointer;
            const bool pointer = byReference ? false : param.Pointer;
            return !sourceType.TypeName.empty()
                && compiler->ResolveTypeAlias(param.TypeName)
                       == compiler->ResolveTypeAlias(sourceType.TypeName)
                && pointer == sourceType.Pointer
                && (byReference ? false : param.ElemPointer) == sourceType.ElemPointer;
        };
        auto arithmetic = [](const LLVMBackend::TypeAndValue& tv) {
            return !tv.Pointer
                && (tv.IsInteger() != -1 || tv.IsFloatingPoint() != -1 || tv.TypeName == "bool");
        };
        // The direct candidates, by kind: declared non-templates, or template instantiations.
        // Copies: offering a subset rebuilds the table, so pointers into it would dangle.
        auto collect = [&](bool templates, bool convertingToo = false) {
            std::vector<LLVMBackend::FunctionSymbol> found;
            std::set<std::string> declaredLinkages;
            if (auto record = compiler->cxxRecordEntries_.find(typeName);
                record != compiler->cxxRecordEntries_.end())
                for (size_t i = 0; i < record->second.members.size(); ++i)
                {
                    const auto& member = record->second.members[i];
                    if (member.name != opName || member.isImplicit || !member.bindRefusal.empty())
                        continue;
                    const std::string linkage = member.linkageName.empty() && member.isDeleted
                        ? std::format("__cflat_deleted_{}_{}", typeName, i)
                        : member.linkageName;
                    if (!linkage.empty()) declaredLinkages.insert(linkage);
                }
            auto candidates = compiler->functionTable.find(opName);
            if (candidates == compiler->functionTable.end()) return found;
            for (const auto& candidate : candidates->second)
            {
                const bool isTemplate = candidate.UniqueName.starts_with("__cflat_tpl_");
                if (!candidate.IsCxx || !isThisClass(candidate) || candidate.Parameters.size() != 2
                    || isTemplate != templates
                    || (!isTemplate && declaredLinkages.count(candidate.UniqueName) == 0
                        && !(candidate.IsDeleted && arithmetic(candidate.Parameters[1])))
                    || compiler->ResolveTypeAlias(candidate.Parameters[1].TypeName) == resolved
                    || (!convertingToo && classParameter(candidate.Parameters[1])
                        && !exactParameter(candidate.Parameters[1])))
                    continue;
                found.push_back(candidate);
            }
            return found;
        };

        /*
         * Offer ONLY `offered` for the duration of `body`. The restore re-inserts just the hidden
         * candidates at their original positions, by key: the call may insert into the table or
         * update an entry it binds, and neither change may be rolled back.
         */
        auto withOffered = [&](const std::set<std::string>& offered, auto&& body) {
            std::vector<std::pair<size_t, LLVMBackend::FunctionSymbol>> hidden;
            {
                auto& table = compiler->functionTable[opName];
                std::vector<LLVMBackend::FunctionSymbol> kept;
                for (size_t i = 0; i < table.size(); ++i)
                    if (isThisClass(table[i]) && offered.count(table[i].UniqueName) == 0)
                        hidden.emplace_back(i, table[i]);
                    else
                        kept.push_back(table[i]);
                table = std::move(kept);
            }
            auto restore = [&]() {
                auto& table = compiler->functionTable[opName];
                for (auto& [index, symbol] : hidden)
                    table.insert(table.begin() + std::min(index, table.size()), std::move(symbol));
                compiler->RecordFunctionSymbols(opName);
            };
            try
            {
                auto result = body();
                restore();
                return result;
            }
            catch (...)
            {
                restore();
                throw;
            }
        };
        // The `=` call for one argument value: the scalar itself, or a converted temporary.
        auto emitCallArg = [&](const LLVMBackend::NamedVariable& arg,
                               llvm::Value* argValue) -> llvm::Value* {
            auto* left = compiler->CreateLoad(destination.BaseType, destination.Storage);
            return CxxAssignSretScope::EmitOperatorCall(compiler, [&]() {
                return TryBinaryOperatorOverload(
                    left, "=", argValue, ctx, destination.BaseType,
                    arg.TypeAndValue.DepthIsAboutThisValue() ? arg.TypeAndValue.PointerDepth : 0,
                    arg.TypeAndValue.ElemPointer, destination.Storage, arg.Storage,
                    /*reportMissing*/ false, /*allowReversed*/ false, /*lhsIsRvalue*/ false,
                    arg.IsRvalue, typeName, arg.TypeAndValue.TypeName,
                    0, false, {}, {}, false, {}, {}, false, {}, {}, false, {}, arg.CxxArithIdentity, arg.IsExplicitMove,
                    false, destination.TypeAndValue.IsCxxNullptrT,
                    arg.TypeAndValue.IsCxxNullptrT, false, false,
                    compiler->CxxOperandObjectCv(destination), compiler->CxxOperandObjectCv(arg));
            });
        };
        auto emitCall = [&]() -> llvm::Value* { return emitCallArg(rhsNV, right); };
        /*
         * The real call, run once under suppressed diagnostics into a detached block. Success
         * keeps it: the block is spliced in at the insertion point (or branched to when the call
         * split it). Failure deletes every block it created, so probe and call never diverge.
         */
        auto speculateWith = [&](const std::set<std::string>& offered, auto&& emitOne)
            -> llvm::Value* {
            auto savedIP = compiler->builder->saveIP();
            auto savedDebugLoc = compiler->builder->getCurrentDebugLocation();
            auto* savedRetTemp = compiler->lastCxxRetTemp_;
            auto* savedRetValue = compiler->lastCxxRetValue_;
            const auto savedReturnType = compiler->lastCallReturnType;
            const bool savedSuppress = compiler->suppressErrors_;
            auto* origin = savedIP.getBlock();
            if (origin == nullptr || compiler->currentFunction == nullptr) return nullptr;
            auto* scratch = llvm::BasicBlock::Create(*compiler->context, "cxx.assign",
                                                     compiler->currentFunction);
            compiler->builder->SetInsertPoint(scratch);
            compiler->suppressErrors_ = true;
            auto ledgers = compiler->SnapshotDetectionLedgers();
            const auto mark = compiler->MarkOwnedTemps();
            auto createdBlocks = [&]() {
                std::vector<llvm::BasicBlock*> created;
                bool after = false;
                for (auto& block : *compiler->currentFunction)
                {
                    if (&block == scratch) after = true;
                    if (after) created.push_back(&block);
                }
                return created;
            };
            auto discard = [&]() {
                compiler->DiscardOwnedTempsSince(mark);
                compiler->RestoreDetectionLedgers(ledgers);
                compiler->suppressErrors_ = savedSuppress;
                compiler->lastCxxRetTemp_ = savedRetTemp;
                compiler->lastCxxRetValue_ = savedRetValue;
                compiler->lastCallReturnType = savedReturnType;
                compiler->builder->restoreIP(savedIP);
                compiler->builder->SetCurrentDebugLocation(savedDebugLoc);
                const auto created = createdBlocks();
                for (auto* block : created) block->dropAllReferences();
                for (auto* block : created) block->eraseFromParent();
            };
            llvm::Value* result = nullptr;
            try
            {
                result = withOffered(offered, emitOne);
            }
            catch (const SpeculativeEvalAbort&) { result = nullptr; }
            catch (...)
            {
                discard();
                throw;
            }
            if (result == nullptr)
            {
                discard();
                return nullptr;
            }
            const LLVMBackend::TypeAndValue selected = compiler->lastCallReturnType;
            if (selectedReturn != nullptr) *selectedReturn = selected;
            if (probeOnly)
            {
                discard();
                return llvm::UndefValue::get(compiler->builder->getInt1Ty());
            }
            compiler->suppressErrors_ = savedSuppress;
            const auto created = createdBlocks();
            // getTerminator() asserts on an open block; these ask whether one is still open.
            if (created.size() == 1 && cflat_llvm::GetTerminatorOrNull(scratch) == nullptr)
            {
                // One straight-line block: move its instructions to the insertion point.
                origin->splice(savedIP.getPoint(), scratch);
                // Temps the call registered (a by-value result) were keyed to `scratch`.
                compiler->RekeyOwnedTempsSince(mark, scratch, origin);
                scratch->eraseFromParent();
                compiler->builder->restoreIP(savedIP);
                return result;
            }
            if (savedIP.getPoint() == origin->end()
                && cflat_llvm::GetTerminatorOrNull(origin) == nullptr)
            {
                // The call split its block: enter it from the insertion point, stay at its end.
                llvm::BranchInst::Create(scratch, origin);
                return result;
            }
            discard();
            return withOffered(offered, emitOne);
        };
        auto speculate = [&](const std::set<std::string>& offered) -> llvm::Value* {
            return speculateWith(offered, emitCall);
        };
        auto names = [](const std::vector<LLVMBackend::FunctionSymbol>& symbols) {
            std::set<std::string> out;
            for (const auto& symbol : symbols) out.insert(symbol.UniqueName);
            return out;
        };

        const auto nonTemplates = collect(/*templates*/ false);
        const bool nullPointerConstant = !zeroAsNullptr
            && compiler->IsNullPointerConstantArgument(probeArg, /*cxx*/ true);
        std::vector<LLVMBackend::FunctionSymbol> exact;
        for (const auto& candidate : nonTemplates)
            if (exactParameter(candidate.Parameters[1])) exact.push_back(candidate);

        if (!exact.empty())
            if (auto* result = speculate(names(exact))) return result;
        bool templateInstantiated = false;
        if (compiler->IsCxxRecord(typeName)
            && compiler->HasCxxFunctionTemplateMember(typeName, opName))
        {
            LLVMBackend::NamedVariable receiver;
            receiver.Primary = destination.Storage;
            receiver.Storage = destination.Storage;
            receiver.BaseType = destination.Storage->getType();
            receiver.TypeAndValue.TypeName = typeName;
            receiver.TypeAndValue.Pointer = true;
            std::vector<LLVMBackend::NamedVariable> templateArguments = { receiver, probeArg };
            templateArguments[1].TypeAndValue.VariableName.clear();
            std::string registeredName, templateError;
            if (compiler->RequestCxxFunctionTemplate(opName, typeName, {}, templateArguments, {},
                                                     registeredName, templateError))
            {
                const auto instantiated = names(collect(/*templates*/ true));
                templateInstantiated = !instantiated.empty();
                if (templateInstantiated)
                    if (auto* result = speculate(instantiated)) return result;
            }
        }
        const bool arithmeticCandidates = std::all_of(
            nonTemplates.begin(), nonTemplates.end(), [&](const auto& candidate) {
                return candidate.Parameters.size() == 2
                    && arithmetic(candidate.Parameters[1])
                    && !candidate.Parameters[1].Pointer;
            });
        const bool nullConstantCandidates = nullPointerConstant
            && std::all_of(nonTemplates.begin(), nonTemplates.end(), [&](const auto& candidate) {
                const auto& param = candidate.Parameters[1];
                return candidate.Parameters.size() == 2
                    && (arithmetic(param) || param.Pointer || param.IsCxxNullptrT);
            });
        if (!templateInstantiated && !nonTemplates.empty() && arithmetic(sourceType)
            && (arithmeticCandidates || nullConstantCandidates))
        {
            LLVMBackend::NamedVariable objectArg;
            objectArg.Primary = compiler->CreateLoad(destination.BaseType, destination.Storage);
            objectArg.Storage = destination.Storage;
            objectArg.BaseType = objectArg.Primary->getType();
            objectArg.TypeAndValue = destination.TypeAndValue;
            objectArg.TypeAndValue.Pointer = false;
            objectArg.TypeAndValue.PointerDepth = 0;
            objectArg.TypeAndValue.ElemPointer = false;

            struct RankedAssign
            {
                const LLVMBackend::FunctionSymbol* candidate;
                std::vector<LLVMBackend::CxxConversionRank> ranks;
            };
            std::vector<RankedAssign> ranked;
            bool fullyRanked = true;
            for (const auto& candidate : nonTemplates)
            {
                auto ranks = compiler->RankCxxConversionSequences(
                    { objectArg, probeArg }, candidate);
                if (nullPointerConstant && candidate.Parameters[1].IsCxxNullptrT
                    && ranks.size() == 2)
                {
                    // A literal zero to nullptr_t is a conversion, tied with integral conversions.
                    ranks[1].rank = 2;
                    ranks[1].cxxViable = true;
                    ranks[1].from = "0";
                }
                if (ranks.size() != 2 || ranks[0].rank == LLVMBackend::kCxxNonViableRank
                    || ranks[1].rank < 0
                    || ranks[1].rank == LLVMBackend::kCxxNonViableRank)
                {
                    fullyRanked = false;
                    break;
                }
                ranked.push_back({ &candidate, std::move(ranks) });
            }
            if (fullyRanked)
            {
                std::vector<const RankedAssign*> winners;
                for (const auto& candidate : ranked)
                {
                    bool beaten = false;
                    for (const auto& other : ranked)
                    {
                        bool crossing = false;
                        if (&candidate != &other
                            && compiler->CompareCxxConversionRanks(
                                other.ranks, candidate.ranks, crossing) == -1 && !crossing)
                        {
                            beaten = true;
                            break;
                        }
                    }
                    // A using-declared base operator= is listed once per route; one function, one winner.
                    if (!beaten && std::none_of(winners.begin(), winners.end(), [&](const RankedAssign* w) {
                            return w->candidate->UniqueName == candidate.candidate->UniqueName;
                        }))
                        winners.push_back(&candidate);
                }
                if (winners.size() == 1)
                {
                    if (winners.front()->candidate->IsDeleted)
                    {
                        refusal = "clang: overload resolution selected deleted operator '='";
                        return nullptr;
                    }
                    if (auto* result = speculate({ winners.front()->candidate->UniqueName }))
                        return result;
                }
                // Two equally ranked winners (`1` to int or double): clang's ambiguity, not a pick.
                else if (winners.size() > 1)
                {
                    refusal = "clang: use of overloaded operator '=' is ambiguous";
                    return nullptr;
                }
            }
        }
        if (!nonTemplates.empty())
            if (auto* result = speculate(names(nonTemplates))) return result;

        // A literal 0 is a null pointer constant: an `int*` / nullptr_t operator= (or BP(int*)) takes
        // it as nullptr. That standard conversion outranks the BC(0) converting route below.
        if (nullPointerConstant)
        {
            LLVMBackend::NamedVariable nullArg;
            nullArg.Primary = llvm::ConstantPointerNull::get(
                llvm::PointerType::getUnqual(*compiler->context));
            nullArg.BaseType = nullArg.Primary->getType();
            nullArg.IsRvalue = true;
            std::string nullRefusal;
            if (auto* result = TryDirectCxxAssignOperator(ctx, destination, typeName, nullArg,
                    nullRefusal, probeOnly, selectedReturn, /*zeroAsNullptr*/ true))
                return result;
        }

        // Clang's converting-constructor route: `x = 7` binds `operator=(const BC&)` to `BC(7)`, a
        // null pointer constant to `BP(nullptr)`; a mutable-reference arithmetic param never blocks.
        const bool nullSource = rhsNV.IsRvalue
            && (rhsNV.TypeAndValue.IsCxxNullptrT || llvm::isa<llvm::ConstantPointerNull>(right));
        if (!templateInstantiated && (arithmetic(sourceType) || nullSource))
        {
            bool arithmeticViable = false;
            bool singleTarget = true;
            std::string targetType;
            std::set<std::string> viaCtor;
            for (const auto& candidate : collect(/*templates*/ false, /*convertingToo*/ true))
            {
                const auto& p = candidate.Parameters[1];
                if (arithmetic(p) && !nullSource)
                {
                    const std::string spelling = compiler->CxxReferenceParameterSpelling(candidate, 1);
                    if (!(p.IsRvalueRef || p.IsCxxRefToPointer
                          || (p.IsAlias && !p.CxxConstRef() && !spelling.starts_with("const "))))
                        arithmeticViable = true;
                }
                if (!classParameter(p)
                    || !compiler->CanImplicitlyConstructCxxClass(probeArg, p, !p.Pointer, false))
                    continue;
                const std::string target = compiler->ResolveTypeAlias(p.TypeName);
                if (targetType.empty()) targetType = target;
                else if (targetType != target) singleTarget = false;
                viaCtor.insert(candidate.UniqueName);
            }
            if (!arithmeticViable && singleTarget && !viaCtor.empty())
            {
                auto emitConverted = [&]() -> llvm::Value* {
                    LLVMBackend::NamedVariable converted = rhsNV;
                    converted.Primary = right;
                    std::string ctorRefusal;
                    if (compiler->ConvertThroughCxxConvertingCtor(converted, targetType, nullptr,
                            ctorRefusal) != LLVMBackend::CxxConvertingCtorResult::Converted)
                        return nullptr;
                    converted.IsRvalue = true;
                    return emitCallArg(converted, converted.Primary);
                };
                if (auto* result = speculateWith(viaCtor, emitConverted)) return result;
            }
        }

        // C++ would call an arithmetic `operator=(U)` for an arithmetic source (a standard
        // conversion) that CFlat's call rules refuse: say so rather than reroute through T(u).
        if (!templateInstantiated && arithmetic(sourceType))
            for (const auto& candidate : nonTemplates)
            {
                const auto& p = candidate.Parameters[1];
                if (!arithmetic(p)) continue;
                // A mutable reference takes no converted source in C++ either: not a refusal.
                const std::string spelling = compiler->CxxReferenceParameterSpelling(candidate, 1);
                if (p.IsRvalueRef || p.IsCxxRefToPointer
                    || (p.IsAlias && !p.CxxConstRef() && !spelling.starts_with("const ")))
                    continue;
                const std::string to = spelling.empty() ? SpellType(*compiler, p) : spelling;
                refusal = std::format(
                    "C++ resolves this assignment to '{}.operator=({})', which needs a "
                    "conversion CFlat does not make implicitly ('{}' to '{}'); cast the source to "
                    "'{}' to call it, or spell the conversion out as '{}(<source>)'",
                    compiler->DisplayCxxClassName(typeName), to, sourceType.TypeName, to, to,
                    compiler->DisplayCxxClassName(typeName));
                break;
            }
        return nullptr;
}

bool MainListener::EmitForeignCxxValueIntoSlot(
        const LLVMBackend::TypeAndValue& destType,
        llvm::Value* destination,
        LLVMBackend::NamedVariable& sourceNV,
        llvm::Value* sourceValue,
        const LLVMBackend::OwnedTempMark& ownedTempMark,
        const char* context,
        antlr4::ParserRuleContext* errCtx,
        bool intoFreshSlot,
        bool replaceExistingAfterConversion) {
        auto* compiler = Compiler(errCtx);
        if (destination == nullptr || sourceValue == nullptr
            || destType.Pointer || destType.ElemPointer || destType.IsArrayView)
            return false;
        const bool foreignNontrivial = compiler->IsForeignNontrivialCxxClass(destType.TypeName);
        const auto* classInfo = foreignNontrivial ? nullptr
            : compiler->GetCxxClassInfo(destType.TypeName);
        const bool trivialCtorTemplateCopy = !foreignNontrivial
            && compiler->IsCxxTriviallyCopyableRecord(destType.TypeName)
            && classInfo != nullptr && classInfo->hasCtorTemplate;
        const bool clangMovePick = compiler->CxxMovePickNeedsClang(destType.TypeName);
        if (!foreignNontrivial && !trivialCtorTemplateCopy && !clangMovePick) return false;

        auto* retTemp = compiler->lastCxxRetTemp_;
        const bool outermostTemp = retTemp != nullptr
            && ((sourceNV.Primary != nullptr && sourceNV.Primary == compiler->lastCxxRetValue_)
                || sourceNV.Storage == retTemp);
        const bool sameClass = !sourceNV.TypeAndValue.Pointer
            && sourceNV.TypeAndValue.TypeName == destType.TypeName;
        // A prvalue of a trivially copyable class IS the slot's object (guaranteed elision).
        const bool trivialPrvalue = sourceNV.IsCxxPrvalueTemp && !foreignNontrivial
            && compiler->IsCxxTriviallyCopyableRecord(destType.TypeName);
        if ((sourceNV.IsCxxMoveSelected || trivialPrvalue) && sameClass
            && sourceValue->getType() == compiler->GetType(destType))
        {
            compiler->builder->CreateStore(sourceValue, destination);
            compiler->FlushOwnedTempsSince(ownedTempMark, nullptr, nullptr);
            return true;
        }
        if (intoFreshSlot && !replaceExistingAfterConversion && sameClass && sourceNV.IsRvalue
            && AdoptNullConditionalCallTemp(compiler, sourceNV, destination, destType.TypeName))
        {
            compiler->FlushOwnedTempsSince(ownedTempMark, nullptr, nullptr);
            return true;
        }
        llvm::Value* registerSource = nullptr;
        if (outermostTemp && compiler->IsRegisterReturnTemp(retTemp))
            registerSource = retTemp;
        else if (sameClass && sourceNV.IsRvalue && !sourceNV.IsExplicitMove
                 && compiler->IsRegisterReturnTemp(sourceNV.Storage))
            registerSource = sourceNV.Storage;   // e.g. a `?.` join of register-returned results
        if (registerSource != nullptr)
        {
            // A register-returned prvalue moves its bits into the slot; its temp gives up ownership.
            compiler->UnregisterOwnedStructTemp(registerSource);
            compiler->builder->CreateStore(compiler->builder->CreateLoad(
                compiler->GetType(destType), registerSource), destination);
            compiler->FlushOwnedTempsSince(ownedTempMark, nullptr, nullptr);
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
            return true;
        }
        if (outermostTemp)
        {
            compiler->EmitCxxCopyOrMoveConstruct(destType.TypeName, destination, retTemp,
                                                 /*useMove*/ true, context);
            // The returned temporary was selected by this store. Its moved-from C++ object still
            // owes a destructor, so flush only the temporaries created by this RHS.
            compiler->FlushOwnedTempsSince(ownedTempMark, nullptr, nullptr);
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
            return true;
        }
        // A C++ value ternary joins the selected sret slots with a storage PHI. The branch
        // temporaries are still individually tracked, so move from the selected slot and flush
        // those temporaries after the destination has taken the value.
        auto* valuePhi = llvm::dyn_cast<llvm::PHINode>(sourceValue);
        auto* storagePhi = llvm::dyn_cast_or_null<llvm::PHINode>(sourceNV.Storage);
        bool ownedCxxTempJoin = sameClass && valuePhi != nullptr && storagePhi != nullptr
            && valuePhi->getNumIncomingValues() == storagePhi->getNumIncomingValues();
        for (unsigned i = 0; ownedCxxTempJoin && i < valuePhi->getNumIncomingValues(); ++i)
        {
            LLVMBackend::NamedVariable arm;
            arm.Primary = valuePhi->getIncomingValue(i);
            arm.Storage = storagePhi->getIncomingValue(i);
            arm.TypeAndValue.TypeName = destType.TypeName;
            ownedCxxTempJoin = compiler->IsOwnedTempValue(arm);
        }
        if (ownedCxxTempJoin)
        {
            compiler->EmitCxxCopyOrMoveConstruct(destType.TypeName, destination,
                                                 sourceNV.Storage,
                                                 /*useMove*/ true, context);
            compiler->FlushOwnedTempsSince(ownedTempMark, nullptr, nullptr);
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
            return true;
        }
        if (retTemp == nullptr && sameClass && sourceNV.Storage != nullptr)
        {
            compiler->EmitCxxCopyOrMoveConstruct(destType.TypeName, destination,
                                                 sourceNV.Storage,
                                                 sourceNV.IsRvalue || sourceNV.CxxParamLastUse
                                                     || sourceNV.IsExplicitMove
                                                     || sourceNV.TypeAndValue.IsMove,
                                                 context, {}, false, false,
                                                 (sourceNV.IsExplicitMove || sourceNV.TypeAndValue.IsMove)
                                                     && sourceNV.FieldName.empty()
                                                     && sourceNV.OwningStructName.empty()
                                                     && !sourceNV.IsCxxMoveSelected
                                                     && !compiler->IsOwnedTempValue(sourceNV));
            // An element of an owned holder temp is destroyed by that holder's full dtor.
            if (sourceNV.IsElementAccess && sourceNV.IsRvalue
                && !compiler->IsFieldOfOwnedStructTemp(sourceNV.Storage, sourceNV.Primary))
                DestroyForeignCxxRelocationSource(sourceNV);
            // A moved-from C++ object remains alive and still needs its destructor. A CFlat move
            // parameter aliases caller storage, so only its last-use cleanup belongs to the caller.
            if (sourceNV.CxxParamLastUse && !sourceNV.IsElementAccess)
            {
                const std::string sourceName = sourceNV.CallerName.empty()
                    ? sourceNV.TypeAndValue.VariableName
                    : sourceNV.CallerName.get();
                if (!sourceName.empty())
                    compiler->MarkVariableMoved(sourceName);
            }
            return true;
        }
        if (retTemp == nullptr && sameClass && sourceValue->getType() == compiler->GetType(destType))
        {
            compiler->builder->CreateStore(sourceValue, destination);
            return true;
        }
        // R5: a raw T* into a `unique T*` slot on a C++ class (std::unique_ptr<T>) adopts it.
        {
            auto adoptSource = sourceNV;
            adoptSource.Primary = sourceValue;
            if (compiler->IsRawPointerForCxxUniquePtr(destType.TypeName, adoptSource)
                && compiler->TryAdoptRawPointerIntoCxxUniquePtr(destType.TypeName, destination,
                                                                adoptSource, context, &destType))
                return true;
        }
        // Plan converting-constructors.md point 1: a brace element / slot initializer `u` is
        // `T(u)`.
        if (!sameClass)
        {
            std::string refusal;
            LLVMBackend::NamedVariable converted = sourceNV;
            if (converted.Primary == nullptr) converted.Primary = sourceValue;
            // Copy-init (declaration, brace element, field): a fresh slot takes the converting ctor
            // in place like C++; otherwise build the owned `T(u)` temporary and move it in.
            switch (compiler->ConvertThroughCxxConvertingCtor(converted, destType.TypeName,
                                                              intoFreshSlot ? destination : nullptr,
                                                              refusal,
                                                              /*directInit*/ false,
                                                              /*allowScalarNarrowing*/ true))
            {
            case LLVMBackend::CxxConvertingCtorResult::Converted:
                if (!intoFreshSlot)
                {
                    if (replaceExistingAfterConversion)
                        if (auto* dtor = compiler->GetOrCreateFullDestructor(destType.TypeName))
                            compiler->EmitReplacementDestructor(dtor, destination, destType.TypeName);
                    compiler->EmitCxxCopyOrMoveConstruct(destType.TypeName, destination,
                                                         converted.Storage, /*useMove*/ true,
                                                         context);
                }
                compiler->FlushOwnedTempsSince(ownedTempMark, nullptr, nullptr);
                return true;
            case LLVMBackend::CxxConvertingCtorResult::Refused:
                LogErrorContext(errCtx, std::format(
                    "cannot initialize C++ class '{}' from this expression; {}",
                    compiler->DisplayCxxClassName(destType.TypeName), refusal));
                return true;
            default:
                break;
            }
        }

        LogErrorContext(errCtx, std::format(
            "cannot initialize C++ class '{}' from this expression; use '{}(args)', a '{}' lvalue, "
            "or 'move <{}> lvalue'",
            compiler->DisplayCxxClassName(destType.TypeName),
            compiler->DisplayCxxClassName(destType.TypeName),
            compiler->DisplayCxxClassName(destType.TypeName),
            compiler->DisplayCxxClassName(destType.TypeName)));
        return true;
}

void MainListener::DestroyForeignCxxRelocationSource(
        const LLVMBackend::NamedVariable& sourceNV) {
    auto* compiler = Compiler();
    const bool dereferencedStorage = sourceNV.Storage != nullptr
        && llvm::isa<llvm::LoadInst>(sourceNV.Storage);
    if ((!sourceNV.IsElementAccess && !sourceNV.FieldPathThroughPointer
            && !dereferencedStorage)
        || !sourceNV.IsRvalue || sourceNV.Storage == nullptr
        || sourceNV.TypeAndValue.Pointer
        || !compiler->IsForeignNontrivialCxxClass(sourceNV.TypeAndValue.TypeName))
        return;
    if (auto* dtor = compiler->GetFullDestructorForDelete(sourceNV.TypeAndValue.TypeName))
        compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { sourceNV.Storage });
}

bool MainListener::EmitForeignCxxFixedArrayIntoSlot(
        const LLVMBackend::DeclTypeAndValue& field,
        llvm::Value* destination,
        llvm::Value* sourceSlot,
        const char* context,
        antlr4::ParserRuleContext* errCtx) {
        auto* compiler = Compiler(errCtx);
        if (destination == nullptr || field.Pointer
            || field.ElemPointer || field.IsArrayView || field.ConstArraySize == 0
            || !compiler->IsForeignNontrivialCxxClass(field.TypeName))
            return false;

        auto* arrTy = llvm::dyn_cast<llvm::ArrayType>(compiler->GetType(field));
        auto* dtor = compiler->GetOrCreateFullDestructor(field.TypeName);
        if (arrTy == nullptr || dtor == nullptr) return false;

        uint64_t count = field.ConstArraySize;
        for (uint64_t dim : field.Rare.get().ConstInnerDimensions) count *= dim;
        llvm::Value* zero = compiler->builder->getInt32(0);
        std::vector<uint64_t> dimensions;
        dimensions.reserve(field.Rare.get().ConstInnerDimensions.size() + 1);
        dimensions.push_back(field.ConstArraySize);
        dimensions.insert(dimensions.end(), field.Rare.get().ConstInnerDimensions.begin(),
                          field.Rare.get().ConstInnerDimensions.end());

        for (uint64_t flatIndex = 0; flatIndex < count; ++flatIndex)
        {
            uint64_t remaining = flatIndex;
            std::vector<llvm::Value*> indices{ zero };
            for (size_t dim = 0; dim < dimensions.size(); ++dim)
            {
                uint64_t stride = 1;
                for (size_t trailing = dim + 1; trailing < dimensions.size(); ++trailing)
                    stride *= dimensions[trailing];
                uint64_t index = remaining / stride;
                remaining %= stride;
                indices.push_back(compiler->builder->getInt32((uint32_t)index));
            }

            auto* destinationElem = compiler->builder->CreateInBoundsGEP(
                arrTy, destination, indices, "fieldarrelem");
            if (sourceSlot == nullptr)
            {
                compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { destinationElem });
                continue;
            }
            auto* sourceElem = compiler->builder->CreateInBoundsGEP(
                arrTy, sourceSlot, indices, "fieldsrcarrelem");
            compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { destinationElem });
            compiler->EmitCxxCopyOrMoveConstruct(field.TypeName, destinationElem, sourceElem,
                                                 /*useMove*/ true, context);
            compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { sourceElem });
        }
        return true;
}

// An aggregate C++ class has no constructor: a scalar `v` into it brace-elides, so clang builds
// `T{v}` (copy-list-init, narrowing checked) in `slot`. False after logging a refusal.
bool MainListener::EmitCxxAggregateScalarInit(
        const std::string& classTypeName,
        llvm::Value* slot,
        const LLVMBackend::NamedVariable& source,
        llvm::Value* val,
        antlr4::ParserRuleContext* errCtx) {
        auto* compiler = Compiler(errCtx);
        std::string wrapperName;
        std::string wrapperError;
        std::vector<LLVMBackend::NamedVariable> elements{ source };
        // A literal carries no type name; the brace wrapper spells its LLVM type.
        if (elements[0].TypeAndValue.TypeName.empty())
            elements[0].TypeAndValue.TypeName = compiler->LlvmTypeToTypeName(val->getType());
        // Prepared and folded as the element of `T x{v}`: a constant (const local,
        // enumerator) stays a constant for clang's narrowing check.
        if (auto* expression = errCtx != nullptr
                ? errCtx->getRuleContext<CFlatParser::AssignmentExpressionContext>(0) : nullptr)
        {
            LLVMBackend::NamedVariable& element = elements[0];
            element.CxxLvalueKind = CxxArgumentLvalueKind(expression);
            std::vector<std::string> targetTypes;
            PrepareCxxBraceElement(element, val, false, false, std::string(), targetTypes);
            auto* literalShape = SolePostfixExpressionShape(expression);
            const bool literalElement = literalShape != nullptr
                && literalShape->primaryExpression() != nullptr
                && literalShape->primaryExpression()->Constant() != nullptr;
            std::string enumSpelling;
            const bool importedEnum = compiler->CxxImportedEnumElementSpelling(
                element.TypeAndValue.TypeName, enumSpelling);
            if (!element.ConstFoldInt.has_value() && !element.IsExplicitMove
                && (element.TypeAndValue.IsInteger() != -1
                    || (importedEnum && !element.IsRvalue && element.CxxLvalueKind == 1
                        && element.TypeAndValue.IsConstObject()
                        && !compiler->IsCxxEnumeratorPrvalueStorage(element.Storage)))
                && !literalElement && !llvm::isa<llvm::ConstantInt>(element.Primary)
                && !llvm::isa_and_nonnull<llvm::GlobalVariable>(element.Storage))
                element.ConstFoldInt = FoldCompileTimeInt(compiler, expression);
        }
        std::vector<size_t> forwarded;
        std::vector<std::vector<LLVMBackend::NamedVariable>> deferredArguments;
        if (!compiler->RequestCxxDirectBraceConstructor(classTypeName, elements,
                "{__cflat_arg_0__}", /*copyListInit*/ true, wrapperName, wrapperError,
                true, &forwarded, nullptr, &deferredArguments))
        {
            LogErrorContext(errCtx, wrapperError.empty()
                ? std::format("C++ class '{}' has no constructor accepting this brace list",
                    compiler->DisplayCxxClassName(classTypeName))
                : wrapperError);
            return false;
        }
        LLVMBackend::NamedVariable self;
        self.Primary = slot;
        self.BaseType = slot->getType();
        self.TypeAndValue.TypeName = classTypeName;
        self.TypeAndValue.Pointer = true;
        self.IsRvalue = true;
        std::vector<LLVMBackend::NamedVariable> wrapperArguments{ self };
        for (size_t index : forwarded)
        {
            if (index >= elements.size()) continue;
            if (elements[index].IsCxxDirectConstruction && index < deferredArguments.size())
                wrapperArguments.insert(wrapperArguments.end(),
                    deferredArguments[index].begin(), deferredArguments[index].end());
            else if (!elements[index].IsCxxDirectConstruction)
                wrapperArguments.push_back(elements[index]);
        }
        compiler->CreateOverloadedFunctionCall(wrapperName, wrapperArguments);
        return true;
}

bool MainListener::EmitBraceElidedScalar(
        const LLVMBackend::DeclTypeAndValue& aggregateType,
        llvm::Value* slot,
        const LLVMBackend::NamedVariable& source,
        llvm::Value* val,
        bool sourceUnsigned,
        const std::string& owner,
        const LLVMBackend::OwnedTempMark& ownedTempMark,
        antlr4::ParserRuleContext* errCtx,
        bool destinationIsFresh) {
        auto* compiler = Compiler(errCtx);
        if (val == nullptr || (!val->getType()->isIntegerTy()
            && !val->getType()->isFloatingPointTy()))
        {
            LogErrorContext(errCtx, "brace elision requires a scalar value");
            return false;
        }

        LLVMBackend::NamedVariable scalarSource = source;
        scalarSource.Primary = val;
        scalarSource.BaseType = val->getType();
        scalarSource.TypeAndValue.VariableName.clear();
        if (scalarSource.TypeAndValue.TypeName.empty())
            scalarSource.TypeAndValue.TypeName = compiler->LlvmTypeToTypeName(val->getType());
        if (auto* expression = errCtx != nullptr
                ? errCtx->getRuleContext<CFlatParser::AssignmentExpressionContext>(0) : nullptr)
        {
            scalarSource.CxxLvalueKind = CxxArgumentLvalueKind(expression);
            std::vector<std::string> targetTypes;
            PrepareCxxBraceElement(scalarSource, val, false, false, std::string(), targetTypes);
            auto* literalShape = SolePostfixExpressionShape(expression);
            const bool literalElement = literalShape != nullptr
                && literalShape->primaryExpression() != nullptr
                && literalShape->primaryExpression()->Constant() != nullptr;
            std::string enumSpelling;
            const bool importedEnum = compiler->CxxImportedEnumElementSpelling(
                scalarSource.TypeAndValue.TypeName, enumSpelling);
            if (!scalarSource.ConstFoldInt.has_value() && !scalarSource.IsExplicitMove
                && (scalarSource.TypeAndValue.IsInteger() != -1
                    || (importedEnum && !scalarSource.IsRvalue && scalarSource.CxxLvalueKind == 1
                        && scalarSource.TypeAndValue.IsConstObject()
                        && !compiler->IsCxxEnumeratorPrvalueStorage(scalarSource.Storage)))
                && !literalElement && !llvm::isa<llvm::ConstantInt>(scalarSource.Primary)
                && !llvm::isa_and_nonnull<llvm::GlobalVariable>(scalarSource.Storage))
                scalarSource.ConstFoldInt = FoldCompileTimeInt(compiler, expression);
        }

        auto emit = [&](auto&& self, const LLVMBackend::DeclTypeAndValue& target,
                        llvm::Value* targetSlot, unsigned depth) -> bool {
            if (depth > 64)
            {
                LogErrorContext(errCtx, "brace elision exceeded the aggregate nesting limit");
                return false;
            }
            if (target.Pointer || target.ElemPointer || target.IsArrayView)
            {
                LogErrorContext(errCtx, std::format(
                    "cannot brace-elide a scalar into pointer field '{}' of '{}'",
                    target.VariableName, owner));
                return false;
            }
            auto* targetLLVMType = compiler->GetType(target);
            if (targetLLVMType == nullptr)
            {
                LogErrorContext(errCtx, std::format(
                    "cannot determine the first member type of '{}'", owner));
                return false;
            }
            if (auto* arrayType = llvm::dyn_cast<llvm::ArrayType>(targetLLVMType))
            {
                unsigned rank = 0;
                llvm::Type* elementType = arrayType;
                while (auto* nested = llvm::dyn_cast<llvm::ArrayType>(elementType))
                {
                    ++rank;
                    elementType = nested->getElementType();
                }
                if (rank == 0 || elementType == targetLLVMType)
                {
                    LogErrorContext(errCtx, std::format(
                        "cannot determine the first array element of '{}'", owner));
                    return false;
                }
                std::vector<llvm::Value*> indices(rank + 1,
                    compiler->builder->getInt32(0));
                auto* firstElement = compiler->builder->CreateInBoundsGEP(
                    targetLLVMType, targetSlot, indices, "brace_elision_first_element");
                LLVMBackend::DeclTypeAndValue elementTarget = target;
                elementTarget.ConstArraySize = 0;
                if (elementTarget.Rare.engaged()) elementTarget.Rare.mut().ConstInnerDimensions.clear();
                return self(self, elementTarget, firstElement, depth + 1);
            }
            if (auto* structType = llvm::dyn_cast<llvm::StructType>(targetLLVMType))
            {
                const std::string resolved = compiler->ResolveTypeAlias(target.TypeName);
                if (compiler->IsCxxRecord(resolved))
                {
                    if (compiler->IsForeignCxxAggregateClass(resolved))
                        return EmitCxxAggregateScalarInit(resolved, targetSlot,
                            scalarSource, val, errCtx);
                    compiler->CreateAssignment(val, targetSlot, sourceUnsigned, targetLLVMType,
                        target.IsUnsignedInteger() != -1);
                    return false;
                }
                if (!compiler->IsDataStructure(resolved))
                {
                    compiler->CreateAssignment(val, targetSlot, sourceUnsigned, targetLLVMType,
                        target.IsUnsignedInteger() != -1);
                    return false;
                }
                const LLVMBackend::StructData data = compiler->GetDataStructure(structType);
                if (data.StructFields.empty())
                {
                    compiler->CreateAssignment(val, targetSlot, sourceUnsigned, targetLLVMType,
                        target.IsUnsignedInteger() != -1);
                    return false;
                }
                if (auto functions = compiler->functionTable.find("operator=");
                    functions != compiler->functionTable.end()
                    && std::any_of(functions->second.begin(), functions->second.end(),
                        [&](const LLVMBackend::FunctionSymbol& function) {
                            return function.IsMethod && !function.IsCxx
                                && !function.Parameters.empty()
                                && compiler->ResolveTypeAlias(function.Parameters.front().TypeName)
                                    == resolved;
                        }))
                {
                    compiler->CreateAssignment(val, targetSlot, sourceUnsigned, targetLLVMType,
                        target.IsUnsignedInteger() != -1);
                    return false;
                }
                if (!data.Bitfields.empty()
                    && data.Bitfields.front().StorageFieldIndex == 0)
                    return EmitBitfieldScalarInit(data, targetSlot,
                        data.Bitfields.front(), scalarSource, val, errCtx);

                const auto& firstField = data.StructFields.front();
                if (firstField.VariableName.empty())
                {
                    compiler->CreateAssignment(val, targetSlot, sourceUnsigned, targetLLVMType,
                        target.IsUnsignedInteger() != -1);
                    return false;
                }
                auto* firstFieldType = compiler->GetType(firstField);
                if (auto* firstFieldArray = llvm::dyn_cast_or_null<llvm::ArrayType>(firstFieldType))
                {
                    llvm::Type* leafType = firstFieldArray;
                    while (auto* nested = llvm::dyn_cast<llvm::ArrayType>(leafType))
                        leafType = nested->getElementType();
                    if (leafType->isIntegerTy() || leafType->isFloatingPointTy())
                    {
                        auto* firstFieldSlot = compiler->CreateCxxFieldGEP(
                            data, targetSlot, 0, "brace_elision_first_array");
                        compiler->builder->CreateStore(
                            llvm::Constant::getNullValue(firstFieldType), firstFieldSlot);
                    }
                }
                LLVMBackend::NamedVariable nestedSource = scalarSource;
                return EmitOneFieldInit(targetSlot, data, resolved,
                    firstField.VariableName, nestedSource, ownedTempMark, errCtx,
                    destinationIsFresh);
            }
            if (!targetLLVMType->isIntegerTy() && !targetLLVMType->isFloatingPointTy())
            {
                LogErrorContext(errCtx, std::format(
                    "the first leaf of '{}' is not a scalar field", owner));
                return false;
            }

            llvm::Value* converted = targetLLVMType->isIntegerTy(1)
                ? compiler->CoerceToBoolCondition(val)
                : compiler->ConvertScalarToType(val, targetLLVMType, sourceUnsigned,
                    target.IsUnsignedInteger() != -1);
            compiler->builder->CreateStore(converted, targetSlot);
            return true;
        };
        return emit(emit, aggregateType, slot, 0);
}

// A unique<X> value into an interface field (plain, or unique over another interface) stores the held
// object: a moved or produced value hands it over, a named one moves or lends it.
bool MainListener::UnwrapUniqueForInterfaceField(LLVMBackend::NamedVariable& source, llvm::Value*& value,
        const LLVMBackend::TypeAndValue& field, bool joinArm, bool uniqueInterfaceField,
        bool uniqueFieldRead, antlr4::ParserRuleContext* errCtx)
{
    auto* compiler = Compiler(errCtx);
    const std::string type = compiler->ResolveTypeAlias(source.TypeAndValue.TypeName);
    const bool interfaceField = field.IsInterface && !field.Pointer && !field.IsInterfacePointer
        && !field.IsArrayView && field.ConstArraySize == 0;
    if ((!interfaceField && !uniqueInterfaceField) || source.TypeAndValue.Pointer
        || !value->getType()->isStructTy() || !compiler->IsCoreUniqueType(type)
        || type == compiler->ResolveTypeAlias(field.TypeName))
        return true;
    const std::string held = MangledGenericArgument(*compiler, type);
    const bool heldInterface = compiler->IsInterfaceType(held);
    // A by-value `unique` parameter carries IsMove, yet its bare name is still a named owner.
    const bool ownParameter = BareIdentifierInExpression(fieldValueSource_) != nullptr
        && compiler->IsFunctionParameterStorage(source.Storage);
    // `field(q)`: the constructor's own parameter dies with the call, so it moves and never lends.
    if (ownParameter && errCtx == ctorFieldArgument_ && interfaceField && (joinArm || !heldInterface))
    {
        LogErrorContext(errCtx, std::format(
            "copying owning value '{}' by value into a struct field aliases its backing buffer "
            "and will double-free at teardown; use '.copy()' for an independent copy or 'move' "
            "to transfer ownership", SpellType(*compiler, source.TypeAndValue)));
        return false;
    }
    const bool handedOver = !ownParameter
        && (source.TypeAndValue.IsMove || source.IsExplicitMove || source.Storage == nullptr);
    const bool lends = !handedOver && interfaceField;
    // A named owner lends in a brace, as `w.i = u` does; `field(u)` keeps its refusal. A named
    // unique<class> never moves into an owning interface field.
    const bool ctorArgument = errCtx == ctorFieldArgument_;
    if (!handedOver && !(lends ? !ctorArgument || joinArm || (heldInterface && (uniqueFieldRead || ownParameter))
                               : heldInterface || ownParameter))
        return true;
    if (lends && !heldInterface && !compiler->StructImplementsInterface(held, field.TypeName))
    {
        LogErrorContext(errCtx, std::format("'{}' does not implement interface '{}'",
            SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = held }),
            SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = field.TypeName })));
        return false;
    }
    if (!handedOver && !lends)
    {
        if (uniqueFieldRead)
        {
            if (RejectConsumeOfBorrowedByValueParamField(compiler, source, errCtx)
                || RejectJoinedSourceIntoUniqueField(compiler, source, errCtx))
                return false;
            EmitImplicitUniqueFieldMove(source, value, nullptr, std::string(), errCtx);
        }
        else
        {
            if (source.CallerName.empty() || !llvm::isa<llvm::AllocaInst>(source.Storage)) return true;
            if (RejectImplicitConsumeOfOutlivingOwner(compiler, source, false, errCtx)) return false;
            compiler->builder->CreateStore(llvm::Constant::getNullValue(value->getType()), source.Storage);
            compiler->MarkVariableMoved(source.CallerName);
        }
    }
    unsigned slot = 0;
    const auto& fields = compiler->GetDataStructure(type).StructFields;
    while (slot < fields.size() && fields[slot].VariableName != "_p") ++slot;
    if (slot == fields.size()) return true;
    value = compiler->builder->CreateExtractValue(value, slot);
    LLVMBackend::NamedVariable object;
    object.Primary = value;
    object.BaseType = value->getType();
    object.TypeAndValue.TypeName = held;
    object.TypeAndValue.IsInterface = heldInterface;
    object.TypeAndValue.Pointer = !heldInterface;
    object.TypeAndValue.IsMove = !lends;
    object.IsOwning = !lends;
    object.IsBorrowed = lends;
    if (!lends) compiler->RegisterMovedOutPtrValue(value);
    source = std::move(object);
    return true;
}

bool MainListener::EmitOneFieldInit(
        llvm::Value* structPtr,
        const LLVMBackend::StructData& sd,
        const std::string& typeName,
        const std::string& fieldName,
        LLVMBackend::NamedVariable& rightNV,
        const LLVMBackend::OwnedTempMark& ownedTempMark,
        antlr4::ParserRuleContext* errCtx,
        bool destinationIsFresh,
        bool deferForeignReplacementDrop) {
        auto* compiler = Compiler(errCtx);
        const std::string displayTypeName = SpellType(*compiler,
            LLVMBackend::TypeAndValue{ .TypeName = typeName });

        int fieldIdx = -1;
        LLVMBackend::DeclTypeAndValue fieldType;
        for (int i = 0; i < (int)sd.StructFields.size(); i++)
        {
            if (sd.StructFields[i].VariableName == fieldName)
            {
                fieldIdx = i;
                fieldType = sd.StructFields[i];
                break;
            }
        }
        if (fieldIdx < 0)
        {
            LogErrorContext(errCtx, std::format("'{}' has no field named '{}'",
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName }), fieldName));
            return false;
        }
        // Plan converting-constructors.md phase 2: a field element `{f = u}` is `{f = T(u)}`.
        LLVMBackend::CxxConvertingCtorResult nativeFieldConversion =
            LLVMBackend::CxxConvertingCtorResult::NotApplicable;
        {
            auto* expr = fieldValueSource_ != nullptr ? fieldValueSource_
                : errCtx != nullptr ? errCtx->getRuleContext<CFlatParser::AssignmentExpressionContext>(0) : nullptr;
            nativeFieldConversion = compiler->ConvertThroughNativeConvertingCtor(rightNV, fieldType,
                /*cxxValueClass*/ true, expr != nullptr ? expr->getText() : std::string());
            // A scalar no constructor takes is refused as at `T t = u;`, never silently dropped.
            llvm::Type* scalarType = rightNV.Primary != nullptr ? rightNV.Primary->getType()
                : rightNV.Storage != nullptr && !rightNV.TypeAndValue.Pointer
                    ? compiler->GetType(rightNV.TypeAndValue) : nullptr;
            auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(rightNV.Primary);
            if (nativeFieldConversion == LLVMBackend::CxxConvertingCtorResult::NotApplicable
                && !fieldType.Pointer && fieldType.ConstArraySize == 0 && scalarType != nullptr
                && (scalarType->isIntegerTy() || scalarType->isFloatingPointTy())
                && (constant == nullptr || !constant->isNullValue())
                && compiler->HasNativeConvertingCtorCandidate(fieldType.TypeName))
            {
                LogErrorContext(errCtx, std::format(
                    "cannot store a single scalar value into {} - a fixed array or struct is not "
                    "assignable from one value. Use '= default' to zero it, a brace list to fill it, "
                    "or assign its elements or fields individually.",
                    LLVMBackend::DescribeAggregateStorageShape(compiler->GetType(fieldType))));
                return false;
            }
        }
        // A pointer no constructor converted would leave its bits in the field. nullptr zeroes a
        // field that starts with no pointer: stored as one it would write past a smaller struct.
        if (nativeFieldConversion == LLVMBackend::CxxConvertingCtorResult::NotApplicable
            && IsNativeStructValueField(fieldType))
        {
            auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(rightNV.Primary);
            LLVMBackend::TypeAndValue source = rightNV.TypeAndValue;
            if (constant != nullptr && compiler->IsStringLiteralConstant(constant))
                source = LLVMBackend::TypeAndValue{ .TypeName = "char", .Pointer = true };
            if (llvm::isa_and_nonnull<llvm::ConstantPointerNull>(constant)
                && !StructStartsWithPointer(fieldType.TypeName, /*orInterface*/ true))
            {
                rightNV = {};
                static_cast<LLVMBackend::TypeAndValue&>(rightNV.TypeAndValue) = fieldType;
                rightNV.BaseType = compiler->GetType(fieldType);
                rightNV.Primary = llvm::Constant::getNullValue(rightNV.BaseType);
            }
            else if (NativeStructFieldRefusesPointer(fieldType, source)
                && !llvm::isa_and_nonnull<llvm::ConstantPointerNull>(constant))
            {
                RefuseNativeStructFieldSource(fieldType, fieldName, source, errCtx);
                return false;
            }
        }
        // A named field initializer copy-initializes the field: an lvalue needs a usable copy ctor.
        if (RejectUnusableFieldCopy(errCtx, rightNV, fieldType, fieldName)) return false;
        compiler->RejectImplicitPointeePointerStore(rightNV, fieldType);
        if ((fieldType.TypeName == "string" || fieldType.TypeName == "string_view")
            && !fieldType.Pointer
            && RejectStackCharBufferEscape(rightNV, errCtx))
            return false;
        const bool fieldNeedsClangMovePick = compiler->CxxMovePickNeedsClang(fieldType.TypeName);
        const bool isForeignCxxField = !fieldType.Pointer && !fieldType.ElemPointer
            && !fieldType.IsArrayView && fieldType.ConstArraySize == 0
            && (compiler->IsForeignNontrivialCxxClass(fieldType.TypeName)
                || fieldNeedsClangMovePick);
        const bool movePrvalueSubobject = destinationIsFresh
            && rightNV.IsRvalue && !rightNV.IsExplicitMove
            && rightNV.Storage != nullptr && !fieldType.Pointer && !fieldType.ElemPointer
            && !fieldType.IsArrayView && fieldType.ConstArraySize == 0
            && compiler->ResolveTypeAlias(rightNV.TypeAndValue.TypeName)
                == compiler->ResolveTypeAlias(fieldType.TypeName)
            && compiler->IsLoweredCFlatOnlyStruct(fieldType.TypeName)
            && compiler->IsFieldOfOwnedStructTemp(rightNV.Storage, rightNV.Primary);
        llvm::Value* loweredFieldTemp = nullptr;
        if (!destinationIsFresh && compiler->IsLoweredCFlatOnlyStruct(fieldType.TypeName)
            && !rightNV.TypeAndValue.Pointer && rightNV.Primary != nullptr)
        {
            loweredFieldTemp = compiler->LoweredSretTempOf(
                rightNV.Primary, compiler->GetType(rightNV.TypeAndValue));
            if (loweredFieldTemp != nullptr
                && !compiler->IsOwnedStructTempSince(ownedTempMark, loweredFieldTemp))
                compiler->RegisterOwnedStructTemp(loweredFieldTemp, fieldType.TypeName);
        }

        // Ahead of every store rule: a single object bound to a VIEW field is not one element of
        // it, and the store below would leave the slot pointing at something that is not an array.
        if (RejectValueIntoArrayViewField(rightNV, fieldType, displayTypeName, fieldName, errCtx))
            return false;
        // A const C++ object's address into a mutable record pointer field (clang refuses).
        RejectConstRecordPointeeStore(errCtx, fieldType, rightNV, "field", fieldName);

        RejectRawHeapArrayIntoUniqueField(rightNV, fieldType, fieldName, errCtx);
        // `H h = { .p = px }`: brace twin of the `h.p = px;` borrow door (landed per declaration).
        if (fieldType.Pointer && !fieldType.IsArrayView && fieldType.ConstArraySize == 0
            && compiler->StoredValueMayBorrowAddress(rightNV))
            compiler->NoteBraceSlotBorrow(structPtr, fieldName);

        // Brace leg of the code-value store gate. This is a SEPARATE lowering path from the `=`
        // assignment site, so `h.p = w` being rejected says nothing about `Holder h = { p = w }`.
        RejectCodeValueIntoDataSlot(errCtx, rightNV, fieldType, "brace-initialize",
                                    std::format("field '{}.{}' of", displayTypeName, fieldName));

        // Brace initialization is a separate field-store path from `field = value`.
        // An alias string from a temporary must not escape through either spelling.
        // A string taken from a TEMPORARY binds by IMPLICIT COPY here as at the `=` twin (the copy
        // itself needs the loaded value, so it is emitted just after LoadNamedVariable below); only
        // a NAMED `alias` string local - a borrow the user spelled - stays rejected. The
        // FromOwningTempField leg is the brace sibling of the `=` temp-FIELD store, which used to
        // slip through here entirely and store a borrowed view into the fresh field.
        bool braceStringTempCopy = false;
        if (fieldType.TypeName == "string" && !fieldType.Pointer && !fieldType.IsAlias
            && !rightNV.TypeAndValue.IsMove
            && !rightNV.MovableTempField
            && (rightNV.TypeAndValue.IsAlias
                || (rightNV.FromOwningTempField && rightNV.TypeAndValue.TypeName == "string")))
        {
            const bool namedAliasLocal = IsNamedAliasStringBorrow(rightNV)
                && !rightNV.FromOwningTempField;
            if (namedAliasLocal)
                // Same template as the `=` twin, so the two spellings share one localized message.
                LogErrorContext(errCtx, std::format(
                    "cannot store {} into a longer-lived location; "
                    "its buffer is owned elsewhere and would be freed out from under the field. "
                    "Use '.copy()' for an independent copy.", "an 'alias' string local"));
            else
                braceStringTempCopy = true;
        }

        // Brace leg of the `=` path's owning-temp-FIELD rules (MainListener_Expressions ~2557).
        // An owning VALUE field read off a temporary has its buffer owned by that temporary, so a
        // second owner double-frees (a MOVE temp transfers instead - handled just below; a
        // `string` binds by implicit copy - handled just above).
        if (!braceStringTempCopy && rightNV.FromOwningTempField && !rightNV.MovableTempField
            && !rightNV.TypeAndValue.Pointer && !rightNV.TypeAndValue.IsMove
            && rightNV.TypeAndValue.TypeName != "string"
            && compiler->IsOwningValueType(rightNV.TypeAndValue.TypeName)
            && compiler->IsOwningValueType(fieldType.TypeName))
        {
            // Same wording as the `=` twin, so the two spellings share one localized message.
            LogErrorContext(errCtx, std::format(
                "cannot store '{}.{}' taken from a temporary into a longer-lived location; its buffer "
                "is owned elsewhere and would double-free. Use '.copy()' for an independent copy, or "
                "bind the whole call result to a local first and assign from that.",
                SpellType(*compiler, LLVMBackend::TypeAndValue{
                    .TypeName = rightNV.OwningStructName }), rightNV.FieldName));
            return false;
        }

        // Brace leg of the `=` path's implied move out of a MOVE temp's owning field. The temp's
        // own destructor still runs at end of statement, so the source field must be zeroed or the
        // one buffer is freed twice. Only the source is nulled - brace-init builds a FRESH slot.
        bool braceMoveTempField = rightNV.MovableTempField
            && !rightNV.TypeAndValue.Pointer && !rightNV.TypeAndValue.IsMove
            && rightNV.RarePtrs.get().MoveTempStructType != nullptr && rightNV.RarePtrs.get().MoveTempStructAlloca != nullptr
            && rightNV.TypeAndValue.TypeName != "string"
            && compiler->IsOwningValueType(rightNV.TypeAndValue.TypeName)
            && compiler->IsOwningValueType(fieldType.TypeName);

        // `unique` field initialized here: this is a second field-store path, so it needs the same
        // two source rejections the `=` path applies (Trap A, and field-to-field). No reassign-free
        // is needed - both callers construct a fresh slot, so there is no old pointee to release.
        // The two borrow legs use the same owning-slot predicate as the `=` path, so a field made
        // owning by generic substitution (`Box<unique Item*>::t`) is seen by both store paths.
        if (IsOwningUniqueField(fieldType))
        {
            std::string fieldDesc = std::format("unique field '{}.{}'", displayTypeName, fieldName);
            if (rightNV.IsBorrowed && !rightNV.TypeAndValue.IsMove)
                RejectBorrowIntoUniqueField(rightNV, fieldDesc, errCtx);
            // A '?:' join carries no IsBorrowed, so the ledger is the only surviving provenance;
            // same reject as the `=` path, keeping the two field-store paths in lockstep.
            std::string braceBorrowMoveOrigin;
            if (!rightNV.TypeAndValue.IsMove
                && compiler->IsMovedBorrowedPtrValue(rightNV.Primary, &braceBorrowMoveOrigin))
            {
                LLVMBackend::NamedVariable borrowSrc = {};
                borrowSrc.CallerName     = braceBorrowMoveOrigin;
                borrowSrc.BorrowedOrigin = braceBorrowMoveOrigin;
                RejectBorrowIntoUniqueField(borrowSrc, fieldDesc, errCtx);
            }
        }
        // Source and destination gates kept in lockstep with the `=` path: a generic-substituted
        // NAMED-LOCAL source, a source read off an owning temporary, and a fat-interface slot.
        bool braceSrcIsUniqueFieldRead = IsUniqueFieldRead(rightNV) || IsUniqueTempFieldRead(rightNV);
        // `fieldType.Pointer` stands in for the `=` path's isPointerTy() test on the stored value:
        // IsOwningUniquePointerField answers TRUE for any written `unique`, fat interface included.
        bool braceDestOwnsPointee = IsOwningUniquePointerField(fieldType) && fieldType.Pointer;
        bool braceDestOwnsValue = IsOwningUniqueField(fieldType)
            && !fieldType.Pointer && !fieldType.IsInterface;
        // A TEMPORARY's `unique` field has no addressable slot to null, so it stays a reject here
        // too; a real field source takes the implicit move applied just after the load below.
        if ((braceDestOwnsPointee || braceDestOwnsValue) && IsUniqueTempFieldRead(rightNV))
            RejectUniqueTempFieldToField(
                rightNV, std::format("unique field '{}.{}'", displayTypeName, fieldName), errCtx);
        // Belt-and-braces: the source gates above all throw, so this leg runs only for the
        // cast/join spellings that reach an owning destination with every declared fact stripped.
        bool braceSrcGateFired = braceSrcIsUniqueFieldRead
            && (braceDestOwnsPointee || braceDestOwnsValue
                || IsOwningUniqueInterfaceField(fieldType));
        if (!braceSrcGateFired)
        {
            bool braceDestOwns = braceDestOwnsPointee || braceDestOwnsValue
                || IsOwningUniqueInterfaceField(fieldType);
            // A brace temporary passed as a call argument dies with the statement, like its field.
            GuardOwningTempUniqueFieldEscape(
                rightNV, std::format("{}field '{}.{}'", braceDestOwns ? "unique " : "",
                                     displayTypeName, fieldName), errCtx,
                /*storeSite*/ !inCallArgument_);
        }

        if (rightNV.IsBonded || rightNV.ContainsBondedClosure || compiler->lastCallIsBonded)
        {
            const auto& bondedSources = rightNV.IsBonded
                ? rightNV.RareFields.get().BondedSources : compiler->lastCallBondedSources;
            // The holder is the BRACE DESTINATION (recovered from structPtr), never the
            // source's own field path - passing rightNV re-marks the source holder instead.
            LLVMBackend::NamedVariable braceDestination{};
            if (rightNV.ContainsBondedClosure
                || !AllowBondedClosureFieldStore(compiler, braceDestination, structPtr,
                                                  bondedSources, errCtx))
                LogErrorContext(errCtx,
                    "bonded value cannot be stored in a struct field or through a pointer - bond lifetime would be untrackable"
                    + compiler->BondedCopyHint(bondedSources));
        }

        // A generic instance named as a value has no Primary until a slot binds it, so the load below
        // would return null. Instantiate it here; function-slot fields already bound it in the caller.
        const bool functionSlotField = fieldType.IsFunctionPointer
            || !fieldType.Rare.get().FuncPtrReturnTypeName.empty()
            || compiler->GetEncodedClosureType(fieldType.TypeName) != nullptr
            || compiler->StdFunctionClosureSignature(fieldType.TypeName) != nullptr;
        auto* braceValueExpr = fieldValueSource_ != nullptr ? fieldValueSource_
            : errCtx != nullptr ? errCtx->getRuleContext<CFlatParser::AssignmentExpressionContext>(0) : nullptr;
        antlr4::ParserRuleContext* braceValueSite = braceValueExpr != nullptr
            ? static_cast<antlr4::ParserRuleContext*>(braceValueExpr) : errCtx;
        if (rightNV.GenericFunctionValue && rightNV.Primary == nullptr && !rightNV.CallerName.empty()
            && !functionSlotField)
        {
            rightNV.Primary = compiler->GetFunctionForFuncPtr(rightNV.CallerName, -1, nullptr,
                nullptr, /*compareReturnOwnership*/ true);
            if (rightNV.Primary == nullptr)
            {
                LogErrorContext(braceValueSite, GenericFunctionScalarValueDiagnostic(compiler, rightNV.CallerName));
                return false;
            }
        }

        llvm::Value* val = LoadNamedVariable(rightNV);
        if (!val) return false;

        // A constructor's `field(name)` moves an owning local or parameter, as `field = name` does.
        // A brace `{ field = name }` takes the same move (the `=` path's coreUniqueFieldMove arm).
        if (rightNV.FieldName.empty() && !rightNV.CallerName.empty()
            && llvm::isa_and_nonnull<llvm::AllocaInst>(rightNV.Storage))
        {
            const bool uniquePointer = rightNV.TypeAndValue.IsUnique && val->getType()->isPointerTy()
                && IsOwningUniqueField(fieldType);
            const bool uniqueValue = val->getType()->isStructTy() && !rightNV.TypeAndValue.Pointer
                && compiler->IsCoreUniqueType(rightNV.TypeAndValue.TypeName)
                && compiler->ResolveTypeAlias(rightNV.TypeAndValue.TypeName)
                    == compiler->ResolveTypeAlias(fieldType.TypeName);
            if (uniquePointer || uniqueValue)
            {
                // A ctor argument keeps its own flag; a brace source's explicit `move` is the consume.
                const bool srcMoved = errCtx != ctorFieldArgument_ && rightNV.TypeAndValue.IsMove;
                if (RejectImplicitConsumeOfOutlivingOwner(compiler, rightNV, srcMoved, errCtx))
                    return false;
                compiler->builder->CreateStore(llvm::Constant::getNullValue(val->getType()), rightNV.Storage);
                compiler->MarkVariableMoved(rightNV.CallerName);
                rightNV.TypeAndValue.IsMove = true;
                rightNV.Storage = nullptr;
            }
        }

        const bool uniqueInterfaceField = !fieldType.Pointer && compiler->IsCoreUniqueType(fieldType.TypeName)
            && compiler->IsInterfaceType(MangledGenericArgument(*compiler, fieldType.TypeName));
        const bool joinArm = fieldValueSource_ != nullptr && errCtx != nullptr
            && fieldValueSource_ != errCtx->getRuleContext<CFlatParser::AssignmentExpressionContext>(0);
        if (!UnwrapUniqueForInterfaceField(rightNV, val, fieldType, joinArm, uniqueInterfaceField,
                braceSrcIsUniqueFieldRead, errCtx))
            return false;
        // A join arm is judged as the `=` path judges its source: a borrowed interface parameter
        // (moved or not) and a stack address own nothing.
        if (joinArm && uniqueInterfaceField && errCtx != ctorFieldArgument_
            && val->getType() == compiler->GetFatPtrType() && !rightNV.CallerName.empty()
            && rightNV.FieldName.empty() && !rightNV.IsElementAccess)
            if (const auto* param = compiler->FindLiveNamedVariable(rightNV.CallerName);
                param != nullptr && compiler->IsFunctionParameterStorage(param->Storage)
                && !param->TypeAndValue.IsMove && !param->TypeAndValue.IsUnique && !param->IsOwning)
            {
                LogErrorContext(errCtx, std::format(
                    "cannot assign a borrowed value to unique interface field '{}' - the source "
                    "still owns it (or is a stack value); assign 'new', a 'move' expression, a "
                    "move-returning call, or 'nullptr'", std::format("{}.{}", displayTypeName, fieldName)));
                return false;
            }
        if (joinArm && !fieldType.Pointer && val->getType()->isPointerTy()
            && compiler->IsCoreUniqueType(fieldType.TypeName) && LLVMBackend::IsProvableNonHeapAddress(val))
        {
            RejectNonHeapAddressIntoUnique(
                std::format("unique field '{}.{}'", displayTypeName, fieldName), errCtx);
            return false;
        }
        // `c ? find() : q` into a `unique T*` field adopts the raw result, as `h.f = find()` does; into a
        // unique interface field only beside an interface or unique arm.
        if (joinArm && !fieldType.Pointer && llvm::isa<llvm::CallBase>(val) && val->getType()->isPointerTy()
            && compiler->IsCoreUniqueType(fieldType.TypeName) && (!uniqueInterfaceField || fieldJoinMixesShapes_)
            && !rightNV.IsBorrowed && !rightNV.IsAliasBorrow && !rightNV.TypeAndValue.IsAlias)
            compiler->RegisterMovedOutPtrValue(val);

        // R5: `{ f = new T() }` into a `unique T*` field on a C++ class (std::unique_ptr<T>).
        if (!fieldType.Pointer && val->getType()->isPointerTy())
        {
            auto adoptSource = rightNV;
            adoptSource.Primary = val;
            if (auto* adopted = compiler->AdoptRawPointerAsCxxUniquePtrValue(
                    fieldType.TypeName, adoptSource,
                    std::format("field '{}.{}'", displayTypeName, fieldName)))
            {
                val = adopted;
                // The slot store below now sees the adopted class value, not the raw pointer.
                rightNV.TypeAndValue = LLVMBackend::TypeAndValue{ .TypeName = fieldType.TypeName };
                rightNV.Storage = nullptr;
                rightNV.Primary = adopted;
            }
        }

        if (!fieldType.Pointer && compiler->IsCoreUniqueType(fieldType.TypeName)
            && RejectFieldAllocAlignMismatch(
                fieldType, fieldType.AllocAlignValue, rightNV, val,
                std::format("field '{}.{}'", displayTypeName, fieldName), errCtx))
            return false;

        if ((val->getType()->isPointerTy()
                || (val->getType() == compiler->GetFatPtrType()
                    && compiler->IsCoreUniqueType(fieldType.TypeName)
                    && compiler->IsInterfaceType(MangledGenericArgument(
                        *compiler, fieldType.TypeName))))
            && !fieldType.Pointer
            && compiler->IsCoreUniqueType(fieldType.TypeName))
        {
            auto ctorArg = rightNV;
            ctorArg.Primary = val;
            ctorArg.BaseType = val->getType();
            val = compiler->AdjustCxxPointerForUniqueAdoption(
                ctorArg, fieldType, val,
                std::format("field '{}.{}'", displayTypeName, fieldName));
            ctorArg.Primary = val;
            ctorArg.BaseType = val->getType();
            // An interface value of another interface takes the field interface's vtable first.
            if (uniqueInterfaceField && val->getType() == compiler->GetFatPtrType())
                ctorArg.Primary = val = compiler->ReboxInterfaceIfNeeded(val,
                    compiler->ResolveFatInterfaceSrcName(val, rightNV.TypeAndValue.IsInterface
                        ? rightNV.TypeAndValue.TypeName : std::string()),
                    MangledGenericArgument(*compiler, fieldType.TypeName));
            ShapeCoreUniqueCtorArg(compiler, ctorArg, fieldType.TypeName, val);
            ctorArg.IsOwning = ctorArg.IsOwning || compiler->lastOwningResult
                || compiler->lastCallReturnsOwned || compiler->IsOwnedNewTemp(val)
                || compiler->IsOwningPtrTempValue(val) || compiler->IsMovedOutPtrValue(val);
            // An interface local nothing frees at scope exit (`IA i = new G()`) keeps its value beside the
            // new owner, as in the `=` path's join; one that is freed there is nulled by the call.
            if (joinArm && val->getType() == compiler->GetFatPtrType() && rightNV.TypeAndValue.IsInterface
                && rightNV.FieldName.empty() && !rightNV.IsElementAccess && !rightNV.CallerName.empty()
                && !rightNV.IsExplicitMove && !compiler->IsOwningInterfaceValue(rightNV))
            {
                ctorArg.Storage = nullptr;
                ctorArg.CallerName.clear();
            }
            val = compiler->CreateCoreUniqueFromRawPointerCall(ctorArg, fieldType);
            compiler->ConsumeOwnedNewTemp(rightNV.Primary);
            compiler->lastOwningResult = false;
            compiler->lastCallReturnsOwned = false;
        }

        if (RejectImplicitPrimitiveToPointer(
                errCtx, fieldType, rightNV, val, "brace-initialize",
                std::format("field '{}.{}'", displayTypeName, fieldName)))
            return false;
        if (RejectImplicitPointerToNumber(
                errCtx, fieldType, rightNV, val, "brace-initialize",
                std::format("field '{}.{}'", displayTypeName, fieldName)))
            return false;
        if (RejectConstDiscardingConversion(errCtx, rightNV, val, fieldType))
            return false;

        // `{ f = cppRefCall() }` binds the referent and `{ f = derivedPtr }` shifts to the base
        // subobject: the brace twin of the declaration-initializer and `=` legs.
        {
            const std::string braceDest = std::format("field '{}.{}'", displayTypeName, fieldName);
            if (val != nullptr && val->getType()->isStructTy())
                if (auto* refAddr = compiler->CxxReferenceResultAsPointer(
                        fieldType, rightNV, braceDest))
                    val = refAddr;
            if (val != nullptr)
                val = compiler->AdjustCxxPointerForStore(
                    fieldType, rightNV.TypeAndValue, val, braceDest);
        }
        // A class value into a scalar or pointer field converts through its implicit conversion
        // operator, as `=` and a declaration do; else its bytes landed raw on the field.
        // The operator's result judged here (clang); the scalar check below must not re-judge it with the
        // class source's own signedness.
        bool classSourceChecked = false;
        if (val != nullptr && val->getType()->isStructTy() && fieldType.ConstArraySize == 0)
            if (auto* fieldLLVMType = compiler->GetType(fieldType);
                fieldLLVMType != nullptr && (fieldLLVMType->isIntegerTy()
                    || fieldLLVMType->isFloatingPointTy() || fieldLLVMType->isPointerTy()))
            {
                LLVMBackend::TypeAndValue intermediate;
                if (auto* converted = compiler->ConvertViaImplicitConversionOperator(val, fieldType, &rightNV,
                                                                                     &intermediate))
                {
                    // A class source is never a constant: the operator's result must fit the field (clang).
                    // A C++ field takes the full scalar rule; a CFlat struct keeps its integer-only check.
                    const bool cxxField = compiler->IsCxxRecord(typeName);
                    if ((cxxField ? (fieldLLVMType->isIntegerTy() || fieldLLVMType->isFloatingPointTy())
                                  : fieldLLVMType->isIntegerTy())
                        && compiler->GetType(intermediate) != nullptr)
                    {
                        LLVMBackend::NamedVariable result;
                        result.TypeAndValue = intermediate;
                        result.Primary = llvm::UndefValue::get(compiler->GetType(intermediate));
                        LLVMBackend::CxxBraceArgument resultBrace;
                        resultBrace.elements.push_back(result);
                        std::string narrowingError;
                        if (!compiler->CheckCxxBraceNarrowing(resultBrace,
                                cxxField ? CxxNarrowingFieldSpelling(fieldType) : fieldType.TypeName,
                                std::format("{}.{}", displayTypeName, fieldName), "field", narrowingError,
                                /*boolElement*/ cxxField))
                        {
                            LogErrorContext(braceValueSite, narrowingError);
                            return false;
                        }
                    }
                    classSourceChecked = true;
                    val = converted;
                }
                else if (auto* st = llvm::cast<llvm::StructType>(val->getType());
                         st->hasName() && compiler->IsCxxRecord(st->getName().str())
                         && !fieldType.IsInterface && !fieldType.IsFunctionPointer)
                {
                    LogErrorContext(errCtx, std::format(
                        "cannot brace-initialize field '{}.{}' of type '{}' with a value of C++ class '{}': "
                        "no implicit conversion applies",
                        displayTypeName, fieldName, SpellType(*compiler, fieldType),
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = st->getName().str() })));
                    return false;
                }
                else if (auto* st = llvm::dyn_cast<llvm::StructType>(val->getType());
                         st != nullptr && st->hasName()
                         && compiler->IsDataStructure(st->getName().str())
                         && !compiler->IsCxxRecord(st->getName().str())
                         && !fieldType.Pointer && !fieldType.ElemPointer
                         && !fieldType.IsInterface && !fieldType.IsFunctionPointer
                         && (fieldLLVMType->isIntegerTy() || fieldLLVMType->isFloatingPointTy()))
                {
                    LogErrorContext(errCtx, std::format(
                        "cannot brace-initialize scalar field '{}.{}' of type '{}' with CFlat aggregate '{}'",
                        displayTypeName, fieldName, SpellType(*compiler, fieldType), st->getName().str()));
                    return false;
                }
            }

        // A string LITERAL is a 'const char*', never a 'T*' - the brace leg of the same gate the
        // declarator and `=` paths apply, so no spelling can seed a struct pointer with characters.
        if (RejectStringLiteralIntoStructPointer(
                errCtx, fieldType, val, std::format("field '{}.{}'", displayTypeName, fieldName)))
            return false;

        // The implicit copy decided above. Emitted here because the deep copy needs the LOADED
        // {ptr,len,owned} aggregate; it also retires rightNV's borrow facts, so the alias/owning
        // rejects further down see an ordinary owned string temp.
        if (braceStringTempCopy)
            AdoptImplicitStringTempCopy(rightNV, val, errCtx);

        // The implied move decided above; emitted here because zeroing needs the loaded value's
        // type, and it must land after the read so the copy still sees the live buffer.
        if (braceMoveTempField && val->getType()->isStructTy())
            compiler->ClearMovableTempField(rightNV.RarePtrs.get().MoveTempStructType,
                rightNV.RarePtrs.get().MoveTempStructAlloca, rightNV.RarePtrs.get().MoveTempFieldIndex, val->getType(),
                rightNV.TernaryTempAlreadyRegistered);

        // The brace-init leg of the 2026-08-10 implicit-move ruling, kept in lockstep with the `=`
        // path. The destination slot is freshly constructed here, so only the source is nulled.
        if (braceSrcIsUniqueFieldRead && !IsUniqueTempFieldRead(rightNV)
            && (braceDestOwnsPointee || braceDestOwnsValue
                || IsOwningUniqueInterfaceField(fieldType)))
        {
            // Same borrowed-by-value-parameter reject the `=` path applies: nulling the callee's
            // copy leaves the caller's struct still freeing the pointee (double free).
            if (RejectConsumeOfBorrowedByValueParamField(compiler, rightNV, errCtx))
                return false;
            if (RejectJoinedSourceIntoUniqueField(compiler, rightNV, errCtx))
                return false;
            if (RejectImplicitUniqueFieldConsumeOfGlobalRoot(compiler, rightNV, structPtr, errCtx))
                return false;
            EmitImplicitUniqueFieldMove(rightNV, val, nullptr, std::string(), errCtx);
        }

        // Same provable stack-address reject the `=` path applies, with the same scalar-pointer
        // shape gate; `&local` carries no borrow provenance for the legs above to see.
        if (IsOwningUniqueField(fieldType)
            && ((fieldType.Pointer && fieldType.ConstArraySize == 0 && !fieldType.IsInterface)
                || braceDestOwnsValue)
            && LLVMBackend::IsProvableNonHeapAddress(val))
            RejectNonHeapAddressIntoUnique(
                std::format("unique field '{}.{}'", displayTypeName, fieldName), errCtx);

        // Same allocation-alignment agreement the `=` path demands: this store reaches the very
        // same synthesized free site, so a mismatch here corrupts the heap identically.
        RejectFieldAllocAlignMismatch(
            fieldType, fieldType.AllocAlignValue, rightNV, val,
            std::format("field '{}.{}'", displayTypeName, fieldName), errCtx);

        /*
         * The `=` path's three remaining ownership rules for a field store, applied here in its
         * order. A closure is clone-safe and takes the auto-clone; it must NOT reach the rejects
         * (the `=` path returns early instead, and the owning-value reject would otherwise fire on
         * a `__closure_fat_ptr`, which has a full destructor). No reassign-free accompanies the
         * clone: both callers construct a FRESH slot, so there is no old env to release.
         */
        bool isClosureVal = (val->getType() == compiler->GetClosureFatPtrType());
        if (isClosureVal)
            val = CloneClosureFromNamedSource(rightNV, val, errCtx);
        else
        {
            if (RejectNonOwningStructJoinStore(val, fieldType.TypeName, "a struct field", errCtx))
                return false;
            if (RejectAliasStoreIntoField(rightNV, val, errCtx)) return false;
            // Brace-init always targets a FRESH slot, so a self-assign is impossible here. There is no
            // second copy path in brace-init, so the copied flag is unused.
            bool braceCopied = false;
            // A global or static member source has no CallerName, so the copy-or-refuse rule below
            // skipped it: copy where `T x = g;` copies, else refuse the implicit consume.
            // A raw pointer field only borrows, so it is not a consume.
            LLVMBackend::NamedVariable globalSource;
            const LLVMBackend::NamedVariable* storeSource = &rightNV;
            if (!braceSrcGateFired && !fieldType.Pointer && !fieldType.IsAlias && !isForeignCxxField
                && rightNV.Storage != nullptr && rightNV.CallerName.empty()
                && !rightNV.TypeAndValue.Pointer && !rightNV.TypeAndValue.IsMove && val->getType()->isStructTy()
                && rightNV.TypeAndValue.TypeName != "string")
                if (const std::string consume = compiler->ImplicitOutlivingOwnerConsumeError(
                        rightNV, false, false, /*renamedGlobals*/ true);
                    !consume.empty() && compiler->GetOrCreateFullDestructor(rightNV.TypeAndValue.TypeName) != nullptr)
                {
                    if (!compiler->IsCopyableType(rightNV.TypeAndValue.TypeName))
                    {
                        LogErrorContext(errCtx, consume);
                        return false;
                    }
                    globalSource = rightNV;
                    globalSource.CallerName = rightNV.Storage->stripInBoundsOffsets()->getName().str();
                    storeSource = &globalSource;
                }
            if (!isForeignCxxField && !movePrvalueSubobject
                && RejectOwningValueCopyIntoField(*storeSource, val, false, braceCopied, errCtx))
                return false;
        }

        // Coerce char* string literals to the string struct type
        if (fieldType.TypeName == "string" && !fieldType.Pointer
            && val->getType() == cflat_llvm::PointerTo(compiler->builder->getInt8Ty()))
        {
            auto* c = llvm::dyn_cast<llvm::Constant>(val);
            if ((c && compiler->IsStringLiteralConstant(c)) || compiler->IsStringLiteralOffset(val))
                val = compiler->WrapStringLiteralAsString(val);
            else if (!compiler->VisibleOperatorCandidates("operator string", "char").empty())
            {
                LLVMBackend::NamedVariable argNV;
                argNV.Primary = val;
                argNV.BaseType = val->getType();
                val = compiler->CreateOverloadedConversionOperatorCall(
                    "operator string", { argNV }, "char");
            }
        }
        // A string-STRUCT source stored into an owning string field: deep-copy so the
        // field owns an INDEPENDENT buffer. A plain store would alias the source's
        // buffer, which BOTH the field destructor AND the source's owner would free
        // (double-free). Mirrors the param-to-field deep-copy the factory constructors
        // rely on (e.g. text(string s) { t.text = s; }). copy() leaves the source
        // intact; the copy result is owned by the field, so it is dropped from the
        // owned-string temp-flush list below.
        // A string source that ALREADY hands us sole ownership of its buffer is transferred, not
        // copied - exactly as the `=` path does. Two shapes qualify: a `move`d source (Storage is
        // nulled below via the shared helper) and a transferred owned temp (Storage == nullptr with
        // the owning flag - a `move`d local whose storage ParseMoveExpression already zeroed, or an
        // operator+/copy() result). Deep-copying either would orphan the one buffer (a leak): the
        // moved-from source is already suppressed, so nothing else frees the original. A plain owned
        // string LOCAL (Storage != nullptr, not a move) still deep-copies - it keeps its buffer, so
        // the field needs an independent one (the known-benign divergence from the `=` path).
        else if (fieldType.TypeName == "string" && !fieldType.Pointer
                 && val->getType()->isStructTy()
                 && !(rightNV.TypeAndValue.IsMove
                      || (rightNV.Storage == nullptr && rightNV.IsOwningString))
                 && compiler->GetFunction("copy"))
        {
            LLVMBackend::NamedVariable srcNV;
            srcNV.Primary = val;
            srcNV.BaseType = val->getType();
            srcNV.TypeAndValue.TypeName = "string";
            // A call result may own its buffer (runtime flag): free the original once it is copied.
            if (rightNV.Storage == nullptr && compiler->IsProducedStringCallResult(val))
                compiler->RegisterOwnedStringTemp(val);
            if (auto* copied = compiler->CreateOverloadedFunctionCall("copy", { srcNV }))
                val = copied;
        }
        // Box a thin concrete source, or re-box an already-fat one to the FIELD's interface exactly
        // as the `=` path does. Without the rebox the field keeps the SOURCE's vtable and its slot 0
        // answers the field interface's method 0 - a silently wrong call, no crash, no error.
        // A VIEW destination is excluded exactly as at the sibling call / assignment doors: an
        // 'IA[]' slot is thin, so boxing here would store 16 bytes into 8.
        else if (fieldType.IsInterface && !fieldType.IsArrayView)
        {
            // A whole `unique C*[N]` names no single C.
            if (RejectOwnerArrayInterfaceUpcast(errCtx, rightNV, fieldType.TypeName)) return false;
            val = CoerceInitValueToInterface(rightNV, val, fieldType.TypeName, errCtx);
        }
        // Closure destination, spelled OR generic-substituted: the same two conversions the `=`
        // path applies. Without them a fat lambda literal lands in a thin slot and fails the verifier.
        else if (!fieldType.Pointer && fieldType.ConstArraySize == 0)
        {
            const LLVMBackend::TypeAndValue* clo = fieldType.IsFunctionPointer
                ? static_cast<const LLVMBackend::TypeAndValue*>(&fieldType)
                : compiler->GetEncodedClosureType(fieldType.TypeName);
            if (clo != nullptr)
                compiler->RejectLiteralZeroFunctionSlot(val, rightNV);
            if (clo != nullptr && clo->IsThinFnPtr()
                && val->getType() == compiler->GetClosureFatPtrType())
            {
                compiler->UnregisterOwnedClosureTemp(val);
                if (compiler->ClosureIsStaticallyNonCapturing(val))
                    val = compiler->CoerceClosureFatToThin(val, *clo);
                else
                {
                    LogErrorContext(errCtx, compiler->DescribeCapturingClosureToThin(rightNV.RareFields.get().LambdaCaptureNames));
                    val = llvm::UndefValue::get(compiler->BuildThinFnPtrType(*clo));
                }
            }
            else if (clo != nullptr && !clo->IsThinFnPtr()
                     && !val->getType()->isStructTy() && val->getType()->isPointerTy())
                // Brace-init knows the INSTANTIATION name, which is mangled; render it as source
                // the user could write, or hand back the raw name when it cannot be rendered.
                val = compiler->WidenToClosureFatChecked(val, rightNV, {},
                    std::format("'{}.{}'", SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName }), fieldName));
            else if (clo != nullptr && clo->IsThinFnPtr()
                     && !val->getType()->isStructTy() && val->getType()->isPointerTy())
            {
                // The thin sibling of the widen above: brace-init into a thin function<> field
                // (spelled or generic-encoded) fed a raw pointer; a named function takes the field's signature.
                compiler->CheckThinFnPtrAssignProvenance(val, rightNV,
                    std::format("'{}.{}'", SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName }), fieldName));
                val = compiler->BareFunctionToThinValue(val, clo);
            }
        }

        // A struct value no conversion turned into the interface slot is refused as `=` does, never raw bytes.
        if (val != nullptr && val->getType()->isStructTy() && !fieldType.Pointer && !fieldType.IsArrayView
            && fieldType.ConstArraySize == 0
            && (uniqueInterfaceField || (fieldType.IsInterface && !fieldType.IsInterfacePointer)))
            if (auto* slotType = fieldType.IsInterface ? compiler->GetFatPtrType() : compiler->GetType(fieldType);
                val->getType() != slotType)
            {
                compiler->CreateCast(val, slotType);
                return false;
            }

        // A bare function name into a non-function field is refused as at `int n = f;`, never stored.
        // bool is a truth test (exempt). C++ class fields are not exempt: no converting-ctor binding here.
        if (val != nullptr && llvm::isa<llvm::Function>(val) && !functionSlotField)
        {
            auto* valueFieldType = compiler->GetType(fieldType);
            const bool boolField = valueFieldType != nullptr && valueFieldType->isIntegerTy(1)
                && !fieldType.Pointer && fieldType.ConstArraySize == 0;
            // A named function into a data pointer already refuses below with its own message;
            // only the generic instance (instantiated above) needs this gate to refuse it.
            const bool pointerNamed = fieldType.Pointer && !rightNV.GenericFunctionValue;
            if (!boolField && !pointerNamed)
            {
                LogErrorContext(braceValueSite, rightNV.GenericFunctionValue
                    ? GenericFunctionScalarValueDiagnostic(compiler, rightNV.CallerName)
                    : compiler->BareFunctionValueDiagnostic(llvm::cast<llvm::Function>(val)));
                return false;
            }
        }
        // Numeric field brace-init: convert to the field type (a bool source zero-extends / uitofp's
        // like '='); bool fields keep truth-test handling below.
        bool rightIsUnsigned = (val != nullptr && val->getType()->isIntegerTy(1))
            || rightNV.TypeAndValue.IsUnsignedInteger() != -1;
        auto convertBraceScalar = [&](llvm::Value*& scalarValue, llvm::Type* scalarDestType) {
            if (scalarDestType == nullptr
                || (!scalarDestType->isIntegerTy() && !scalarDestType->isFloatingPointTy()))
                return true;

            LLVMBackend::NativeBraceScope braceScope(*compiler);
            if (compiler->IsCxxRecord(typeName) && !classSourceChecked)
            {
                LLVMBackend::CxxBraceArgument fieldBrace;
                fieldBrace.elements.push_back(rightNV);
                fieldBrace.elements.back().Primary = scalarValue;
                llvm::APInt constantValue;
                llvm::ConstantFP* foldedFloat = nullptr;
                auto constantKind = scalarValue->getType()->isFloatingPointTy()
                    ? compiler->EvaluateCxxBraceFloatConstant(
                        scalarValue, rightNV.TypeAndValue, foldedFloat)
                    : compiler->EvaluateCxxBraceConstant(
                        scalarValue, rightNV.TypeAndValue, constantValue);
                if (rightNV.CxxBraceInvalidConstant)
                    constantKind = LLVMBackend::CxxBraceConstantKind::NonConstant;
                if (scalarValue->getType()->isFloatingPointTy() && scalarDestType->isIntegerTy()
                    && constantKind == LLVMBackend::CxxBraceConstantKind::Unfoldable)
                    constantKind = LLVMBackend::CxxBraceConstantKind::NonConstant;
                if (constantKind == LLVMBackend::CxxBraceConstantKind::Known && foldedFloat != nullptr)
                    fieldBrace.elements.back().Primary = foldedFloat;
                if (constantKind == LLVMBackend::CxxBraceConstantKind::Known && !foldedFloat)
                    fieldBrace.elements.back().RarePtrs.mut().CxxConstantValue = llvm::ConstantInt::get(
                        llvm::cast<llvm::IntegerType>(scalarValue->getType()),
                        constantValue.getZExtValue());
                std::string narrowingError;
                if (constantKind != LLVMBackend::CxxBraceConstantKind::Unfoldable
                    && !compiler->CheckCxxBraceNarrowing(fieldBrace,
                        CxxNarrowingFieldSpelling(fieldType),
                        std::format("{}.{}", displayTypeName, fieldName), "field", narrowingError,
                        /*boolElement*/ true))
                {
                    LogErrorContext(braceValueSite, narrowingError);
                    return false;
                }
            }

            compiler->RefuseNarrowingBraceConstant(rightNV.Primary, rightIsUnsigned,
                scalarDestType, fieldType.IsUnsignedInteger() != -1);
            if (scalarDestType != scalarValue->getType() && !scalarDestType->isIntegerTy(1))
                scalarValue = compiler->ConvertScalarToType(scalarValue, scalarDestType,
                    rightIsUnsigned, fieldType.IsUnsignedInteger() != -1);
            return true;
        };
        // A simd value of another shape into a simd field refuses like 's.v = w;' (CreateCast);
        // the raw store reinterpreted the bits and could overrun the field.
        if (val != nullptr && val->getType()->isVectorTy() && !fieldType.Pointer
            && fieldType.ConstArraySize == 0)
        {
            auto* fieldVecType = llvm::dyn_cast_or_null<llvm::FixedVectorType>(compiler->GetType(fieldType));
            if (fieldVecType != nullptr && val->getType() != fieldVecType)
                val = compiler->CreateCast(val, fieldVecType, false, fieldType.IsUnsignedInteger() != -1);
        }
        if (val != nullptr
            && (val->getType()->isIntegerTy() || val->getType()->isFloatingPointTy())
            && !fieldType.Pointer && fieldType.ConstArraySize == 0)
        {
            auto* fieldLLVMType = compiler->GetType(fieldType);
            // A scalar into a simd<T,N> field splats across the lanes exactly like 's.v = x;' -
            // the raw store wrote the scalar's bytes into lane 0 only.
            // A brace list keeps T119: an out-of-range integer constant lane is refused (ruling r2).
            if (auto* fieldVecType = llvm::dyn_cast_or_null<llvm::FixedVectorType>(fieldLLVMType))
            {
                LLVMBackend::NativeBraceScope splatBraceScope(*compiler);
                val = compiler->SplatScalarToVectorType(val, fieldVecType, rightIsUnsigned,
                    fieldType.IsUnsignedInteger() != -1);
            }
            // The range check runs before the same-LLVM-type shortcut: '{ f = (u32)4294967295 }'
            // into an int field has equal types but does not fit.
            if (fieldLLVMType != nullptr
                && (fieldLLVMType->isIntegerTy() || fieldLLVMType->isFloatingPointTy()))
            {
                if (!convertBraceScalar(val, fieldLLVMType)) return false;
            }
        }

        // A 'bool' field brace-init is a truth test like the '=' and cast paths. Upconvert only
        // widens, so without this the source bytes land raw on the one-byte i1 slot.
        if (val != nullptr && !fieldType.Pointer && fieldType.ConstArraySize == 0
            && !val->getType()->isIntegerTy(1)
            && (val->getType()->isIntegerTy() || val->getType()->isFloatingPointTy()
                || val->getType()->isPointerTy()))
        {
            auto* boolFieldType = compiler->GetType(fieldType);
            if (boolFieldType != nullptr && boolFieldType->isIntegerTy(1))
            {
                compiler->RegisterTestedOwner(val);
                val = compiler->CoerceToBoolCondition(val);
            }
        }

        llvm::Value* destination = nullptr;
        if (sd.IsUnion)
        {
            // Union: all fields alias at offset 0. Store through the raw pointer with the explicit field type.
            auto* fieldLLVMType = compiler->GetType(fieldType);
            compiler->CreateAssignment(val, structPtr, rightIsUnsigned, fieldLLVMType);
            destination = structPtr;
        }
        else
        {
            auto* gep = compiler->CreateCxxFieldGEP(sd, structPtr, (unsigned)fieldIdx, fieldName + "_init");
            // The aggregate seed already constructed this field. Release that value before the
            // named override replaces it, matching the ordinary assignment drop-old path.
            const bool dropSeed = !destinationIsFresh && !IsUnionBraceSlot(structPtr);
            const bool deferDropUntilConverted = deferForeignReplacementDrop
                && dropSeed && isForeignCxxField
                && rightNV.TypeAndValue.TypeName != fieldType.TypeName
                && !val->getType()->isStructTy();
            if (movePrvalueSubobject)
            {
                if (!EmitLoweredValueIntoSlot(compiler, fieldType.TypeName, gep, rightNV, val,
                                              errCtx, "into a struct field"))
                    return false;
                destination = gep;
                compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                            gep, fieldType.TypeName);
                return true;
            }
            if (dropSeed && fieldType.IsUnique
                && fieldType.Pointer)
                compiler->EmitUniqueFieldDelete(
                    *compiler->builder, gep,
                    compiler->GetFullDestructorForDelete(fieldType.TypeName), val);
            else if (dropSeed && fieldType.IsFatInterfaceValue()
                && fieldType.IsUnique)
            {
                auto* oldFat = compiler->builder->CreateLoad(compiler->GetFatPtrType(), gep);
                compiler->DeleteInterfaceValue(oldFat, fieldType.TypeName, nullptr);
            }
            else if (dropSeed && !deferDropUntilConverted && !fieldType.Pointer
                     && (fieldType.TypeName == "string"
                         || compiler->IsOwningValueType(fieldType.TypeName))
                     && (val->getType()->isStructTy()
                         || (isForeignCxxField && rightNV.TypeAndValue.TypeName != fieldType.TypeName)))
            {
                // A converting-constructor source (plan converting-constructors.md) is scalar
                // but still replaces the seed object, so the seed is released first too.
                if (auto* dtor = compiler->GetOrCreateFullDestructor(fieldType.TypeName))
                    compiler->EmitReplacementDestructor(dtor, gep, fieldType.TypeName);
            }
            // Every brace site builds a C++ class field (default seed first): a scalar constructs
            // it, `f{v}` for an aggregate, never a raw store into the class storage.
            llvm::Type* scalarArrayElementType = nullptr;
            const bool scalarArrayValue = val->getType()->isIntegerTy()
                || val->getType()->isFloatingPointTy();
            const uint64_t scalarArrayElementCount = scalarArrayValue && !fieldType.Pointer
                && !fieldType.ElemPointer && !fieldType.IsArrayView
                ? compiler->PeelFixedArrayType(compiler->GetType(fieldType), scalarArrayElementType)
                : 0;
            const bool scalarFixedArrayField = scalarArrayElementCount > 0
                && scalarArrayElementType != nullptr;
            const std::string scalarArrayElementName = scalarArrayElementType != nullptr
                    && scalarArrayElementType->isStructTy()
                ? compiler->LlvmTypeToTypeName(scalarArrayElementType) : fieldType.TypeName;
            const bool scalarArrayIsCxxRecord = compiler->IsCxxRecord(scalarArrayElementName);
            const bool scalarCxxClassInit = !fieldType.Pointer && !fieldType.ElemPointer
                && !fieldType.IsArrayView && !scalarFixedArrayField
                && compiler->IsCxxRecord(fieldType.TypeName)
                && (val->getType()->isIntegerTy() || val->getType()->isFloatingPointTy());
            // A brace-elided scalar has no converting constructor, even with a nontrivial member.
            const bool scalarIntoAggregate = scalarCxxClassInit
                && nativeFieldConversion == LLVMBackend::CxxConvertingCtorResult::NotApplicable
                && compiler->IsForeignCxxAggregateClass(fieldType.TypeName);
            // Fixed arrays brace-elide a scalar into element 0; initialize the C++ tail as `{}`.
            if (scalarFixedArrayField && scalarArrayIsCxxRecord
                && compiler->IsForeignCxxAggregateClass(scalarArrayElementName))
            {
                if (!destinationIsFresh && compiler->HasNonTrivialDestructor(scalarArrayElementName))
                    if (auto* dtor = compiler->GetOrCreateFullDestructor(scalarArrayElementName))
                        compiler->EmitReplacementDestructor(dtor, gep, scalarArrayElementName);
                LLVMBackend::NamedVariable source = rightNV;
                source.Primary = val;
                source.BaseType = val->getType();
                source.TypeAndValue.VariableName.clear();
                if (!EmitCxxAggregateScalarInit(scalarArrayElementName, gep, source, val, errCtx))
                    return false;
                if (destinationIsFresh && compiler->HasNonTrivialDestructor(scalarArrayElementName))
                    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                gep, scalarArrayElementName);
                if (destinationIsFresh && scalarArrayElementCount > 1)
                {
                    auto* tailBase = compiler->builder->CreateInBoundsGEP(
                        scalarArrayElementType, gep,
                        { compiler->builder->getInt64(1) }, "arrfill_tail");
                    bool tailBuilt = true;
                    compiler->EmitArrayConstructionWalk(tailBase, scalarArrayElementType,
                        scalarArrayElementCount - 1, scalarArrayElementName,
                        [&](llvm::Value* elementSlot) {
                            if (tailBuilt)
                                tailBuilt = EmitCxxEmptyBraceConstruct(
                                    elementSlot, scalarArrayElementName, errCtx, true);
                        });
                    if (!tailBuilt) return false;
                }
                destination = gep;
                return true;
            }
            if (scalarFixedArrayField && !scalarArrayIsCxxRecord)
            {
                if (scalarArrayElementType->isStructTy())
                {
                    if (!EmitBraceElidedScalar(fieldType, gep, rightNV, val, rightIsUnsigned,
                            std::format("{}.{}", displayTypeName, fieldName), ownedTempMark,
                            errCtx, destinationIsFresh))
                        return false;
                    destination = gep;
                    return true;
                }
                if (scalarArrayElementType->isIntegerTy() || scalarArrayElementType->isFloatingPointTy())
                {
                    if (!convertBraceScalar(val, scalarArrayElementType)) return false;
                    compiler->CreateAssignment(val, gep, rightIsUnsigned, scalarArrayElementType,
                        fieldType.IsUnsignedInteger() != -1);
                    destination = gep;
                    return true;
                }
            }
            auto* fieldLLVMType = compiler->GetType(fieldType);
            if (nativeFieldConversion == LLVMBackend::CxxConvertingCtorResult::NotApplicable
                && !fieldType.Pointer && !fieldType.ElemPointer && !fieldType.IsArrayView
                && fieldType.ConstArraySize == 0 && !compiler->IsCxxRecord(fieldType.TypeName)
                && fieldLLVMType != nullptr && fieldLLVMType->isStructTy()
                && (val->getType()->isIntegerTy() || val->getType()->isFloatingPointTy()))
            {
                if (!EmitBraceElidedScalar(fieldType, gep, rightNV, val, rightIsUnsigned,
                        std::format("{}.{}", displayTypeName, fieldName), ownedTempMark,
                        errCtx, destinationIsFresh))
                    return false;
                destination = gep;
                return true;
            }
            if (isForeignCxxField && !scalarIntoAggregate
                && EmitForeignCxxValueIntoSlot(fieldType, gep, rightNV, val, ownedTempMark,
                                               "into a struct field", errCtx, destinationIsFresh,
                                               deferDropUntilConverted))
            {
                destination = gep;
                if (destinationIsFresh)
                    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                gep, fieldType.TypeName);
                return true;
            }
            if (scalarCxxClassInit
                && nativeFieldConversion == LLVMBackend::CxxConvertingCtorResult::NotApplicable)
            {
                LLVMBackend::NamedVariable source = rightNV;
                source.Primary = val;
                source.BaseType = val->getType();
                source.TypeAndValue.VariableName.clear();
                std::string wrapperName;
                std::string wrapperError;
                if (scalarIntoAggregate)
                {
                    if (deferDropUntilConverted)
                        if (auto* dtor = compiler->GetOrCreateFullDestructor(fieldType.TypeName))
                            compiler->EmitReplacementDestructor(dtor, gep, fieldType.TypeName);
                    if (!EmitCxxAggregateScalarInit(fieldType.TypeName, gep, source, val, errCtx))
                        return false;
                    if (destinationIsFresh)
                        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                    gep, fieldType.TypeName);
                    destination = gep;
                    return true;
                }
                if (!compiler->RequestCxxVariadicConstructor(fieldType.TypeName, { source },
                        wrapperName, wrapperError, /*copyInit*/ true))
                {
                    LogErrorContext(errCtx, std::format(
                        "cannot initialize C++ class '{}' from this expression; {}",
                        compiler->DisplayCxxClassName(fieldType.TypeName),
                        wrapperError.empty() ? "no viable constructor or conversion" : wrapperError));
                    return false;
                }
                LLVMBackend::NamedVariable self;
                self.Primary = gep;
                self.BaseType = gep->getType();
                self.TypeAndValue.TypeName = fieldType.TypeName;
                self.TypeAndValue.Pointer = true;
                self.IsRvalue = true;
                compiler->CreateOverloadedFunctionCall(wrapperName, { self, source });
                if (destinationIsFresh)
                    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                gep, fieldType.TypeName);
                destination = gep;
                return true;
            }
            // A fixed-array field takes an array source element by element, as `T[N] b = a;` does.
            // A bare pointer or view has no extent to size that copy, so it is refused as the local form.
            const bool arrayFieldStore = fieldType.ConstArraySize > 0 && !fieldType.Pointer
                && !fieldType.IsArrayView && val->getType()->isPointerTy();
            auto* valConstant = llvm::dyn_cast<llvm::Constant>(val);
            const bool nullOrLiteral = valConstant != nullptr
                && (valConstant->isNullValue() || compiler->IsStringLiteralConstant(valConstant));
            if (arrayFieldStore && valConstant != nullptr && compiler->IsStringLiteralConstant(valConstant))
            {
                // `char[N] f = "text";` fills the field's bytes, as the local declaration does.
                auto* destArrTy = llvm::dyn_cast_or_null<llvm::ArrayType>(compiler->GetType(fieldType));
                if (destArrTy == nullptr) return false;
                EmitFixedArrayLiteralStore(errCtx, fieldType, gep, destArrTy, valConstant);
            }
            else if (arrayFieldStore && !nullOrLiteral
                && (rightNV.TypeAndValue.ConstArraySize > 0 || rightNV.TypeAndValue.IsArrayView))
            {
                RefuseFixedArraySource(errCtx, fieldType,
                                        rightNV.TypeAndValue.TypeName,
                                        rightNV.TypeAndValue.Pointer,
                                        rightNV.TypeAndValue.ElemPointer,
                                        rightNV.TypeAndValue.ValuePointerDepth(),
                                        rightNV.TypeAndValue.ConstArraySize,
                                        rightNV.TypeAndValue.Rare.get().ConstInnerDimensions);
            }
            else if (arrayFieldStore && !nullOrLiteral)
            {
                LogErrorContext(errCtx, std::format(
                    "cannot initialize fixed array '{}' from a pointer-valued expression - a pointer "
                    "carries no array length, so there is nothing to size a copy from. Declare the "
                    "field as a pointer or an array view ('T[]') to borrow the source instead.",
                    DescribeArrayShape(fieldType)));
                return false;
            }
            else
                compiler->builder->CreateStore(val, gep);
            destination = gep;
        }
        if (loweredFieldTemp != nullptr)
            compiler->UnregisterOwnedStructTemp(loweredFieldTemp);

        // In a by-value brace argument, this aggregate's cleanup takes over an owning field temp.
        if (inCallArgument_ && !fieldType.Pointer && !fieldType.IsAlias
            && !fieldType.IsArrayView && fieldType.ConstArraySize == 0
            && !compiler->IsCxxRecord(fieldType.TypeName)
            && compiler->GetType(fieldType) == val->getType()
            && compiler->IsOwningValueType(fieldType.TypeName))
        {
            if (rightNV.TernaryTempAlreadyRegistered)
            {
                if (auto* join = llvm::dyn_cast<llvm::PHINode>(rightNV.Primary))
                    compiler->AdoptTernaryArmStructTemps(join);
            }
            else if (compiler->IsProducedTempValue(rightNV.Primary))
                compiler->UnregisterOwnedStructTempsHolding(rightNV.Primary);
            else if (compiler->IsOwnedStructTempSince(ownedTempMark, rightNV.Storage))
                compiler->UnregisterOwnedStructTemp(rightNV.Storage);
        }

        // The field now holds this pointer, so account for it exactly as the `=` path does: refcount
        // a new-allocated local's escape, or null the source. Without this both the source local and
        // the field's destructor free the one pointee.
        // A raw local beside an interface arm, or under `??`, is only lent, as the `=` path's join lends it.
        const bool lentLocal = joinArm && fieldType.IsInterface && fieldJoinLendsLocals_
            && rightNV.TypeAndValue.Pointer && rightNV.Storage != nullptr
            && !rightNV.TypeAndValue.IsMove && !rightNV.IsExplicitMove;
        if (!lentLocal)
            TransferPointerOwnershipOnStore(rightNV, destination, fieldType.IsInterface, errCtx);

        // Closure (Lambda<>) field: the destination now owns the closure env, so drop it from the
        // owned-closure temp-flush list (otherwise the env is freed twice - by the end-of-full-
        // expression flush AND by the owner's destructor). Mirrors the field-assignment path's
        // UnregisterOwnedClosureTemp for the temp case; a clone result is not registered (no-op).
        if (isClosureVal)
            compiler->UnregisterOwnedClosureTemp(val);
        // The field now owns the stored string buffer (a fresh copy, or a transferred
        // owned temp); drop it from the owned-string temp-flush list so it is not freed
        // twice (flush + field destructor).
        if (fieldType.TypeName == "string" && !fieldType.Pointer && val->getType()->isStructTy())
            compiler->UnregisterOwnedStringTemp(val);
        // A `const char*` field never owns the buffer. A callee reads a concat or `?:` temp before the
        // flush; anywhere else, or for a function value's result, leak it: the struct may outlive it.
        else if (fieldType.Pointer && fieldType.TypeName == "char" && val->getType()->isStructTy())
        {
            auto* produced = llvm::dyn_cast<llvm::Instruction>(val);
            if (!inCallArgument_ || (produced != nullptr
                    && produced->getMetadata(kFnValueStringResult) != nullptr))
                compiler->UnregisterOwnedStringTemp(val);
        }
        // A `move`d owning-string source: null its `_ptr` so the moved-from source's suppressed
        // destructor stays a no-op and the one buffer is owned solely by this field.
        TransferMoveStringOwnershipOnStore(rightNV, errCtx);
        if (destinationIsFresh && !fieldType.Pointer && !fieldType.ElemPointer
            && !fieldType.IsArrayView && fieldType.ConstArraySize == 0
            && compiler->HasNonTrivialDestructor(fieldType.TypeName))
            compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                        destination, fieldType.TypeName);
        return true;
    }

void MainListener::LogPointerBraceInitReject(
        antlr4::ParserRuleContext* ctx,
        const std::string& what,
        const std::string& typeName,
        const std::string& typeText,
        bool canAllocate,
        bool isUnique) {
        LLVMBackend::TypeAndValue type;
        type.TypeName = typeName;
        const std::string shownType = SpellType(*Compiler(ctx), type);
        // Carry 'unique' into the remedy so the suggestion is still a legal declaration.
        std::string qual = isUnique ? "unique " : "";
        std::string remedy = canAllocate
            ? std::format("allocate one first ('{}{}* p = new {}();') and assign through the "
                          "pointer instead", qual, shownType, shownType)
            : "assign an address to it instead";
        LogErrorContext(ctx, std::format(
            "cannot apply a brace initializer to the POINTER {} of type '{}' - the braces would "
            "write into the pointer itself, which holds an address and not a '{}'; {}",
            what, typeText, shownType, remedy));
    }

void MainListener::LogNonAggregateBraceInitReject(
        antlr4::ParserRuleContext* ctx,
        const std::string& name,
        const std::string& typeName) {
        const std::string shownType = SpellType(*Compiler(ctx),
            LLVMBackend::TypeAndValue{ .TypeName = typeName });
        LogErrorContext(ctx, std::format(
            "brace initializer with values is not supported on '{}' - '{}' is not "
            "a struct/union/class or a recognized container; assign it after declaration instead",
            name, shownType));
    }

void MainListener::LogArrayViewFieldBraceInitReject(
        antlr4::ParserRuleContext* ctx,
        const std::string& name,
        const std::string& typeName,
        bool elemPointer) {
        std::string base = typeName;
        if (base.ends_with("[]")) base.resize(base.size() - 2);
        std::string star = elemPointer ? "*" : "";
        const std::string shownType = base + star + "[]";
        const std::string fixedType = base + star + "[N]";
        LogErrorContext(ctx, std::format(
            "cannot apply a brace initializer with values to view field '{}' of type '{}' - "
            "a view field owns no storage for the list to write into, and storage built for it "
            "would need a lifetime tied to the containing object, which a field cannot provide; "
            "declare it as '{}' with a fixed size instead",
            name, shownType, fixedType));
    }

std::string MainListener::DescribePointerDeclType(const LLVMBackend::TypeAndValue& tv) const {
        if (tv.ConstArraySize > 0) return DescribeArrayShape(tv);
        // A simd type's TypeName is its ELEMENT ('float'), so spell the vector back out.
        LLVMBackend::TypeAndValue baseType = tv;
        baseType.Pointer = false;
        baseType.ElemPointer = false;
        baseType.PointerDepth = 0;
        baseType.IsArrayView = false;
        std::string base = SpellType(*compilerLLVM, baseType);
        if (tv.IsSimd) base = std::format("simd<{},{}>", base, tv.SimdLanes);
        return base + std::string(FixedArrayElementStars(tv), '*');
    }

std::string MainListener::CodeValueDestSpelling(const LLVMBackend::TypeAndValue& dest) const {
        if (dest.IsArrayView && dest.ConstArraySize == 0)
        {
            LLVMBackend::TypeAndValue baseType = dest;
            baseType.Pointer = false;
            baseType.ElemPointer = false;
            baseType.PointerDepth = 0;
            baseType.IsArrayView = false;
            return SpellType(*compilerLLVM, baseType)
                + std::string(dest.ElemPointer ? 1 : 0, '*') + "[]";
        }
        return DescribePointerDeclType(dest);
    }

std::string MainListener::CodeValueCastAdvice(const LLVMBackend::TypeAndValue& dest) const {
        if (!dest.Pointer || dest.IsArrayView || dest.ConstArraySize > 0) return {};
        return CodeValueDestSpelling(dest);
    }

// A bare function name is initially resolved to one overload; rebind it before slot checks or stores.
void MainListener::BindNamedFunctionToFuncPtrSlot(LLVMBackend* compiler,
        LLVMBackend::NamedVariable& value, const LLVMBackend::TypeAndValue& slot,
        antlr4::ParserRuleContext* site)
{
        // A generic instance as a value (`f = dbl<int>`) has no Primary yet: bind it by the slot signature.
        if (value.GenericFunctionValue && value.Primary == nullptr && !value.CallerName.empty()
            && slot.IsFunctionPointer)
        {
            value.Primary = compiler->GetFunctionForFuncPtr(value.CallerName,
                static_cast<int>(slot.Rare.get().FuncPtrParams.size()), &slot.Rare.get().FuncPtrParams,
                &slot, /*compareReturnOwnership*/ true);
            return;
        }
        auto* function = llvm::dyn_cast_or_null<llvm::Function>(value.Primary);
        if (function == nullptr || value.CallerName.empty()) return;
        if (!slot.IsFunctionPointer) return;
        if (compiler->NamedFunctionOverloadForFuncPtr(value.CallerName, slot) == nullptr
            && compiler->HasOverloadSetForFunction(function))
            LogErrorContext(site, std::format("no overload of '{}' matches function type '{}'",
                value.CallerName, compiler->FuncPtrSpellingOf(slot)));
        if (auto* bound = compiler->GetFunctionForFuncPtr(value.CallerName,
                static_cast<int>(slot.Rare.get().FuncPtrParams.size()), &slot.Rare.get().FuncPtrParams,
                &slot, /*compareReturnOwnership*/ true))
            value.Primary = bound;
}

bool MainListener::FieldTakesLocalCxxRules(const LLVMBackend::TypeAndValue& field)
{
        auto* compiler = Compiler();
        return !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
            && !field.IsInterface && field.ConstArraySize == 0 && field.TypeName != "auto"
            && (compiler->IsForeignNontrivialCxxClass(field.TypeName)
                || compiler->ReturnsViaCxxSret(field.TypeName));
}

// The local rules may rename a temporary onto the slot, so a field address must dominate every
// use of that temporary: a constant field offset of an entry value moves up to the entry block.
void MainListener::HoistFieldSlotToEntry(llvm::Value* slot)
{
        auto* gep = llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(slot);
        if (gep == nullptr || !gep->hasAllConstantIndices()) return;
        llvm::BasicBlock& entry = gep->getFunction()->getEntryBlock();
        llvm::Value* base = gep->getPointerOperand();
        if (auto* baseAlloca = llvm::dyn_cast<llvm::AllocaInst>(base))
        {
            if (baseAlloca->getParent() != &entry) return;
            // First in the block: a temporary's own entry-block setup must come after the address.
            baseAlloca->moveBefore(entry, entry.begin());
            gep->moveAfter(baseAlloca);
        }
        else if (llvm::isa<llvm::Argument>(base))
            gep->moveBefore(entry, entry.getFirstInsertionPt());
}

// An evaluated value of the field's own class: adopt its own sret temporary, else copy or move
// construct from the object's address. Never a byte store.
void MainListener::EmitClassValueIntoFieldSlot(const std::string& context,
        const LLVMBackend::TypeAndValue& field, CFlatParser::AssignmentExpressionContext* ae,
        LLVMBackend::NamedVariable& source, llvm::Value* value, llvm::Value* slot)
{
        auto* compiler = Compiler(ae);
        auto* classType = value->getType();
        const bool explicitMove = source.IsExplicitMove || source.TypeAndValue.IsMove;
        llvm::Value* temporary = compiler->LoweredSretTempOf(value, classType);
        if (temporary == nullptr)
            temporary = compiler->LoweredSretTempOf(source.Primary, classType);
        if (temporary == nullptr && source.Storage != nullptr
            && source.Storage == compiler->lastLoweredRetTemp_)
            temporary = source.Storage;
        if (temporary == nullptr && value == compiler->lastCxxRetValue_)
            temporary = compiler->lastCxxRetTemp_;
        LLVMBackend::NamedVariable probe;
        probe.Primary = value;
        probe.Storage = temporary;
        probe.TypeAndValue.TypeName = field.TypeName;
        // A declared variable may still be the last sret destination: never adopt a named one.
        if (temporary != nullptr && !explicitMove && temporary != slot
            && compiler->FindVariableNameByStorage(temporary).empty()
            && (source.Storage == nullptr || source.Storage == temporary)
            && (temporary == compiler->lastLoweredRetTemp_ || compiler->IsOwnedTempValue(probe)))
        {
            temporary->replaceAllUsesWith(slot);
            compiler->UnregisterOwnedStructTemp(temporary);
            if (compiler->lastLoweredRetTemp_ == temporary) compiler->lastLoweredRetTemp_ = nullptr;
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
            return;
        }
        llvm::Value* address = source.Storage;
        if (address == nullptr)
            if (auto* loaded = llvm::dyn_cast<llvm::LoadInst>(value))
                address = loaded->getPointerOperand();
        if (address == nullptr)
        {
            LogErrorContext(ae, std::format("cannot initialize C++ class '{}' from this expression; "
                "its value has no storage to copy or move it from",
                compiler->DisplayCxxClassName(field.TypeName)));
            return;
        }
        const bool memberOfTemporary = source.Storage != nullptr
            && compiler->IsFieldOfOwnedStructTemp(source.Storage, source.Primary);
        const bool lowered = compiler->NeedsCxxLoweringType(field.TypeName);
        if (explicitMove || memberOfTemporary || source.IsRvalue)
        {
            // `move x` nulled its source after loading it: restore the bytes, then move the members
            // out; the source stays a live moved-from object its owner destroys.
            if (explicitMove)
            {
                compiler->builder->CreateStore(value, address);
                const std::string movedName = compiler->FindVariableNameByStorage(address);
                if (!movedName.empty()) compiler->MarkVariableNotExplicitlyMovedNull(movedName);
            }
            if (lowered)
                compiler->EmitLoweredMemberwiseMove(field.TypeName, classType, slot, address,
                                                    context.c_str());
            else
                compiler->EmitCxxCopyOrMoveConstruct(field.TypeName, slot, address,
                                                     /*useMove*/ true, context.c_str());
            return;
        }
        if (lowered)
            EmitLoweredValueIntoSlot(compiler, field.TypeName, slot, source, value, ae, context.c_str());
        else
            compiler->EmitCxxCopyOrMoveConstruct(field.TypeName, slot, address, /*useMove*/ false,
                context.c_str(), {}, compiler->CxxConstReceiverKind(source) != 0);
}

// A class value read from static storage (a global, static member or element of one) has an address
// that outlives the statement; a produced temporary does not.
static bool FieldValueIsStaticObject(llvm::Value* value)
{
    auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
    return load != nullptr
        && llvm::isa<llvm::GlobalVariable>(llvm::getUnderlyingObject(load->getPointerOperand()));
}

llvm::Value* MainListener::ParseFieldDefaultInitializer(
        const std::string& structName,
        const LLVMBackend::TypeAndValue& field,
        CFlatParser::AssignmentExpressionContext* ae,
        bool* srcIsUnsigned,
        llvm::Value* intoSlot,
        bool* constructedInPlace) {
        auto* compiler = Compiler(ae);
        // A field default is a full expression (`int id = g++;`): its postfix ++/-- land here.
        FullExpressionPostfixScope fieldPostfix(this, ExpressionHasPostfixIncDec(ae));
        const std::string fieldDefaultOwner = structName;
        llvm::SaveAndRestore<std::string> fieldDefaultOwnerScope(
            fieldDefaultAggregateOwner_, fieldDefaultOwner);
        llvm::SaveAndRestore<std::string> fieldDefaultNameScope(
            fieldDefaultAggregateFieldName_, field.VariableName);
        std::string fieldOwner = lambdaEnclosingAggregateOwner_;
        if (!fieldDefaultOwner.empty()) fieldOwner = fieldDefaultOwner;
        llvm::SaveAndRestore<std::string> fieldOwnerScope(
            lambdaEnclosingAggregateOwner_, std::move(fieldOwner));
        const auto fieldInitTemps = compiler->MarkOwnedTemps();
        if (field.AllocAlignValue > LLVMBackend::kDefaultNewAlign
            && AsDirectNew(ae) != nullptr)
            compiler->pendingInitAllocAlign = field.AllocAlignValue;
        DeclExpectedTypeScope fieldExpectedScope(&declExpectedType, field, true);
        // Every form below evaluates the default in the struct's scope.
        FieldDefaultScopeGuard defaultScope(compiler);
        // A class that cannot be copied by its bytes is declared like a local, into the field slot:
        // the local rules elide, adopt, copy or move it, and refuse what they cannot build.
        llvm::Value* classSlot = intoSlot != nullptr && FieldTakesLocalCxxRules(field)
            ? intoSlot : nullptr;
        if (auto* initializer = dynamic_cast<CFlatParser::InitializerContext*>(ae->parent);
            classSlot != nullptr && initializer != nullptr)
        {
            HoistFieldSlotToEntry(classSlot);
            LLVMBackend::DeclTypeAndValue declType;
            static_cast<LLVMBackend::TypeAndValue&>(declType) = field;
            const std::string ownerSpelling = SpellType(*compiler,
                LLVMBackend::TypeAndValue{ .TypeName = structName });
            const CxxFieldSlotTarget target{ initializer, classSlot,
                std::format("into field '{}.{}'", ownerSpelling, field.VariableName) };
            std::vector<std::pair<std::string, llvm::AllocaInst*>> noLocals;
            if (TryDeclareForeignCxxLocal(nullptr, nullptr, declType, field.VariableName,
                                          ae->getStart()->getLine(), noLocals, &target))
            {
                compiler->FlushOwnedTempsSince(fieldInitTemps, nullptr);
                if (constructedInPlace != nullptr) *constructedInPlace = true;
                return nullptr;
            }
        }
        // A CFlat struct holding such a class has no constructor list to declare through: its
        // value is placed below, once it is evaluated, as a local declaration places it.
        auto nv = ParseAssignmentExpressionNamed(ae);
        // Plan converting-constructors.md phase 2: a native field default `T f = u;` is `T(u)`.
        compiler->ConvertThroughNativeConvertingCtor(nv, field, /*cxxValueClass*/ false,
                                                     ae->getText());
        // A struct pointer default of a native struct field is refused as `{ f = p }` is.
        // A static kept as a per-instance field comes here too, and `static T t = name;` is accepted.
        if (NativeStructFieldRefusesPointer(field, nv.TypeAndValue) && !IsNullptrLiteralExpressionTree(ae)
            && (compiler->IsDataStructure(compiler->ResolveTypeAlias(nv.TypeAndValue.TypeName))
                || !NativeCtorTakesPointer(field.TypeName, nv.TypeAndValue)))
        {
            RefuseNativeStructFieldSource(field, field.VariableName, nv.TypeAndValue, ae);
            return nullptr;
        }
        if (!structName.empty())
            if (auto* identifier = GenericFunctionValueIdentifier(ae);
                identifier != nullptr && llvm::isa_and_nonnull<llvm::Function>(nv.Primary))
            {
                const auto* resolved = compiler->FindSymbolForFunction(
                    llvm::cast<llvm::Function>(nv.Primary));
                if (resolved != nullptr && !resolved->IsMethod)
                {
                    const std::string& memberName = identifier->getText();
                    const std::string staticMemberName = structName + "." + memberName;
                    auto staticMembers = compiler->functionTable.find(staticMemberName);
                    const bool hasStaticMember = staticMembers != compiler->functionTable.end()
                        && std::any_of(staticMembers->second.begin(), staticMembers->second.end(),
                            [](const auto& symbol) { return !symbol.IsMethod; });
                    if (hasStaticMember && field.IsFunctionPointer)
                    {
                        nv.Primary = compiler->GetFunctionForFuncPtr(staticMemberName,
                            static_cast<int>(field.Rare.get().FuncPtrParams.size()), &field.Rare.get().FuncPtrParams,
                            &field, /*compareReturnOwnership*/ true);
                        nv.CallerName = staticMemberName;
                    }
                    else
                    {
                        bool memberMethodFound = false;
                        for (const auto& [_, overloads] : compiler->functionTable)
                            for (const auto& symbol : overloads)
                                if (symbol.IsMethod && symbol.SourceName == memberName
                                    && !symbol.Parameters.empty()
                                    && symbol.Parameters.front().TypeName == structName
                                    && symbol.Parameters.front().Pointer)
                                {
                                    memberMethodFound = true;
                                    break;
                                }
                        if (memberMethodFound)
                            LogErrorContext(ae,
                                "reference to non-static member function must be called");
                    }
                }
            }
        BindNamedFunctionToFuncPtrSlot(compiler, nv, field, ae);
        if (field.IsFunctionPointer)
            if (auto* namedFunction = llvm::dyn_cast_or_null<llvm::Function>(nv.Primary))
            {
                const auto actual = compiler->FuncPtrSigOfBoundFunction(nv.CallerName, namedFunction);
                if (actual.IsFunctionPointer)
                {
                    const std::string mismatch = compiler->DescribeFuncPtrBindMismatch(
                        nv.CallerName, actual, field, /*compareReturnOwnership*/ true);
                    if (!mismatch.empty()) LogErrorContext(ae, mismatch);
                }
            }
        if (std::string why = compiler->FuncPtrValueOwnershipReason(nv, field); !why.empty())
            LogErrorContext(ae, std::format("incompatible function pointer initializer: {}", why));
        // A field default initializer is a field store (`cppi.CrPair* p = &crConst;` is refused).
        RejectConstRecordPointeeStore(ae, field, nv, "field", field.VariableName);
        compiler->RejectImplicitPointeePointerStore(nv, field);
        // `struct W { X d = g; }` copy-initializes the field from `g` at every construction.
        RejectUnusableFieldCopy(ae, nv, field, field.VariableName);
        llvm::Value* val = LoadNamedVariable(nv);
        if (classSlot != nullptr && val != nullptr && !nv.TypeAndValue.Pointer
            && val->getType() == compiler->GetType(field))
        {
            EmitClassValueIntoFieldSlot(
                std::format("into field '{}.{}'", structName, field.VariableName),
                field, ae, nv, val, classSlot);
            compiler->FlushOwnedTempsSince(fieldInitTemps, nullptr);
            if (constructedInPlace != nullptr) *constructedInPlace = true;
            return nullptr;
        }
        // A scalar initializer of a C++ class field (`IntC c = 5;`) is a converting constructor
        // call, the same one a local `IntC c = 5;` makes; a plain store would leave the field unset.
        if (val != nullptr && !field.Pointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && compiler->IsCxxRecord(field.TypeName)
            && !nv.TypeAndValue.Pointer
            && (val->getType()->isIntegerTy() || val->getType()->isFloatingPointTy()))
        {
            LLVMBackend::NamedVariable source = nv;
            source.Primary = val;
            // A literal is typed the way the local and new-expression paths type it.
            bool suffixedLiteral = false;
            if (source.LiteralIdentity.empty())
            {
                bool wideDecimal = false;
                source.LiteralIdentity = LLVMBackend::LiteralIdentityForOverload(
                    ae->getText(), &suffixedLiteral, &wideDecimal);
                source.LiteralIdentityWideDecimal = wideDecimal;
            }
            TypeUntypedCtorArg(source.TypeAndValue, val,
                               suffixedLiteral ? source.LiteralIdentity.get() : std::string(), nullptr);
            llvm::Value* slot = intoSlot;
            llvm::Type* classType = compiler->GetType(field);
            if (slot == nullptr && classType != nullptr)
                slot = compiler->AllocaAtEntry(classType, nullptr, "field.cxx.init");
            // A tie CFlat cannot judge, or a candidate it drops, is clang's: the same test a local runs.
            if (const std::string cvError = compiler->CxxCtorConstScalarReferenceError(
                    field.TypeName, { source }, /*allowExplicit*/ false);
                !cvError.empty())
                LogErrorContext(ae, cvError);
            std::string why;
            bool nullPointerCandidate = false;
            std::vector<LLVMBackend::NamedVariable> ctorVars{ source };
            const std::vector<LLVMBackend::TypeAndValue> ctorTypes{ source.TypeAndValue };
            const auto* listed = compiler->SelectCxxConstructor(field.TypeName, ctorTypes, why,
                                                               false, &ctorVars);
            const bool clangDecides = compiler->CxxConstructorNeedsClangResolution(
                    field.TypeName, listed, ctorTypes, &ctorVars, /*allowExplicit*/ true,
                    &nullPointerCandidate)
                || (listed == nullptr && why.find("more than one") != std::string::npos);
            std::string refusal;
            auto converted = LLVMBackend::CxxConvertingCtorResult::NotApplicable;
            if (slot != nullptr && clangDecides)
            {
                std::string wrapperName;
                std::string wrapperError;
                if (compiler->RequestCxxVariadicConstructor(field.TypeName, { source }, wrapperName,
                                                            wrapperError, /*copyInit*/ true))
                {
                    LLVMBackend::NamedVariable self;
                    self.Primary = slot;
                    self.BaseType = slot->getType();
                    self.TypeAndValue.TypeName = field.TypeName;
                    self.TypeAndValue.Pointer = true;
                    self.IsRvalue = true;
                    compiler->CreateOverloadedFunctionCall(wrapperName, { self, source });
                    converted = LLVMBackend::CxxConvertingCtorResult::Converted;
                }
                else if (!wrapperError.empty())
                {
                    refusal = wrapperError;
                    converted = LLVMBackend::CxxConvertingCtorResult::Refused;
                }
            }
            // Same conversion call as a local `T t = u;` (convertInto): scalar narrowing allowed.
            if (slot != nullptr && converted == LLVMBackend::CxxConvertingCtorResult::NotApplicable)
                converted = compiler->ConvertThroughCxxConvertingCtor(source, field.TypeName, slot,
                                                                      refusal,
                                                                      /*directInit*/ false,
                                                                      /*allowScalarNarrowing*/ true);
            if (converted == LLVMBackend::CxxConvertingCtorResult::Refused)
                LogErrorContext(ae, refusal);
            if (converted == LLVMBackend::CxxConvertingCtorResult::NotApplicable)
            {
                // Never a plain store into a C++ record: the local path refuses the same way.
                LogErrorContext(ae, std::format(
                    "cannot initialize C++ class '{}' from this expression; use '{}(args)', "
                    "'= default', a '{}' lvalue, or 'move <{}> lvalue'",
                    compiler->DisplayCxxClassName(field.TypeName),
                    compiler->DisplayCxxClassName(field.TypeName),
                    compiler->DisplayCxxClassName(field.TypeName),
                    compiler->DisplayCxxClassName(field.TypeName)));
            }
            if (slot != nullptr && classType != nullptr)
            {
                if (converted != LLVMBackend::CxxConvertingCtorResult::NotApplicable
                    && intoSlot != nullptr)
                {
                    if (constructedInPlace != nullptr) *constructedInPlace = true;
                    return nullptr;
                }
                return compiler->builder->CreateLoad(classType, slot);
            }
            return val;
        }
        RejectRawHeapArrayIntoUniqueField(nv, field, field.VariableName, ae);
        // A borrowed source (`gA ?? um(5)` with a named owner arm) cannot become the field's owner:
        // refused as a local declaration refuses it, instead of freeing the source's object twice.
        if (const std::string owner = field.Pointer || field.IsAlias || field.IsArrayView
                || field.ConstArraySize != 0 || !compiler->IsCoreUniqueType(field.TypeName)
            ? std::string() : UnmovedCoalesceOwner(ae);
            !owner.empty())
        {
            LogErrorContext(ae, std::format(
                "cannot initialize unique field '{}.{}' from a borrowed value - '{}' still owns its object; "
                "write 'move {}', or use each arm in its own branch",
                structName, field.VariableName, owner, owner));
        }
        if (val != nullptr && !field.Pointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && compiler->IsCoreUniqueType(field.TypeName)
            && (val->getType()->isPointerTy() || val->getType() == compiler->GetFatPtrType()
                || val->getType()->isStructTy())
            && !(llvm::isa<llvm::Constant>(val) && llvm::cast<llvm::Constant>(val)->isNullValue())
            && !IsAllNullPhi(val))
        {
            // A raw pointer call result (`unique T* p = make();`) is adopted as on master: only the
            // owner-shaped values (unique structs, fat pointers) must prove ownership.
            const bool ownerShaped = val->getType()->isStructTy() || val->getType() == compiler->GetFatPtrType();
            const bool borrowed = nv.IsBorrowed || nv.IsAliasBorrow || nv.TypeAndValue.IsAlias
                || nv.BorrowsOwnedElement || nv.BorrowsOwningLocal
                || (ownerShaped && !IsOwnedUniqueInitializerSource(compiler, nv, val, false));
            if (borrowed)
            {
                const std::string sourceName = compiler->BorrowedSourceDisplayName(nv);
                const std::string target = std::format("unique field '{}.{}'", structName, field.VariableName);
                if (sourceName.empty())
                    LogErrorContext(ae, std::format(
                        "cannot initialize {} from a borrowed value - the source still owns it; "
                        "use 'new', a 'move' expression, or a move-returning call", target));
                else
                    LogErrorContext(ae, std::format(
                        "cannot initialize {} from borrowed value '{}' - the source still owns it; "
                        "use 'new', a 'move' expression, or a move-returning call", target, sourceName));
            }
        }
        // A '?:' join of concrete pointers into a unique interface field: each arm is boxed in its
        // own branch (as the local declaration does), and the joined box is then owned by the field.
        if (val != nullptr && val->getType()->isPointerTy() && nv.TypeAndValue.TypeName.empty()
            && !field.Pointer && !field.IsAlias && !field.IsArrayView && field.ConstArraySize == 0
            && compiler->IsCoreUniqueType(field.TypeName)
            && compiler->IsInterfaceType(MangledGenericArgument(*compiler, field.TypeName)))
        {
            std::string armFailure;
            std::string spelling = "?:";
            const std::string ifaceName = MangledGenericArgument(*compiler, field.TypeName);
            if (auto* fat = UpcastPointerJoinToInterface(val, ifaceName, &armFailure, &spelling))
            {
                // The joined box is an owned move into the core ctor, as a move-returning call is.
                auto ctorArg = nv;
                ctorArg.Primary = fat;
                ctorArg.BaseType = fat->getType();
                ShapeCoreUniqueCtorArg(compiler, ctorArg, field.TypeName, fat);
                ctorArg.IsOwning = true;
                ctorArg.IsExplicitMove = true;
                val = compiler->CreateOverloadedFunctionCall(field.TypeName, { ctorArg }, true);
                compiler->lastOwningResult = false;
                compiler->lastCallReturnsOwned = false;
            }
            else if (!armFailure.empty())
                LogErrorContext(ae, std::format("cannot convert '{}' arm to interface '{}': {}",
                    spelling, ifaceName, armFailure));
        }
        // `unique I f = um(4);` with `unique N*` returned: the owner is released and boxed into the
        // interface by the core ctor, as a local or `=` does. Left alone the value is dropped.
        if (val != nullptr && val->getType()->isStructTy() && !field.Pointer && !field.IsAlias
            && !field.IsArrayView && field.ConstArraySize == 0 && !nv.TypeAndValue.TypeName.empty()
            && !nv.TypeAndValue.Pointer && compiler->IsCoreUniqueType(field.TypeName)
            && compiler->IsInterfaceType(MangledGenericArgument(*compiler, field.TypeName))
            && !(compiler->IsCoreUniqueType(nv.TypeAndValue.TypeName)
                && compiler->ResolveTypeAlias(nv.TypeAndValue.TypeName)
                    == compiler->ResolveTypeAlias(field.TypeName)))
        {
            auto ctorArg = nv;
            ctorArg.Primary = val;
            ctorArg.BaseType = val->getType();
            ctorArg.IsOwning = true;
            ctorArg.IsExplicitMove = true;
            val = compiler->CreateOverloadedFunctionCall(field.TypeName, { ctorArg }, true);
            compiler->lastOwningResult = false;
            compiler->lastCallReturnsOwned = false;
        }
        // R5: `unique T* f = new T();` on a C++ class (std::unique_ptr<T>) adopts the pointer.
        if (val != nullptr && !field.Pointer && val->getType()->isPointerTy())
        {
            auto adoptSource = nv;
            adoptSource.Primary = val;
            if (auto* adopted = compiler->AdoptRawPointerAsCxxUniquePtrValue(
                    field.TypeName, adoptSource, std::format("field of '{}'", structName)))
                val = adopted;
        }
        // `unique IFace f = nullptr;` is the wrapper's default construction, as for a local.
        const bool coreUniqueIfaceNull = val != nullptr && !field.Pointer
            && compiler->IsCoreUniqueType(field.TypeName)
            && compiler->IsInterfaceType(MangledGenericArgument(*compiler, field.TypeName))
            && llvm::isa<llvm::Constant>(val) && llvm::cast<llvm::Constant>(val)->isNullValue()
            && (val->getType()->isPointerTy() || val->getType() == compiler->GetFatPtrType());
        if (coreUniqueIfaceNull)
            val = DefaultValueOfType(field, ae);
        else if (val != nullptr && !field.Pointer
            && compiler->IsCoreUniqueType(field.TypeName)
            && (val->getType()->isPointerTy()
                || (val->getType() == compiler->GetFatPtrType()
                    && compiler->IsInterfaceType(MangledGenericArgument(
                        *compiler, field.TypeName)))))
        {
            auto ctorArg = nv;
            ctorArg.Primary = val;
            ctorArg.BaseType = val->getType();
            val = compiler->AdjustCxxPointerForUniqueAdoption(
                ctorArg, field, val, std::format("field of '{}'", structName));
            ctorArg.Primary = val;
            ctorArg.BaseType = val->getType();
            ShapeCoreUniqueCtorArg(compiler, ctorArg, field.TypeName, val);
            ctorArg.IsOwning = ctorArg.IsOwning || compiler->lastOwningResult
                || compiler->lastCallReturnsOwned || compiler->IsOwnedNewTemp(val)
                || compiler->IsOwningPtrTempValue(val) || compiler->IsMovedOutPtrValue(val);
            val = compiler->CreateCoreUniqueFromRawPointerCall(ctorArg, field);
            compiler->ConsumeOwnedNewTemp(nv.Primary);
            compiler->lastOwningResult = false;
            compiler->lastCallReturnsOwned = false;
        }
        const bool sameCxxObject = compiler->IsCxxRecord(nv.TypeAndValue.TypeName)
            && !nv.TypeAndValue.Pointer
            && compiler->ResolveTypeAlias(nv.TypeAndValue.TypeName)
                == compiler->ResolveTypeAlias(field.TypeName);
        const bool cxxValueField = !field.Pointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && compiler->IsCxxRecord(field.TypeName);
        auto refuseCxxFieldConversion = [&](const LLVMBackend::NamedVariable& source,
                                            const std::string& refusal) {
            if (source.TypeAndValue.Pointer)
            {
                std::string pointerRefusal = refusal;
                if (refusal.find("declared explicit") != std::string::npos)
                    pointerRefusal = std::format("no implicit conversion applies here - construct it as '{}(...)'",
                        compiler->DisplayCxxClassName(field.TypeName));
                if (pointerRefusal.find("no implicit conversion applies here") != std::string::npos)
                {
                    LogErrorContext(ae, std::format(
                        "cannot initialize value of type '{}' with a pointer of type '{}'; {}",
                        SpellType(*compiler, field), SpellType(*compiler, source.TypeAndValue),
                        pointerRefusal));
                    return;
                }
            }
            const std::string detail = refusal.empty()
                ? std::format("use '{}(args)', '= default', a '{}' lvalue, or 'move <{}> lvalue'",
                    compiler->DisplayCxxClassName(field.TypeName),
                    compiler->DisplayCxxClassName(field.TypeName),
                    compiler->DisplayCxxClassName(field.TypeName))
                : refusal;
            LogErrorContext(ae, std::format("cannot initialize C++ class '{}' from this expression; {}",
                compiler->DisplayCxxClassName(field.TypeName), detail));
        };
        if (val != nullptr && val->getType()->isStructTy() && cxxValueField
            && compiler->IsCxxRecord(nv.TypeAndValue.TypeName) && !nv.TypeAndValue.Pointer)
        {
            llvm::Type* classType = compiler->GetType(field);
            llvm::Value* slot = intoSlot;
            if (slot == nullptr && classType != nullptr)
                slot = compiler->AllocaAtEntry(classType, nullptr, "field.cxx.value.init");
            if (slot != nullptr && classType != nullptr && sameCxxObject && nv.IsRvalue
                && AdoptNullConditionalCallTemp(compiler, nv, slot, field.TypeName))
            {
                if (intoSlot != nullptr)
                {
                    if (constructedInPlace != nullptr) *constructedInPlace = true;
                    return nullptr;
                }
                return compiler->builder->CreateLoad(classType, slot);
            }
            // A register-returned prvalue moves its bits into the field (trivial_abi): its temp gives up ownership.
            if (slot != nullptr && classType != nullptr && sameCxxObject && nv.Storage != nullptr
                && !nv.IsExplicitMove && compiler->IsRegisterReturnTemp(nv.Storage))
            {
                compiler->UnregisterOwnedStructTemp(nv.Storage);
                compiler->builder->CreateStore(compiler->builder->CreateLoad(classType, nv.Storage), slot);
                if (intoSlot != nullptr)
                {
                    if (constructedInPlace != nullptr) *constructedInPlace = true;
                    return nullptr;
                }
                return compiler->builder->CreateLoad(classType, slot);
            }
            if (slot != nullptr && classType != nullptr && sameCxxObject && nv.Storage != nullptr
                && (!nv.IsRvalue || nv.IsExplicitMove))
            {
                const bool useMove = nv.IsExplicitMove
                    || (compiler->IsCxxRvalueReferenceArgument(nv)
                        && compiler->FindCxxCopyCtor(field.TypeName) == nullptr
                        && compiler->FindCxxMoveCtor(field.TypeName) != nullptr);
                compiler->EmitCxxCopyOrMoveConstruct(field.TypeName, slot, nv.Storage, useMove,
                    std::format("into field '{}.{}'", structName, field.VariableName).c_str(),
                    field.Rare.get().DiagnosticTypeName, compiler->CxxConstReceiverKind(nv) != 0);
                if (nv.IsExplicitMove && !nv.CallerName.empty())
                    compiler->MarkVariableMoved(nv.CallerName);
                if (intoSlot != nullptr)
                {
                    if (constructedInPlace != nullptr) *constructedInPlace = true;
                    return nullptr;
                }
                return compiler->builder->CreateLoad(classType, slot);
            }
            if (slot != nullptr && classType != nullptr && !sameCxxObject)
            {
                auto source = nv;
                source.Primary = val;
                source.BaseType = val->getType();
                std::string refusal;
                const auto converted = compiler->ConvertThroughCxxConvertingCtor(
                    source, field.TypeName, slot, refusal, /*directInit*/ false,
                    /*allowScalarNarrowing*/ false);
                if (converted == LLVMBackend::CxxConvertingCtorResult::Converted)
                {
                    compiler->FlushOwnedTempsSince(fieldInitTemps, nullptr);
                    if (intoSlot != nullptr)
                    {
                        if (constructedInPlace != nullptr) *constructedInPlace = true;
                        return nullptr;
                    }
                    return compiler->builder->CreateLoad(classType, slot);
                }
                refuseCxxFieldConversion(source, refusal);
            }
        }
        // A pointer-valued field default can use the same converting constructor as a local.
        // A nonviable conversion is refused just as the identical local declaration is.
        if (val != nullptr && val->getType()->isPointerTy() && !sameCxxObject
            && !field.Pointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && compiler->IsCxxRecord(field.TypeName))
        {
            llvm::Type* classType = compiler->GetType(field);
            if (classType != nullptr)
            {
                llvm::Value* slot = intoSlot;
                if (slot == nullptr)
                    slot = compiler->AllocaAtEntry(classType, nullptr, "field.cxx.ptr.init");
                auto source = nv;
                source.Primary = val;
                source.BaseType = val->getType();
                std::string refusal;
                const auto converted = compiler->ConvertThroughCxxConvertingCtor(
                    source, field.TypeName, slot, refusal, /*directInit*/ false,
                    /*allowScalarNarrowing*/ false);
                if (converted == LLVMBackend::CxxConvertingCtorResult::Converted)
                {
                    if (intoSlot != nullptr)
                    {
                        if (constructedInPlace != nullptr) *constructedInPlace = true;
                        return nullptr;
                    }
                    return compiler->builder->CreateLoad(classType, slot);
                }
                refuseCxxFieldConversion(source, refusal);
            }
        }
        if (srcIsUnsigned != nullptr)
            *srcIsUnsigned = nv.TypeAndValue.IsUnsignedInteger() != -1;
        if (RejectImplicitPrimitiveToPointer(
                ae, field, nv, val, "default-initialize",
                std::format("field '{}.{}'", structName, field.VariableName)))
            return val;
        if (RejectImplicitPointerToNumber(
                ae, field, nv, nv.Primary, "default-initialize",
                std::format("field '{}.{}'", structName, field.VariableName)))
            return val;
        if (val != nullptr && RejectConstDiscardingConversion(ae, nv, val, field))
            return val;
        RejectCodeValueIntoDataSlot(ae, nv, field, "default-initialize",
            std::format("field '{}.{}' of", structName, field.VariableName));
        // The field-DEFAULT twin of the declaration-initializer and `=` legs: a C++ reference
        // result binds the referent, a derived pointer shifts to the base subobject.
        {
            const std::string defaultDest = std::format("field '{}.{}'", structName,
                                                        field.VariableName);
            if (val != nullptr && val->getType()->isStructTy())
                if (auto* refAddr = compiler->CxxReferenceResultAsPointer(field, nv, defaultDest))
                    val = refAddr;
            if (val != nullptr)
                val = compiler->AdjustCxxPointerForStore(field, nv.TypeAndValue, val, defaultDest);
        }
        // A string LITERAL is a 'const char*', never a 'T*' - the field-DEFAULT leg of the same
        // gate the declarator, `=`, brace-init, return and argument sites apply.
        RejectStringLiteralIntoStructPointer(ae, field, val,
            std::format("field '{}.{}'", structName, field.VariableName));
        // Aggregate field defaults use a shared path instead of the ordinary declaration upcast.
        // A plain interface field takes a class VALUE by address, as the body's `w = gn;` does. A
        // named static object is borrowed; a temporary would have no owner, so it is refused here.
        if (val != nullptr && val->getType()->isStructTy() && !nv.TypeAndValue.Pointer
            && !field.Pointer && !field.IsAlias && !field.IsArrayView && field.ConstArraySize == 0
            && field.IsFatInterfaceValue() && !compiler->IsCoreUniqueType(field.TypeName)
            && compiler->StructImplementsInterface(nv.TypeAndValue.TypeName, field.TypeName))
        {
            if (FieldValueIsStaticObject(val))
                val = BoxConcreteIntoInterface(ae, val, false, nv.TypeAndValue.TypeName,
                                               field.TypeName, &nv, false);
            else
                LogErrorContext(ae, std::format(
                    "cannot initialize field '{}.{}' of interface type '{}' from a temporary '{}' - a plain "
                    "interface field does not own the object; declare the field 'unique {}' or name a static object",
                    structName, field.VariableName, SpellType(*compiler, field),
                    nv.TypeAndValue.TypeName, SpellType(*compiler, field)));
        }
        // Box a concrete pointer here before the aggregate is assembled, otherwise an interface
        // field initialized with `new Impl()` is returned as a null fat value and its later
        // dispatch check reports a false null-interface proof.
        if (val != nullptr && field.IsFatInterfaceValue() && val->getType()->isPointerTy()
            && nv.TypeAndValue.Pointer
            && compiler->StructImplementsInterface(nv.TypeAndValue.TypeName, field.TypeName))
        {
            val = BoxConcreteIntoInterface(ae, val, true, nv.TypeAndValue.TypeName,
                                           field.TypeName, &nv,
                                           field.IsUnique);
            // The aggregate now carries the pointer (as a box), so an owning `new` temporary
            // must not also be released by end-of-expression cleanup. A non-unique interface
            // field intentionally remains a non-owning reference; its object is not field-owned.
            compiler->ConsumeOwnedNewTemp(nv.Primary);
        }
        // A '?:' of object pointers into a non-owning interface field borrows the chosen object.
        if (val != nullptr && field.IsFatInterfaceValue() && !field.IsUnique && val->getType()->isPointerTy()
            && nv.TypeAndValue.TypeName.empty() && !llvm::isa<llvm::ConstantPointerNull>(val))
        {
            std::string armFailure;
            std::string joinSpelling = "?:";
            val = UpcastPointerJoinToInterface(val, field.TypeName, &armFailure, &joinSpelling,
                                               /*transferArmOwnership*/ false);
            if (!armFailure.empty())
                LogErrorContext(ae, std::format("cannot convert '{}' arm to interface '{}': {}",
                                                joinSpelling, field.TypeName, armFailure));
        }
        // A plain interface field takes only a value that implements it: anything else is refused
        // with the body's message, not left null.
        if (val != nullptr && field.IsFatInterfaceValue() && !field.IsUnique
            && !val->getType()->isStructTy() && !llvm::isa<llvm::ConstantPointerNull>(val))
        {
            compiler->CreateCast(val, compiler->GetFatPtrType(), false, false);
            val = llvm::Constant::getNullValue(compiler->GetFatPtrType());
        }
        // Thin sibling of the widen elsewhere: a default initializer into a thin
        // function<> field fed a raw pointer (spelled or generic-encoded).
        const LLVMBackend::TypeAndValue* clo = field.IsFunctionPointer
            ? &field : compiler->GetEncodedClosureType(field.TypeName);
        if (val && clo)
            compiler->RejectLiteralZeroFunctionSlot(val, nv);
        if (val && clo && !field.Pointer && field.ConstArraySize == 0
            && val->getType()->isPointerTy() && !val->getType()->isStructTy())
        {
            if (clo->IsThinFnPtr())
            {
                compiler->CheckThinFnPtrAssignProvenance(val, nv,
                    std::format("'{}.{}'", structName, field.VariableName));
                val = compiler->BareFunctionToThinValue(val, clo);
            }
            // Fat sibling: reject a provable data pointer first (LogError throws, so a
            // rejected source never reaches the widen), then widen a legal bare/thin source.
            else
            {
                std::string destDesc = std::format("'{}.{}'", structName, field.VariableName);
                compiler->CheckFatClosureAssignProvenance(val, nv, destDesc);
                val = compiler->WidenBareOrThinToClosureFat(val, *clo);
            }
        }
        // A field whose declared type is a VALUE struct with an implicit conversion from a raw
        // char pointer converts HERE, the way the declarator converts a local of the same type.
        // Without it the aggregate assembler sees a type mismatch on a struct-typed field and
        // default-constructs the field type, silently dropping the declared initializer.
        if (val != nullptr && !field.Pointer && field.ConstArraySize == 0 && !field.IsArrayView
            && !field.IsFunctionPointer && !field.IsFatInterfaceValue()
            && !compiler->IsCoreUniqueType(field.TypeName)
            && val->getType() == cflat_llvm::PointerTo(compiler->builder->getInt8Ty())
            && compiler->GetDataStructureType(field.TypeName) != nullptr
            && !compiler->VisibleOperatorCandidates(
                "operator " + field.TypeName, "char").empty())
        {
            val = compiler->CoerceCharPointerToString(val);
        }
        // The field owns its value: a named string / list / struct is copied (or moved) as a local's
        // initializer is, and a kept temporary is handed over, not freed by the enclosing statement.
        if (val != nullptr && val->getType() == compiler->GetClosureFatPtrType())
            val = CloneClosureFromNamedSource(nv, val, ae);
        else if (val != nullptr && !cxxValueField && !field.IsAlias && field.ConstArraySize == 0
            && !nv.TypeAndValue.Pointer && !nv.TypeAndValue.ElemPointer
            && compiler->ResolveTypeAlias(nv.TypeAndValue.TypeName)
                == compiler->ResolveTypeAlias(field.TypeName))
            ConsumeOwningBraceElementSource(nv, val, nullptr, field, field.TypeName, "a field", ae);
        // `char[N] c = "text";` fills the field's bytes as the local declaration does: the literal
        // becomes the array constant, which the field store places.
        if (val != nullptr && field.ConstArraySize > 0 && !field.Pointer && !field.IsArrayView
            && !field.IsAlias)
            if (auto* literal = llvm::dyn_cast<llvm::Constant>(val);
                literal != nullptr && compiler->IsStringLiteralConstant(literal))
                if (auto* destArrTy = llvm::dyn_cast_or_null<llvm::ArrayType>(compiler->GetType(field)))
                    val = FixedArrayLiteralConstant(ae, field, destArrTy, literal);
        compiler->FlushOwnedTempsSince(fieldInitTemps, val);
        if (val != nullptr && !field.Pointer && !field.IsAlias && val->getType()->isStructTy())
        {
            compiler->UnregisterOwnedStringTemp(val);
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(val))
                compiler->UnregisterOwnedStructTemp(
                    llvm::getUnderlyingObject(load->getPointerOperand()));
        }
        // An owner of another type (`unique J* f = um(4);` with unique<N>) is not the field's value:
        // the aggregate would default-construct the field and leak the object, so refuse it here.
        if (val != nullptr && !field.Pointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && compiler->IsCoreUniqueType(field.TypeName)
            && val->getType() != compiler->GetType(field)
            && !(llvm::isa<llvm::Constant>(val) && llvm::cast<llvm::Constant>(val)->isNullValue()))
            LogErrorContext(ae, std::format(
                "cannot initialize field '{}.{}' of type '{}' from a value of type '{}'",
                structName, field.VariableName, SpellType(*compiler, field),
                SpellType(*compiler, nv.TypeAndValue)));
        // A raw pointer field given an owner (`N* w = um(4);`) takes the pointer and frees nothing: the
        // local's refusal, with the same steer, instead of a narrowing error.
        if (val != nullptr && field.Pointer && !field.IsAlias && !field.IsUnique
            && val->getType()->isStructTy() && !nv.TypeAndValue.Pointer
            && compiler->IsCoreUniqueType(nv.TypeAndValue.TypeName))
            LogErrorContext(ae, std::format(
                "cannot bind an owning call result to raw pointer field '{}.{}' - nothing frees it. Bind it to a "
                "'unique' field, or call '.release()' to take the raw pointer explicitly",
                structName, field.VariableName));
        // A plain interface field takes no owner: the aggregate would drop the value and leak the
        // object (the body form keeps the value but leaks it too), so refuse with a clear message.
        if (val != nullptr && !field.Pointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && !compiler->IsCoreUniqueType(field.TypeName)
            && compiler->IsInterfaceType(field.TypeName) && val->getType()->isStructTy()
            && !nv.TypeAndValue.Pointer && compiler->IsCoreUniqueType(nv.TypeAndValue.TypeName))
            LogErrorContext(ae, std::format(
                "cannot initialize field '{}.{}' of interface type '{}' from an owned value - a plain interface "
                "field does not own the object, so nothing would free it; declare the field 'unique {}'",
                structName, field.VariableName, SpellType(*compiler, field), SpellType(*compiler, field)));
        return val;
    }

CFlatParser::InitializerListContext* MainListener::FieldDefaultBraceList(
        const LLVMBackend::DeclTypeAndValue& field) {
        if (field.Initializer != nullptr)
            return field.Initializer->initializerList();
        return field.BraceInitializer;
}

bool MainListener::FieldHasEmptyCxxBraceInitializer(
        const LLVMBackend::DeclTypeAndValue& field) {
        const bool emptyAssignmentBrace = field.Initializer != nullptr
            && field.Initializer->LeftBrace() != nullptr
            && field.Initializer->initializerList() == nullptr;
        const bool emptyBareBrace = field.HasEmptyBareBraceInitializer;
        const bool emptyBraceList = field.BraceInitializer != nullptr
            && field.BraceInitializer->fieldInit().empty();
        if ((!emptyAssignmentBrace && !emptyBareBrace && !emptyBraceList)
            || field.Pointer || field.ElemPointer
            || field.IsAlias || field.IsArrayView || field.ConstArraySize != 0
            || !field.Rare.get().ConstInnerDimensions.empty())
            return false;
        auto* context = field.Initializer != nullptr
            ? static_cast<antlr4::ParserRuleContext*>(field.Initializer)
            : field.BraceInitializer != nullptr
                ? static_cast<antlr4::ParserRuleContext*>(field.BraceInitializer)
                : field.BraceInitializerContext;
        return Compiler(context)->IsCxxRecord(field.TypeName);
}

// True when a named field under `list` (at any depth) takes a brace list: the shape a global element list refuses.
static bool HasNestedNamedBrace(CFlatParser::InitializerListContext* list) {
        if (list == nullptr) return false;
        for (auto* fi : list->fieldInit())
        {
            if (fi->Identifier() != nullptr && fi->initializerList() != nullptr) return true;
            if (HasNestedNamedBrace(fi->initializerList())) return true;
        }
        return false;
    }

bool MainListener::RejectNestedNamedBraceInitializer(
        CFlatParser::InitializerListContext* list, const std::string& message) {
        if (list == nullptr) return false;
        bool rejected = false;
        for (auto* fi : list->fieldInit())
        {
            if (fi->Identifier() != nullptr && fi->initializerList() != nullptr)
            {
                LogErrorContext(fi, message);
                rejected = true;
            }
            if (fi->initializerList() != nullptr
                && RejectNestedNamedBraceInitializer(fi->initializerList(), message))
                rejected = true;
        }
        return rejected;
    }

bool MainListener::FieldInitIsBraceElement(CFlatParser::FieldInitContext* fi) {
        return fi != nullptr && fi->Identifier() == nullptr && fi->assignmentExpression().empty();
    }

/*
 * One fixed-array slot written as a brace (`T[N] a = { {f = v}, ... }`). The slot is CONSTRUCTED
 * the way the scalar spelling constructs a local - default constructor if the type has one, else
 * zeroed - so the element type's own field defaults survive a partial list; the list itself then
 * goes through EmitFieldInitializer, which is the single place every field-store rule lives.
 */
void MainListener::EmitBraceElementIntoFixedSlot(
        llvm::Value* elemPtr,
        llvm::StructType* elemStructTy,
        const std::string& elemTypeName,
        CFlatParser::FieldInitContext* fi,
        bool rejectFrameBoundReferences) {
        auto* compiler = Compiler(fi);
        auto* list = fi->initializerList();
        const bool emptyList = list == nullptr || list->fieldInit().empty();
        if (emptyList && compiler->GetFunction(elemTypeName) == nullptr
            && HasUninitializedForeignCxxAggregateReferenceMember(elemTypeName, fi))
        {
            LogErrorContext(fi, std::format(
                "reference member must be initialized in C++ aggregate array element '{}'",
                elemTypeName));
            return;
        }
        if (list != nullptr && !list->fieldInit().empty()
            && compiler->IsForeignCxxAggregateClass(elemTypeName)
            && HasForeignCxxAggregateReferenceMember(elemTypeName, fi))
        {
            TryEmitForeignCxxAggregateBraceInit(
                elemTypeName, list, fi, elemPtr, true,
                false, nullptr, rejectFrameBoundReferences);
            return;
        }
        if (list != nullptr && !list->fieldInit().empty()
            && EmitFreshBraceInitializeAggregate(elemPtr, elemTypeName, list, false))
            return;
        // forceRoot: the GetFunction guard is an exact-key lookup, so a namespace walk here
        // would call a same-named sibling type's constructor.
        llvm::Value* seed = compiler->GetFunction(elemTypeName)
            ? compiler->CreateOverloadedFunctionCall(elemTypeName, {}, true)
            : nullptr;
        // A C++ class has no CFlat constructor FUNCTION, so `seed` is null for it and the zero
        // store below left the slot unconstructed (a null vptr on a polymorphic element) while
        // scope exit still destroyed it. Its own default constructor runs here instead.
        if (seed == nullptr && compiler->CxxElementNeedsDefaultConstruction(elemTypeName))
        {
            // An empty `{}` element of a list-constructor-only class is that constructor, n == 0.
            std::string ctorError;
            if (emptyList && compiler->CxxEmptyBraceUsesListCtor(elemTypeName))
                EmitCxxEmptyBraceConstruct(elemPtr, elemTypeName, fi, true);
            else if (!compiler->EmitCxxArrayDefaultConstruction(
                    elemTypeName, elemPtr, elemStructTy, compiler->builder->getInt64(1), ctorError))
                LogErrorContext(fi, ctorError);
        }
        // A static local's slot is a constant GEP into its global, so the element type is stated.
        else if (seed != nullptr && seed->getType() == elemStructTy)
            compiler->CreateAssignment(seed, elemPtr, false, elemStructTy);
        else
            compiler->builder->CreateStore(llvm::Constant::getNullValue(elemStructTy), elemPtr);

        // The element is built: a value of its own list that throws must destroy it.
        if (list != nullptr && !list->fieldInit().empty())
            EmitConstructedFieldOverrides(elemPtr, elemTypeName, list);
    }

/*
 * Build the value of a field whose default is a brace list. Mirrors the local declarator:
 * seed the slot with the field type's OWN default (so its scalar field defaults survive a
 * partial list), then let the named field-inits / container add() calls overwrite on top.
 */
/*
 * Value-initializes the C++ class `typeName` at `slot` from an empty brace: the default
 * constructor when present, else the initializer_list constructor with n == 0 (clang's `{}`).
 * copyListInit refuses an explicit constructor, as copy-list-initialization does.
 */
bool MainListener::EmitCxxEmptyBraceConstruct(
        llvm::Value* slot,
        const std::string& typeName,
        antlr4::ParserRuleContext* braceContext,
        bool copyListInit) {
        auto* compiler = Compiler(braceContext);
        std::vector<LLVMBackend::NamedVariable> elements;
        std::string wrapperName;
        std::string constructorError;
        if (!compiler->RequestCxxDirectBraceConstructor(
                typeName, elements, "{}", copyListInit,
                wrapperName, constructorError))
        {
            if (constructorError.empty())
                constructorError = std::format("C++ class '{}' has no constructor accepting an empty brace list",
                    compiler->DisplayCxxClassName(typeName));
            LogErrorContext(braceContext, constructorError);
            return false;
        }
        LLVMBackend::NamedVariable self;
        self.Primary = slot;
        self.BaseType = slot->getType();
        self.TypeAndValue.TypeName = typeName;
        self.TypeAndValue.Pointer = true;
        self.IsRvalue = true;
        std::vector<LLVMBackend::NamedVariable> wrapperArguments{ self };
        compiler->SetCurrentDebugLocation(braceContext->getStart()->getLine());
        compiler->CreateOverloadedFunctionCall(wrapperName, wrapperArguments);
        return true;
}

// Builds `T{}` at `slot` so named base members can then be stored; a class without `{}` is refused in CFlat's words.
bool MainListener::EmitCxxDesignationSeed(
        llvm::Value* slot,
        const std::string& typeName,
        antlr4::ParserRuleContext* braceContext) {
        auto* compiler = Compiler(braceContext);
        std::vector<LLVMBackend::NamedVariable> elements;
        std::string wrapperName;
        std::string constructorError;
        if (!compiler->RequestCxxDirectBraceConstructor(
                typeName, elements, "{}", true, wrapperName, constructorError))
        {
            // `T{}` also fails on a member whose default constructor is explicit; `T()` still builds it.
            compiler->TryBindCxxImplicitDefaultCtor(typeName, constructorError);
            auto* slotType = compiler->GetDataStructureType(typeName);
            if (slotType != nullptr && compiler->FindCxxDefaultCtor(typeName) != nullptr)
            {
                compiler->SetCurrentDebugLocation(braceContext->getStart()->getLine());
                compiler->builder->CreateStore(llvm::Constant::getNullValue(slotType), slot);
                return compiler->EmitCxxArrayDefaultConstruction(typeName, slot, slotType,
                    compiler->builder->getInt64(1), constructorError);
            }
            LogErrorContext(braceContext, std::format(
                "cannot name an inherited or non-aggregate member in this initializer: '{}' has no default constructor to build it with first",
                compiler->DisplayCxxClassName(typeName)));
            return false;
        }
        return EmitCxxEmptyBraceConstruct(slot, typeName, braceContext, true);
}

bool MainListener::IsCxxEmptyBraceArrayInit(
        const LLVMBackend::TypeAndValue& tv,
        CFlatParser::InitializerListContext* list) {
        if (list == nullptr || list->fieldInit().empty()) return false;
        auto* compiler = Compiler(list);
        if (!compiler->IsCxxRecord(tv.TypeName) || tv.Pointer || tv.ElemPointer || tv.IsAlias
            || tv.IsArrayView || tv.ConstArraySize == 0 || !tv.Rare.get().ConstInnerDimensions.empty())
            return false;
        for (auto* fi : list->fieldInit())
        {
            if (!FieldInitIsBraceElement(fi)) return false;
            auto* nested = fi->initializerList();
            if (nested != nullptr && !nested->fieldInit().empty()) return false;
        }
        return true;
}

llvm::Value* MainListener::ParseFieldDefaultBraceInitializer(
        const std::string& structName,
        const LLVMBackend::DeclTypeAndValue& field,
        CFlatParser::InitializerListContext* list,
        llvm::Value* inPlaceDest) {
        // A declared default is a full expression: its temporaries end here, not at the caller's.
        if (list == nullptr || FieldDefaultBraceList(field) != list)
            return ParseFieldDefaultBraceValue(structName, field, list, inPlaceDest);
        auto* compiler = Compiler(list);
        const auto fieldInitTemps = compiler->MarkOwnedTemps();
        auto* value = ParseFieldDefaultBraceValue(structName, field, list, inPlaceDest);
        compiler->FlushOwnedTempsSince(fieldInitTemps, value);
        return value;
}

llvm::Value* MainListener::ParseFieldDefaultBraceValue(
        const std::string& structName,
        const LLVMBackend::DeclTypeAndValue& field,
        CFlatParser::InitializerListContext* list,
        llvm::Value* inPlaceDest) {
    // The list is a full expression too: `I i = {.id = g++};` lands its ++ here.
    FullExpressionPostfixScope fieldPostfix(this, list != nullptr && ExpressionHasPostfixIncDec(list));
        auto* braceContext = list != nullptr
            ? static_cast<antlr4::ParserRuleContext*>(list)
            : field.Initializer != nullptr
                ? static_cast<antlr4::ParserRuleContext*>(field.Initializer)
                : field.BraceInitializerContext;
        if (braceContext == nullptr) return nullptr;
        auto* compiler = Compiler(braceContext);
        FieldDefaultScopeGuard defaultScope(compiler);
        const bool isFieldDeclarationDefault = (list != nullptr
                && FieldDefaultBraceList(field) == list)
            || (list == nullptr && FieldHasEmptyCxxBraceInitializer(field));
        const bool emptyCxxBrace = compiler->IsCxxRecord(field.TypeName)
            && !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && field.Rare.get().ConstInnerDimensions.empty()
            && ((list != nullptr && list->fieldInit().empty())
                || (list == nullptr && FieldHasEmptyCxxBraceInitializer(field)));
        if (emptyCxxBrace)
        {
            auto* fieldType = compiler->GetDataStructureType(field.TypeName);
            if (fieldType == nullptr) return nullptr;
            const bool constructInPlace = inPlaceDest != nullptr
                && compiler->pendingCxxSretDest_ == inPlaceDest
                && compiler->pendingCxxSretTypeName_ == field.TypeName;
            llvm::Value* slot = constructInPlace ? inPlaceDest : compiler->CreateAlloca(fieldType);
            const bool copyListInit = field.Initializer != nullptr
                && field.Initializer->LeftBrace() != nullptr;
            if (!EmitCxxEmptyBraceConstruct(slot, field.TypeName, braceContext, copyListInit))
                return nullptr;
            if (constructInPlace)
            {
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                compiler->pendingCxxSretReturn_ = false;
                compiler->pendingCxxSretForFixedArray_ = false;
                return nullptr;
            }
            return compiler->builder->CreateLoad(
                fieldType, slot, structName + "_" + field.VariableName + "_braceinit");
        }
        // A designated default builds the C++ aggregate in place too, not field by field.
        if (list != nullptr && !list->fieldInit().empty()
            && !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && field.Rare.get().ConstInnerDimensions.empty()
            && compiler->IsForeignCxxAggregateClass(field.TypeName)
            && ((IsDesignatedList(list) && compiler->CxxAggregateBracesBuildInPlace(field.TypeName)
                    && !CxxDesignationNeedsFieldPath(field.TypeName, list->fieldInit(), braceContext))
                || HasForeignCxxAggregateReferenceMember(field.TypeName, braceContext)))
        {
            auto* fieldType = compiler->GetDataStructureType(field.TypeName);
            if (fieldType == nullptr) return nullptr;
            const bool constructInPlace = inPlaceDest != nullptr
                && compiler->pendingCxxSretDest_ == inPlaceDest
                && compiler->pendingCxxSretTypeName_ == field.TypeName;
            llvm::Value* slot = constructInPlace ? inPlaceDest
                : compiler->CreateAlloca(fieldType);
            const bool copyListInit = field.Initializer != nullptr
                && field.Initializer->LeftBrace() != nullptr;
            if (!TryEmitForeignCxxAggregateBraceInit(
                field.TypeName, list, braceContext, slot, copyListInit,
                false, nullptr, isFieldDeclarationDefault))
                return nullptr;
            if (constructInPlace)
            {
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                compiler->pendingCxxSretReturn_ = false;
                compiler->pendingCxxSretForFixedArray_ = false;
                return nullptr;
            }
            return compiler->builder->CreateLoad(
                fieldType, slot, structName + "_" + field.VariableName + "_braceinit");
        }
        // A designated member of a base: build `T{}`, then store the named values, as a declaration does.
        if (list != nullptr && !field.Pointer && !field.ElemPointer && !field.IsAlias && !field.IsArrayView
            && field.ConstArraySize == 0 && field.Rare.get().ConstInnerDimensions.empty()
            && CxxDesignatedFieldPathNeedsSeed(field.TypeName, list, braceContext))
        {
            auto* fieldType = compiler->GetDataStructureType(field.TypeName);
            if (fieldType == nullptr) return nullptr;
            const bool constructInPlace = inPlaceDest != nullptr
                && compiler->pendingCxxSretDest_ == inPlaceDest
                && compiler->pendingCxxSretTypeName_ == field.TypeName;
            llvm::Value* slot = constructInPlace ? inPlaceDest : compiler->CreateAlloca(fieldType);
            if (constructInPlace)
            {
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                compiler->pendingCxxSretReturn_ = false;
                compiler->pendingCxxSretForFixedArray_ = false;
            }
            if (!EmitCxxDesignationSeed(slot, field.TypeName, braceContext)) return nullptr;
            EmitConstructedFieldOverrides(slot, field.TypeName, list, false, nullptr);
            return constructInPlace ? nullptr : compiler->builder->CreateLoad(
                fieldType, slot, structName + "_" + field.VariableName + "_braceinit");
        }
        const std::string displayStructName = SpellType(*compiler,
            LLVMBackend::TypeAndValue{ .TypeName = structName });
        // A 'T[]' VIEW field: the local spelling infers backing storage a field cannot outlive,
        // so a list with values is rejected ('{}' parses to no initializerList and never gets here).
        if (field.IsArrayView) {
            if (!list->fieldInit().empty())
                LogArrayViewFieldBraceInitReject(list,
                    std::format("{}.{}", SpellType(*compiler,
                        LLVMBackend::TypeAndValue{ .TypeName = structName }), field.VariableName),
                    SpellType(*compiler, field), field.ElemPointer);
            return nullptr;
        }
        if (field.ConstArraySize > 0)
            return EmitFieldDefaultFixedArrayBrace(
                structName, field, list, nullptr, isFieldDeclarationDefault, inPlaceDest);

        bool isCoreUniqueField = compiler->IsCoreUniqueType(field.TypeName)
            && !field.Pointer;
        if (isCoreUniqueField)
        {
            std::string pointee = MangledGenericArgument(*compiler, field.TypeName);
            const bool hasAlignedWrapperType = field.AllocAlignValue != 0;
            const std::string pointeeSpelling = "unique "
                + SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = pointee })
                + (compiler->IsInterfaceType(pointee) ? "" : "*");
            const std::string typeText = hasAlignedWrapperType
                ? SpellType(*compiler, field) : pointeeSpelling;
            LogPointerBraceInitReject(list,
                std::format("field '{}.{}'", displayStructName, field.VariableName),
                hasAlignedWrapperType ? field.TypeName : pointee, typeText,
                hasAlignedWrapperType ? false : CanSuggestAllocation(list, field), true);
            return nullptr;
        }

        bool isContainer = MangledBase(field.TypeName) == "list"
            || MangledBase(field.TypeName) == "array"
            || MangledBase(field.TypeName) == "dictionary";
        auto* fieldType = compiler->GetDataStructureType(field.TypeName);
        // Mirrors the two declarator scopes, in their order: a non-struct non-container type
        // first (a POINTER's TypeName is the pointee, so it is a struct and falls through).
        if (!isContainer && fieldType == nullptr)
            LogNonAggregateBraceInitReject(list,
                std::format("{}.{}", SpellType(*compiler,
                    LLVMBackend::TypeAndValue{ .TypeName = structName }), field.VariableName),
                SpellType(*compiler, field));
        if (field.Pointer || field.ElemPointer)
            LogPointerBraceInitReject(list,
                std::format("field '{}.{}'", displayStructName, field.VariableName),
                SpellType(*compiler, field), DescribePointerDeclType(field),
                CanSuggestAllocation(list, field),
                field.IsUnique);
        if (fieldType == nullptr) return nullptr;

        // An armed sret slot: the seed constructor builds straight into it, so the list edits the
        // field in place. A separate temp here would be dropped by the caller (initializedInPlace).
        const bool seedInPlace = inPlaceDest != nullptr
            && compiler->pendingCxxSretDest_ == inPlaceDest
            && compiler->GetFunction(field.TypeName) != nullptr;
        const bool freshBraceInit = CanFreshBraceInitializeAggregate(field.TypeName, list);
        llvm::Value* slot = (seedInPlace || (freshBraceInit && inPlaceDest != nullptr))
            ? inPlaceDest : compiler->CreateAlloca(fieldType);
        if (freshBraceInit)
        {
            if (!EmitFreshBraceInitializeAggregate(slot, field.TypeName, list))
                return nullptr;
            if (seedInPlace)
            {
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                compiler->pendingCxxSretReturn_ = false;
                compiler->pendingCxxSretForFixedArray_ = false;
            }
            else if (inPlaceDest != nullptr && compiler->pendingCxxSretDest_ == inPlaceDest)
            {
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                compiler->pendingCxxSretReturn_ = false;
                compiler->pendingCxxSretForFixedArray_ = false;
            }
        }
        else if (seedInPlace)
            compiler->CreateOverloadedFunctionCall(field.TypeName, {}, true);
        else
        {
            llvm::Value* seed = nullptr;
            // forceRoot: the GetFunction guard is an exact-key lookup, so a namespace walk here
            // would call a same-named sibling type's constructor.
            if (compiler->GetFunction(field.TypeName))
                seed = compiler->CreateOverloadedFunctionCall(field.TypeName, {}, true);
            if (seed == nullptr || seed->getType() != fieldType)
                seed = llvm::Constant::getNullValue(fieldType);
            compiler->builder->CreateStore(seed, slot);
        }

        // An empty list built by the seed constructor in place has no named fields to apply.
        if (!freshBraceInit && !(seedInPlace && list == nullptr)
            && !TryEmitContainerInitializer(slot, field, list))
            EmitFieldInitializer(slot, field.TypeName, list);
        if (seedInPlace || (freshBraceInit && inPlaceDest != nullptr))
            return nullptr;
        return compiler->builder->CreateLoad(
            fieldType, slot, structName + "_" + field.VariableName + "_braceinit");
    }

/*
 * The fixed-array arm of a field default's brace list. Mirrors the LOCAL declarator's
 * array-brace split (MainListener_Declarations.cpp ~2828) arm for arm, but writes into a
 * slot alloca and hands the loaded '[N x T]' aggregate back for the CreateInsertValue.
 */
llvm::Value* MainListener::EmitFieldDefaultFixedArrayBrace(
        const std::string& structName,
        const LLVMBackend::DeclTypeAndValue& field,
        CFlatParser::InitializerListContext* list,
        llvm::Value** outSlot,
        bool rejectFrameBoundReferences,
        llvm::Value* inPlaceDest) {
        auto* compiler = Compiler(list);
        const std::string displayStructName = SpellType(*compiler,
            LLVMBackend::TypeAndValue{ .TypeName = structName });
        auto* arrTy = llvm::dyn_cast<llvm::ArrayType>(compiler->GetType(field));
        if (arrTy == nullptr) return nullptr;
        // An armed field slot: the elements are built there, never in a temporary that is copied.
        const bool constructInPlace = inPlaceDest != nullptr
            && compiler->pendingCxxSretDest_ == inPlaceDest;
        if (constructInPlace)
        {
            compiler->pendingCxxSretDest_ = nullptr;
            compiler->pendingCxxSretTypeName_.clear();
            compiler->pendingCxxSretReturn_ = false;
            compiler->pendingCxxSretForFixedArray_ = false;
        }

        // Positional ({v0, v1}) vs value-init ({} / {field=v}) - an element carrying no
        // field name is what distinguishes them, exactly as the declarator decides it.
        bool positional = false;
        for (auto* fi : list->fieldInit())
            if (fi->Identifier() == nullptr
                && (fi->assignmentExpression().size() == 1 || FieldInitIsBraceElement(fi)))
            { positional = true; break; }
        bool emptyList = list->fieldInit().empty();

        std::string path = std::format("{}.{}", structName, field.VariableName);
        const std::string displayPath = displayStructName + "." + field.VariableName;
        auto* slot = constructInPlace ? inPlaceDest
            : compiler->AllocaAtEntry(arrTy, nullptr, path + "_arrbrace");
        if (outSlot != nullptr) *outSlot = slot;
        compiler->builder->CreateStore(llvm::Constant::getNullValue(arrTy), slot);

        auto structData = compiler->GetDataStructure(field.TypeName);
        if (positional)
        {
            EmitPositionalFixedArrayIntoSlot(
                path, field, list, slot, false, rejectFrameBoundReferences);
        }
        else if (!emptyList && field.Pointer)
        {
            // 'S*[N] a = {f=v}' - the seed is an 'S' memcpy'd over each POINTER slot, so the
            // field values would become the element addresses.
            LogPointerBraceInitReject(list, std::format("array element of field '{}'", displayPath),
                SpellType(*compiler, field), DescribePointerDeclType(field),
                CanSuggestAllocation(list, field),
                field.IsUnique);
        }
        else if (!emptyList && structData.StructType == nullptr)
        {
            LogErrorContext(list, std::format(
                "array value-initializer '= {{}}' requires a struct element type, '{}' is not a struct",
                SpellType(*compiler, field)));
        }
        else if (!field.Pointer && structData.StructType != nullptr)
        {
            // Value-init: build one default-constructed element, apply the named field
            // overrides onto it, then memcpy that seed into every slot.
            EmitFieldDefaultArraySplat(field, list, slot, arrTy, structData.StructType);
        }
        if (constructInPlace) return nullptr;
        return compiler->builder->CreateLoad(arrTy, slot, path + "_braceinit");
    }

/*
 * Value-init an array whose element type OWNS a resource, one slot at a time. A single seed
 * memcpy'd over every slot aliases one resource into all N and double-frees at teardown, so
 * each slot gets its own construction and its own copy of the named overrides. Shared by the
 * local declarator arm and the field-default arm; the walk is the one the `= default` arm and
 * the destruction path already use, so the traversals cannot drift.
 */
/*
 * Run the default constructor of one fixed-array element and store it in the slot. A lowered
 * struct (a C++ field that is not trivially relocatable) is constructed in the slot itself through
 * the sret destination, never stored as a relocated value.
 */
static llvm::Value* ConstructDefaultArrayElement(LLVMBackend* compiler, const std::string& typeName,
                                                 llvm::Value* elemPtr, bool forceRoot)
{
        const bool nativeCtorSret = compiler->IsNativeValueConstructor(
            typeName, LLVMBackend::TypeAndValue{ .TypeName = typeName }, {});
        const bool armElemSret = (compiler->IsLoweredCFlatOnlyStruct(typeName)
            && compiler->ReturnsViaInPlaceSret(typeName)) || nativeCtorSret;
        if (armElemSret)
        {
            compiler->pendingCxxSretDest_ = elemPtr;
            compiler->pendingCxxSretTypeName_ = typeName;
            compiler->pendingCxxSretForFixedArray_ = true;
        }
        llvm::Value* elem = compiler->CreateOverloadedFunctionCall(typeName, {}, forceRoot);
        const bool builtInPlace = armElemSret && compiler->pendingCxxSretDest_ == nullptr;
        if (armElemSret)
        {
            compiler->pendingCxxSretDest_ = nullptr;
            compiler->pendingCxxSretTypeName_.clear();
            compiler->pendingCxxSretForFixedArray_ = false;
        }
        // A zero-offset GEP of a global array can fold back to the GlobalVariable; carry the
        // constructor's element type so CreateAssignment does not mistake the slot for the array.
        if (elem != nullptr && !builtInPlace)
        {
            LLVMBackend::NativeBraceScope braceScope(*compiler);
            compiler->CreateAssignment(elem, elemPtr, false, elem->getType());
        }
        return elem;
}

void MainListener::EmitArrayValueInitSlots(
        llvm::Value* arrAlloc,
        llvm::StructType* elemTy,
        const LLVMBackend::TypeAndValue& tv,
        CFlatParser::InitializerListContext* list,
        bool forceRoot,
        antlr4::ParserRuleContext* emptyBraceCtx) {
        auto* compiler = Compiler();
        if (arrAlloc == nullptr || elemTy == nullptr) return;

        // Total slots: the outer extent times every inner dimension (T[N][M] is N*M elements).
        uint64_t n = tv.ConstArraySize;
        for (uint64_t d : tv.Rare.get().ConstInnerDimensions) n *= d;
        if (n == 0) return;

        antlr4::ParserRuleContext* errorContext = list != nullptr ? list : emptyBraceCtx;
        if (errorContext != nullptr && compiler->GetFunction(tv.TypeName) == nullptr
            && HasUninitializedForeignCxxAggregateReferenceMember(tv.TypeName, errorContext))
        {
            LogErrorContext(errorContext, std::format(
                "reference member must be initialized in C++ aggregate array element '{}'",
                tv.TypeName));
            return;
        }

        // `T[N] a = {};` on a C++-class element value-initializes each element, which for a
        // nontrivial default constructor means calling it - not storing N zeroed slots.
        if (compiler->GetFunction(tv.TypeName) == nullptr
            && compiler->CxxElementNeedsDefaultConstruction(tv.TypeName))
        {
            // A list-only class has no default constructor: each empty `{}` element takes the
            // initializer_list constructor with n == 0, as the global and positional forms do.
            const bool emptyList = list == nullptr || list->fieldInit().empty();
            std::string ctorError;
            if (emptyList && compiler->CxxEmptyBraceUsesListCtor(tv.TypeName))
            {
                compiler->EmitArrayConstructionWalk(
                    arrAlloc, elemTy, n, tv.TypeName,
                    [&](llvm::Value* elemPtr)
                    {
                        EmitCxxEmptyBraceConstruct(elemPtr, tv.TypeName, emptyBraceCtx, true);
                    });
            }
            else if (!compiler->EmitCxxArrayDefaultConstruction(
                    tv.TypeName, arrAlloc, elemTy, compiler->builder->getInt64(n), ctorError))
            {
                if (list != nullptr) LogErrorContext(list, ctorError);
                else compiler->LogErrorMessage("{}", { ctorError });
            }
            // A named-field list still applies per element, exactly as before the ctor ran; all
            // N elements are built by then.
            if (list != nullptr && !list->fieldInit().empty())
            {
                LLVMBackend::UnwindPartialScope builtElements(*compiler);
                compiler->NoteUnwindArrayPrefix(arrAlloc, elemTy, compiler->builder->getInt64(n),
                                                tv.TypeName);
                compiler->EmitFixedArrayElementWalk(
                    *compiler->builder, arrAlloc, elemTy, n,
                    [&](llvm::Value* elemPtr) { EmitFieldInitializer(elemPtr, tv.TypeName, list); });
            }
            return;
        }

        compiler->EmitArrayConstructionWalk(
            arrAlloc, elemTy, n, tv.TypeName,
            [&](llvm::Value* elemPtr)
            {
                if (list != nullptr && !list->fieldInit().empty()
                    && EmitFreshBraceInitializeAggregate(elemPtr, tv.TypeName, list, false))
                    return;
                llvm::Value* elem = compiler->GetFunction(tv.TypeName)
                    ? ConstructDefaultArrayElement(compiler, tv.TypeName, elemPtr, forceRoot)
                    : nullptr;
                if (elem == nullptr)
                    compiler->builder->CreateStore(llvm::Constant::getNullValue(elemTy), elemPtr);
                // Built: the named overrides below may throw.
                compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot, elemPtr,
                                            tv.TypeName);
                if (list != nullptr && !list->fieldInit().empty())
                    EmitFieldInitializer(elemPtr, tv.TypeName, list);
            });
    }

void MainListener::EmitFieldDefaultArraySplat(
        const LLVMBackend::DeclTypeAndValue& field,
        CFlatParser::InitializerListContext* list,
        llvm::Value* slot,
        llvm::ArrayType* arrTy,
        llvm::StructType* elemTy) {
        auto* compiler = Compiler(list);
        if (elemTy == nullptr) return;

        // A C++ element joins the per-slot path: the seed-and-memcpy arm below neither runs the
        // class's default constructor nor copy-constructs the replicas.
        if (compiler->IsOwningValueType(field.TypeName)
            || compiler->CxxElementNeedsDefaultConstruction(field.TypeName)
            || compiler->HasForeignNontrivialCxxField(field.TypeName))
        {
            EmitArrayValueInitSlots(slot, elemTy, field, list, true, list);
            return;
        }

        auto* seedAlloc = compiler->AllocaAtEntry(elemTy, nullptr, "fieldarrayseed");
        compiler->builder->CreateStore(llvm::Constant::getNullValue(elemTy), seedAlloc);
        // forceRoot: the GetFunction guard is an exact-key lookup, so a namespace walk here
        // would call a same-named sibling type's constructor.
        if (compiler->GetFunction(field.TypeName))
        {
            llvm::Value* seedVal = compiler->CreateOverloadedFunctionCall(field.TypeName, {}, true);
            if (seedVal && seedVal->getType() == elemTy)
                compiler->builder->CreateStore(seedVal, seedAlloc);
        }
        if (!list->fieldInit().empty())
            EmitFieldInitializer(seedAlloc, field.TypeName, list);

        const auto& dl = compiler->module->getDataLayout();
        uint64_t elemBytes = dl.getTypeAllocSize(elemTy);
        llvm::Value* zero = compiler->builder->getInt32(0);
        for (uint64_t i = 0; i < field.ConstArraySize; i++)
        {
            llvm::Value* idx = compiler->builder->getInt32((uint32_t)i);
            auto* elemPtr = compiler->builder->CreateInBoundsGEP(arrTy, slot, { zero, idx }, "arrelem");
            compiler->builder->CreateMemCpy(elemPtr, llvm::MaybeAlign(), seedAlloc, llvm::MaybeAlign(), elemBytes);
        }
    }

void MainListener::RejectCodeValueIntoDataSlot(antlr4::ParserRuleContext* ctx,
                                     const LLVMBackend::NamedVariable& src,
                                     const LLVMBackend::TypeAndValue& dest,
                                     const std::string& role,
                                     const std::string& what) {
        auto* compiler = Compiler(ctx);
        if (!compiler->CodeValueIntoDataDestination(src, dest)) return;
        LogErrorContext(ctx, compiler->DescribeCodeValueIntoData(
            CodeValueDestSpelling(dest), role, CodeValueCastAdvice(dest), what));
    }

bool MainListener::RejectStringLiteralIntoStructPointer(antlr4::ParserRuleContext* ctx,
                                     const LLVMBackend::TypeAndValue& destTV,
                                     llvm::Value* right,
                                     const std::string& destDesc) {
        auto* compiler = Compiler(ctx);
        if (!compiler->IsStringLiteralIntoStructPointer(destTV, right)) return false;
        LogErrorContext(ctx, compiler->DescribeStringLiteralIntoStructPointer(destTV, destDesc));
        return true;
    }

bool MainListener::RejectImplicitPrimitiveToPointer(
    antlr4::ParserRuleContext* ctx, const LLVMBackend::TypeAndValue& target,
    const LLVMBackend::NamedVariable& rhsNV, llvm::Value* value, const std::string& action,
    const std::string& destination) {
        auto* compiler = Compiler(ctx);
        if (!compiler->IsImplicitPrimitiveToPointer(target, rhsNV, value)) return false;
        LogErrorContext(ctx, compiler->DescribeImplicitPrimitiveToPointer(
            target, rhsNV, value, action, destination));
        return true;
    }

void MainListener::RejectNewPointerSlotDepthMismatch(
    antlr4::ParserRuleContext* ctx, const LLVMBackend::NamedVariable& sourceNV,
    const LLVMBackend::TypeAndValue& target) {
        const auto& source = sourceNV.TypeAndValue;
        if (!source.Pointer || !source.ElemPointer || source.IsArrayView || !target.Pointer)
            return;
        auto* compiler = Compiler(ctx);
        if (!sourceNV.IsOwning && !compiler->IsOwnedNewTemp(sourceNV.Primary)) return;
        const int sourceDepth = source.PointerDepth > 0 ? source.PointerDepth : 2;
        const int targetDepth = target.ValuePointerDepth();
        if (sourceDepth == targetDepth || source.TypeName != target.TypeName) return;
        LogErrorContext(ctx, std::format("cannot convert '{}' to '{}' implicitly: the pointer depths differ",
            SpellType(*compiler, source), SpellType(*compiler, target)));
    }

bool MainListener::RejectUnusableFieldCopy(antlr4::ParserRuleContext* ctx,
        const LLVMBackend::NamedVariable& source, const LLVMBackend::TypeAndValue& field,
        const std::string& fieldName) {
        auto* compiler = Compiler(ctx);
        if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsAlias
            || field.ConstArraySize != 0 || source.TypeAndValue.Pointer
            || source.TypeAndValue.ConstArraySize != 0
            || ((source.IsRvalue || source.Storage == nullptr) && !source.IsExplicitMove)
            || compiler->ResolveTypeAlias(source.TypeAndValue.TypeName)
                != compiler->ResolveTypeAlias(field.TypeName))
            return false;
        // `f = move s` / a consumed last use move-constructs the field.
        const bool moved = source.IsExplicitMove || source.UncopyableStructLastUse;
        const std::string why = compiler->CxxCopyInitRefusal(field.TypeName,
            !moved && compiler->CxxConstReceiverKind(source) != 0, moved,
            LLVMBackend::CxxCopyInitSite::Field, fieldName);
        if (why.empty()) return false;
        LogCopyInitRefusalContext(compiler, ctx, why);
        return true;
}

bool MainListener::RejectUnusableElementCopy(antlr4::ParserRuleContext* ctx,
        const LLVMBackend::NamedVariable& source, const LLVMBackend::TypeAndValue& element,
        size_t index, const std::string& arrayName) {
        auto* compiler = Compiler(ctx);
        if (element.Pointer || element.ElemPointer || element.IsArrayView || source.TypeAndValue.Pointer
            || ((source.IsRvalue || source.Storage == nullptr) && !source.IsExplicitMove)
            || compiler->ResolveTypeAlias(source.TypeAndValue.TypeName)
                != compiler->ResolveTypeAlias(element.TypeName))
            return false;
        // `{ move s }` / a consumed last use move-constructs the element.
        const bool moved = source.IsExplicitMove || source.UncopyableStructLastUse;
        const std::string why = compiler->CxxCopyInitRefusal(element.TypeName,
            !moved && compiler->CxxConstReceiverKind(source) != 0, moved,
            LLVMBackend::CxxCopyInitSite::Element, std::to_string(index), arrayName);
        if (why.empty()) return false;
        LogCopyInitRefusalContext(compiler, ctx, why);
        return true;
}

bool MainListener::RejectMultiDimArrayElementPointer(
    antlr4::ParserRuleContext* ctx, const LLVMBackend::TypeAndValue& source,
    const LLVMBackend::TypeAndValue& target, const std::string& sourceName) {
        auto* compiler = Compiler(ctx);
        if (!compiler->IsMultiDimArrayElementPointerStore(source, target)) return false;
        // SpellType drops array dimensions: spell `T[N][M]` here.
        std::string spelled = SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = source.TypeName })
            + std::format("[{}]", source.ConstArraySize);
        for (uint64_t inner : source.Rare.get().ConstInnerDimensions) spelled += std::format("[{}]", inner);
        LogErrorContext(ctx, std::format("cannot convert '{}' to '{}': a multi-dimensional array "
            "decays to a pointer to its first row. Use '&{}[0][0]' or an explicit cast",
            spelled, (target.PointeeConstBit() ? "const " : "") + SpellType(*compiler, target),
            sourceName.empty() ? std::string("a") : sourceName));
        return true;
    }

bool MainListener::RejectConstDiscardingConversion(
    antlr4::ParserRuleContext* ctx, const LLVMBackend::NamedVariable& source, llvm::Value* value,
    const LLVMBackend::TypeAndValue& target) {
        std::string from, to;
        if (RejectMultiDimArrayElementPointer(ctx, source.TypeAndValue, target,
                source.TypeAndValue.VariableName))
            return true;
        // A store judges a C++ class pointer's pointee const like a call does (PTRCONST): a const
        // result into a mutable `T*` is refused even for the same class.
        if (Compiler(ctx)->ConversionDiscardsConst(value, source.TypeAndValue, target, from, to,
                false, true))
        {
            LogErrorContext(ctx, std::format("cannot convert '{}' to '{}': the conversion discards const. "
                "Use an explicit cast if the object is really writable", from, to));
            return true;
        }
        if (Compiler(ctx)->ConversionDiscardsVolatile(source.TypeAndValue, target, from, to))
        {
            LogErrorContext(ctx, std::format("cannot convert '{}' to '{}': the conversion discards volatile "
                "qualifier of its pointee", from, to));
            return true;
        }
        return false;
    }

bool MainListener::RejectImplicitPointerToNumber(
    antlr4::ParserRuleContext* ctx, const LLVMBackend::TypeAndValue& target,
    const LLVMBackend::NamedVariable& rhsNV, llvm::Value* value, const std::string& action,
    const std::string& destination) {
        auto* compiler = Compiler(ctx);
        if (!compiler->IsImplicitPointerToNumber(target, rhsNV, value)) return false;
        LogErrorContext(ctx, compiler->DescribeImplicitPointerToNumber(
            target, rhsNV, value, action, destination));
        return true;
    }

bool MainListener::CanSuggestAllocation(antlr4::ParserRuleContext* ctx, const LLVMBackend::TypeAndValue& tv) {
        return !tv.ElemPointer && tv.TypeName != "void"
            && Compiler(ctx)->GetDataStructureType(tv.TypeName) != nullptr;
    }

void MainListener::LogEmptyBraceOnPointerReject(
        antlr4::ParserRuleContext* ctx,
        const std::string& what,
        const LLVMBackend::TypeAndValue& tv) {
        std::string alloc = CanSuggestAllocation(ctx, tv)
            ? std::format(", or 'new {}()' for a pointer to a real object",
                SpellType(*Compiler(ctx), tv))
            : "";
        LogErrorContext(ctx, std::format(
            "empty brace initializer '{{}}' is AMBIGUOUS on the POINTER {} of type '{}' - it could "
            "mean the null pointer, or a pointer to a default-constructed '{}'; write '= default' "
            "(valid for any type, including a generic parameter substituted to a pointer) or "
            "'nullptr'{}",
            what, DescribePointerDeclType(tv), SpellType(*Compiler(ctx), tv), alloc));
    }

bool MainListener::EmitDeferredLoweredMoveIntoField(
        llvm::Value* slot,
        const std::string& typeName,
        const LLVMBackend::NamedVariable& rightNV,
        CFlatParser::MoveExpressionContext* moveSite,
        bool destinationIsFresh,
        const LLVMBackend::OwnedTempMark& ownedTempMark) {
    auto* compiler = Compiler();
    const auto& srcTV = rightNV.TypeAndValue;
    llvm::Value* producedSlot = rightNV.Primary != nullptr
        ? compiler->LoweredSretTempOf(rightNV.Primary, compiler->GetType(srcTV)) : nullptr;
    const bool moveCallTemp = moveSite != nullptr && producedSlot != nullptr
        && (rightNV.Storage == nullptr || rightNV.Storage == producedSlot);
    const bool namedMove = srcTV.IsMove && rightNV.Storage != nullptr && !moveCallTemp;
    if (slot == nullptr || (!moveCallTemp && !namedMove)
        || (rightNV.Storage != nullptr && rightNV.Storage == slot)
        || srcTV.Pointer || srcTV.ElemPointer || srcTV.IsArrayView || srcTV.ConstArraySize != 0
        || compiler->ResolveTypeAlias(srcTV.TypeName) != compiler->ResolveTypeAlias(typeName))
        return false;
    if (moveCallTemp && !compiler->IsOwnedStructTempSince(ownedTempMark, producedSlot))
        compiler->RegisterOwnedStructTemp(producedSlot, typeName);
    // An update replaces the seeded value, so its destructor runs first (as in the element path).
    if (!destinationIsFresh)
        if (auto* dtor = compiler->GetOrCreateFullDestructor(typeName))
            compiler->EmitReplacementDestructor(dtor, slot, typeName);
    // Re-arm the moved-from source first, so a throwing move ctor still unwinds it.
    if (namedMove)
    {
        const std::string movedName = compiler->FindVariableNameByStorage(rightNV.Storage);
        if (!movedName.empty()) compiler->MarkVariableNotExplicitlyMovedNull(movedName);
        compiler->EmitCxxCopyOrMoveConstruct(typeName, slot, rightNV.Storage,
            /*useMove*/ true, "into a struct field");
    }
    else
    {
        auto sourceNV = rightNV;
        sourceNV.TypeAndValue.IsMove = true;
        sourceNV.IsExplicitMove = true;
        sourceNV.IsRvalue = true;
        auto* sourceValue = sourceNV.Primary != nullptr ? sourceNV.Primary : LoadNamedVariable(sourceNV);
        if (sourceValue == nullptr || !EmitLoweredValueIntoSlot(compiler, typeName, slot,
                sourceNV, sourceValue, moveSite, "into a struct field"))
            return false;
    }
    compiler->FlushOwnedTempsSince(ownedTempMark, nullptr, nullptr);
    if (destinationIsFresh && compiler->HasNonTrivialDestructor(typeName))
        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot, slot, typeName);
    return true;
}

bool MainListener::BuildTupleClassElementInPlace(llvm::Value* stage, const std::string& tupleName,
        size_t index, CFlatParser::TupleConstructEntryContext* entry,
        const LLVMBackend::TypeAndValue& field,
        std::vector<LLVMBackend::NamedVariable>& elementRecords)
{
        auto* compiler = Compiler(entry);
        auto* assign = entry->assignmentExpression();
        const auto& sd = compiler->GetDataStructure(tupleName);
        const std::string fieldName = "item_" + std::to_string(index);
        unsigned fieldIndex = 0;
        while (fieldIndex < sd.StructFields.size()
            && sd.StructFields[fieldIndex].VariableName != fieldName)
            ++fieldIndex;
        if (assign == nullptr || fieldIndex == sd.StructFields.size()) return false;
        const std::string& typeName = field.TypeName;
        auto* slot = compiler->CreateCxxFieldGEP(sd, stage, fieldIndex, fieldName + "_tuple_init");
        auto ownedTempMark = compiler->MarkOwnedTemps();
        compiler->lastCxxRetTemp_ = nullptr;
        compiler->lastCxxRetValue_ = nullptr;
        LLVMBackend::NamedVariable rightNV;
        bool builtInPlace = false;
        if (SoleTernaryExpression(assign) != nullptr)
        {
            // Each selected arm is built in the field (C++17 guaranteed elision), as for a declaration.
            compiler->pendingCxxTernaryDeclDest_ = slot;
            compiler->pendingCxxTernaryDeclTypeName_ = typeName;
            compiler->pendingCxxTernaryDeclConsumed_ = false;
            compiler->pendingCxxTernaryDeclFailed_ = false;
            rightNV = ParseAssignmentExpressionNamed(assign);
            const bool consumed = compiler->pendingCxxTernaryDeclConsumed_;
            const bool failed = compiler->pendingCxxTernaryDeclFailed_;
            compiler->pendingCxxTernaryDeclDest_ = nullptr;
            compiler->pendingCxxTernaryDeclTypeName_.clear();
            compiler->pendingCxxTernaryDeclConsumed_ = false;
            compiler->pendingCxxTernaryDeclFailed_ = false;
            if (failed)
            {
                compiler->lastCxxRetTemp_ = nullptr;
                compiler->lastCxxRetValue_ = nullptr;
                LogErrorContext(entry, std::format(
                    "cannot initialize C++ class '{}' from this expression; use '{}(args)', a '{}' "
                    "lvalue, or 'move <{}> lvalue' in each arm",
                    compiler->DisplayCxxClassName(typeName), compiler->DisplayCxxClassName(typeName),
                    compiler->DisplayCxxClassName(typeName), compiler->DisplayCxxClassName(typeName)));
                return false;
            }
            builtInPlace = consumed;
        }
        else
        {
            const bool armSret = (compiler->ReturnsViaInPlaceSret(typeName)
                    || compiler->IsNativeValueConstructor(typeName,
                        LLVMBackend::TypeAndValue{ .TypeName = typeName }, {}))
                && FieldInitializerIsSingleCall(assign);
            if (armSret)
            {
                compiler->pendingCxxSretDest_ = slot;
                compiler->pendingCxxSretTypeName_ = typeName;
                compiler->pendingCxxSretReturn_ = true;
                compiler->pendingCxxSretForFixedArray_ = true;
            }
            const void* callSite = armSret ? nullptr : CxxSretElementCallSite(assign, typeName);
            std::optional<CxxSretResultSlotScope> callSlot;
            if (callSite != nullptr) callSlot.emplace(compiler, true, callSite, slot, typeName);
            auto* moveExpr = TopLevelMoveExpression(assign);
            LLVMBackend::DeclTypeAndValue declField;
            static_cast<LLVMBackend::TypeAndValue&>(declField) = field;
            const bool loweredMove = moveExpr != nullptr && IsLoweredMoveFieldTarget(compiler, declField);
            if (loweredMove)
            {
                LoweredBraceMoveScope deferMove(*this, moveExpr, typeName, slot);
                rightNV = ParseAssignmentExpressionNamed(assign);
            }
            else
                rightNV = ParseAssignmentExpressionNamed(assign);
            builtInPlace = (armSret && compiler->pendingCxxSretDest_ == nullptr)
                || (callSlot.has_value() && callSlot->Consumed());
            callSlot.reset();
            if (armSret)
            {
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                compiler->pendingCxxSretReturn_ = false;
                compiler->pendingCxxSretForFixedArray_ = false;
            }
            if (!builtInPlace && loweredMove
                && EmitDeferredLoweredMoveIntoField(slot, typeName, rightNV, moveExpr, true, ownedTempMark))
            {
                elementRecords.push_back(rightNV);
                return true;
            }
        }
        // A subobject of a class temporary (`mk().a`) or an unconsumed temporary is an xvalue of
        // the field class: it move-constructs the field (its owner still destroys the source).
        const bool rvalueSameClass = !builtInPlace && rightNV.Storage != nullptr
            && rightNV.IsRvalue && !rightNV.IsExplicitMove && !rightNV.TypeAndValue.Pointer
            && compiler->ResolveTypeAlias(rightNV.TypeAndValue.TypeName)
                == compiler->ResolveTypeAlias(typeName);
        if (builtInPlace)
        {
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
        }
        else if (rvalueSameClass && AdoptNullConditionalCallTemp(compiler, rightNV, slot, typeName))
        {
        }
        else if (rvalueSameClass && compiler->IsRegisterReturnTemp(rightNV.Storage))
        {
            // A register-returned prvalue: its bits move into the field and its temp gives up ownership.
            compiler->UnregisterOwnedStructTemp(rightNV.Storage);
            compiler->builder->CreateStore(compiler->builder->CreateLoad(
                compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = typeName }), rightNV.Storage), slot);
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
        }
        else if (rvalueSameClass)
        {
            compiler->EmitCxxCopyOrMoveConstruct(typeName, slot, rightNV.Storage, true,
                std::format("into field '{}'", fieldName).c_str(), field.Rare.get().DiagnosticTypeName,
                compiler->CxxConstReceiverKind(rightNV) != 0);
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
        }
        else
        {
            // Records its own unwind entry for the fresh field.
            EmitOneFieldInit(stage, sd, tupleName, fieldName, rightNV, ownedTempMark, entry, true);
            elementRecords.push_back(rightNV);
            return true;
        }
        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot, slot, typeName);
        elementRecords.push_back(rightNV);
        return true;
}

bool MainListener::IsDesignatedList(CFlatParser::InitializerListContext* list)
{
    const auto fields = list->fieldInit();
    return std::any_of(fields.begin(), fields.end(),
        [](auto* field) { return field->Identifier() != nullptr; });
}

void MainListener::EmitFieldInitializer(
        llvm::Value* structPtr,
        const std::string& typeName,
        CFlatParser::InitializerListContext* ctx,
        bool destinationIsFresh,
        const std::string* onlyField,
        bool deferForeignReplacementDrop,
        llvm::Value* completedObjectSlot,
        const std::string* completedObjectType) {
    auto* compiler = Compiler(ctx);
        bool completedObjectActive = completedObjectSlot != nullptr
            && completedObjectType != nullptr;
        bool completedObjectSuspended = false;
        size_t completedObjectUnwindMark = 0;
        auto suspendCompletedObject = [&](const std::string* replacedField,
                                           const std::string* retainedField = nullptr,
                                           llvm::Value* retainedSlot = nullptr) {
            if (!completedObjectActive) return;
            auto& entries = compiler->unwindPartial_;
            for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry)
                if (entry->K == LLVMBackend::UnwindPartialEntry::Kind::Slot
                    && entry->V == completedObjectSlot
                    && entry->TypeName == *completedObjectType)
                {
                    entries.erase(std::next(entry).base());
                    completedObjectActive = false;
                    completedObjectSuspended = true;
                    completedObjectUnwindMark = entries.size();
                    auto objectIt = compiler->dataStructures.find(*completedObjectType);
                    if (objectIt == compiler->dataStructures.end() || objectIt->second.IsUnion)
                        return;
                    // By value: binding a std member below can request its class and touch the table.
                    const LLVMBackend::StructData objectData = objectIt->second;
                    for (unsigned i = 0; i < objectData.StructFields.size(); ++i)
                    {
                        auto field = objectData.StructFields[i];
                        // An unbound std member is opaque bytes; one CFlat cannot name stays so (leaks on a throw).
                        if (LLVMBackend::TypeAndValue bound;
                            compiler->BindLazyCxxStdField(objectData.StructType, field, bound, /*quiet*/ true))
                            static_cast<LLVMBackend::TypeAndValue&>(field) = bound;
                        if (replacedField != nullptr && field.VariableName == *replacedField)
                            continue;
                        if (field.IsAlias || field.Pointer || field.ElemPointer
                            || field.IsArrayView || field.IsSimd || field.IsBitfield
                            || field.IsPadding || field.IsCflatOwned)
                            continue;
                        auto* fieldSlot = retainedField != nullptr
                                && field.VariableName == *retainedField && retainedSlot != nullptr
                            ? retainedSlot
                            : compiler->CreateCxxFieldGEP(
                                objectData, completedObjectSlot, i, field.VariableName + "_unwind");
                        if (field.ConstArraySize > 0)
                        {
                            auto* fieldTy = compiler->GetType(field);
                            llvm::Type* elemTy = nullptr;
                            const uint64_t count = LLVMBackend::PeelFixedArrayType(fieldTy, elemTy);
                            if (count > 0 && elemTy != nullptr)
                                compiler->NoteUnwindArrayPrefix(fieldSlot, elemTy,
                                    compiler->builder->getInt64(count), field.TypeName);
                        }
                        else
                            compiler->NoteUnwindPartial(
                                LLVMBackend::UnwindPartialEntry::Kind::Slot, fieldSlot, field.TypeName);
                    }
                    return;
                }
        };
        auto resumeCompletedObject = [&]() {
            if (!completedObjectSuspended) return;
            auto& entries = compiler->unwindPartial_;
            if (entries.size() > completedObjectUnwindMark)
                entries.resize(completedObjectUnwindMark);
            compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                        completedObjectSlot, *completedObjectType);
            completedObjectActive = true;
            completedObjectSuspended = false;
        };
    auto spellTypeName = [&](const std::string& name) {
        return SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = name });
    };
    auto it = compiler->dataStructures.find(typeName);
        if (it == compiler->dataStructures.end())
        {
            LogErrorContext(ctx, std::format("Field initializer: '{}' is not a known struct type",
                spellTypeName(typeName)));
            return;
        }
        // A std class member of an imported record is opaque bytes until first use; bind the designated
        // ones to their class, so the value is constructed there and not copied as bytes.
        std::optional<LLVMBackend::StructData> boundRecord;
        if (compiler->IsCxxRecord(typeName) && !it->second.IsUnion)
            for (auto* fi : ctx->fieldInit())
            {
                if (fi->Identifier() == nullptr
                    || (onlyField != nullptr && fi->Identifier()->getText() != *onlyField)) continue;
                const LLVMBackend::StructData current = compiler->GetDataStructure(typeName);
                for (size_t i = 0; i < current.StructFields.size(); ++i)
                {
                    LLVMBackend::TypeAndValue bound;
                    if (current.StructFields[i].VariableName != fi->Identifier()->getText()
                        || !compiler->BindLazyCxxStdField(
                            current.StructType, current.StructFields[i], bound)) continue;
                    if (!boundRecord.has_value()) boundRecord = current;
                    static_cast<LLVMBackend::TypeAndValue&>(boundRecord->StructFields[i]) = bound;
                }
            }
        it = compiler->dataStructures.find(typeName);
        const auto& sd = boundRecord.has_value() ? *boundRecord : it->second;
        const bool insideUnion = sd.IsUnion || IsUnionBraceSlot(structPtr);
        UnionBraceSlotScope unionFields(unionBraceSlots_);

        std::unordered_set<std::string> promotedFieldInitializers;
        for (auto* fi : ctx->fieldInit())
        {
            if (fi->Identifier() == nullptr) continue;
            const std::string fieldName = fi->Identifier()->getText();
            if (onlyField != nullptr && fieldName != *onlyField) continue;
            const bool directField = std::any_of(sd.StructFields.begin(), sd.StructFields.end(),
                [&](const auto& field) { return field.VariableName == fieldName; });
            if (directField) continue;

            std::vector<unsigned> path;
            if (!FindTransparentAnonFieldPath(typeName, fieldName, path) || path.empty()) continue;
            const unsigned anonymousIndex = path.front();
            if (anonymousIndex >= sd.StructFields.size()) continue;
            const auto& anonymousField = sd.StructFields[anonymousIndex];
            llvm::Value* nestedDestination = sd.IsUnion ? structPtr
                : compiler->CreateCxxFieldGEP(sd, structPtr, anonymousIndex,
                    anonymousField.VariableName + "_designated_init");
            promotedFieldInitializers.insert(fieldName);
            if (insideUnion) unionBraceSlots_.push_back(nestedDestination);
            EmitFieldInitializer(nestedDestination, anonymousField.TypeName, ctx,
                destinationIsFresh, &fieldName, deferForeignReplacementDrop);
        }

        std::unordered_set<std::string> seen;
        for (auto* fi : ctx->fieldInit())
        {
            // Each element is one full expression: its `++` lands before the next element reads.
            FullExpressionPostfixScope elementPostfix(this, ExpressionHasPostfixIncDec(fi));
            if (onlyField != nullptr
                && (fi->Identifier() == nullptr || fi->Identifier()->getText() != *onlyField))
                continue;
            // Struct field initializers are named-only ({field = value}). Positional
            // ({value}) and key:value ({k: v}) forms are reserved for array/list/dictionary
            // targets and are routed away before reaching here; reject them for structs.
            if (fi->Identifier() == nullptr)
            {
                LogErrorContext(fi, std::format(
                    "positional initializers are not supported for struct type '{}'; use 'field = value'",
                    spellTypeName(typeName)));
                continue;
            }
            std::string fieldName = fi->Identifier()->getText();
            if (promotedFieldInitializers.count(fieldName) != 0) continue;
            if (!seen.insert(fieldName).second)
            {
                LogErrorContext(fi, std::format("Duplicate field initializer for '{}'", fieldName));
                continue;
            }

            // `field = {}`: no initializerList and no expression, so it gets its own arm. Like clang,
            // a C++ class is value-initialized in place; other fields take their default value.
            if (fi->initializerList() == nullptr && fi->assignmentExpression().empty())
            {
                EmitEmptyFieldInit(structPtr, sd, typeName, fieldName, fi, destinationIsFresh,
                                   insideUnion, /*copyListInit*/ true);
                continue;
            }

            if (auto* nested = fi->initializerList())
            {
                int nestedFieldIndex = -1;
                for (int i = 0; i < (int)sd.StructFields.size(); ++i)
                    if (sd.StructFields[i].VariableName == fieldName)
                    {
                        nestedFieldIndex = i;
                        break;
                    }
                if (nestedFieldIndex < 0)
                {
                    LogErrorContext(fi, std::format("'{}' has no field named '{}'",
                        spellTypeName(typeName), fieldName));
                    continue;
                }

                const auto& nestedField = sd.StructFields[nestedFieldIndex];
                std::string nestedFieldPath = std::format("'{}.{}'", spellTypeName(typeName), fieldName);
                if (nestedField.IsBitfield)
                {
                    LogErrorContext(fi, std::format(
                        "nested named brace initializer is not supported for bitfield {}", nestedFieldPath));
                    continue;
                }
                if (nestedField.Pointer)
                {
                    LogErrorContext(fi, std::format(
                        "nested named brace initializer is not supported for pointer field {}", nestedFieldPath));
                    continue;
                }
                if (nestedField.IsArrayView)
                {
                    LogErrorContext(fi, std::format(
                        "nested named brace initializer is not supported for array-view field {}", nestedFieldPath));
                    continue;
                }

                llvm::Value* nestedDestination = sd.IsUnion
                    ? structPtr
                    : compiler->CreateCxxFieldGEP(sd, structPtr,
                        (unsigned)nestedFieldIndex, fieldName + "_nested_init");
                if (insideUnion) unionBraceSlots_.push_back(nestedDestination);
                if (nestedField.ConstArraySize > 0)
                {
                    const bool foreignCxxArray = !nestedField.Pointer && !nestedField.ElemPointer
                        && !nestedField.IsArrayView
                        && compiler->IsForeignNontrivialCxxClass(nestedField.TypeName);
                    bool positionalArray = false;
                    bool allPositionalElements = true;
                    for (auto* nestedInit : nested->fieldInit())
                    {
                        if (nestedInit->Identifier() == nullptr
                            && (nestedInit->assignmentExpression().size() == 1
                                || FieldInitIsBraceElement(nestedInit)))
                            positionalArray = true;
                        else
                            allPositionalElements = false;
                    }
                    const bool constructedCflatElements = !nestedField.Pointer
                        && !nestedField.ElemPointer && !nestedField.IsArrayView
                        && !compiler->IsCxxRecord(nestedField.TypeName)
                        && CflatStructNeedsCtorConstruction(nestedField.TypeName);
                    if (constructedCflatElements && positionalArray && allPositionalElements)
                    {
                        // Existing aggregates replace live elements; fresh ones construct each
                        // selected element directly and default only the unlisted tail.
                        EmitPositionalFixedArrayIntoSlot(
                            std::format("{}.{}", typeName, fieldName),
                            nestedField, nested, nestedDestination,
                            /*updateExistingElements*/ !destinationIsFresh);
                        continue;
                    }
                    if (foreignCxxArray && positionalArray)
                    {
                        // A fresh aggregate skipped the field's declaration initializer, so its
                        // array elements are not constructed yet. Reassignment still has to
                        // destroy the existing elements before the positional values replace them.
                        // Until the last row is built, a throw must not destroy the replaced rows again.
                        if (!destinationIsFresh) suspendCompletedObject(&fieldName);
                        if (destinationIsFresh || EmitForeignCxxFixedArrayIntoSlot(
                                nestedField, nestedDestination, nullptr,
                                "into a fixed-array field", fi))
                            EmitPositionalFixedArrayIntoSlot(
                                std::format("{}.{}", typeName, fieldName),
                                nestedField, nested, nestedDestination);
                        resumeCompletedObject();
                        continue;
                    }
                    llvm::Value* nestedSlot = nullptr;
                    auto nestedValue = EmitFieldDefaultFixedArrayBrace(
                        typeName, nestedField, nested, &nestedSlot);
                    if (nestedValue != nullptr)
                    {
                        if (!foreignCxxArray
                            || !EmitForeignCxxFixedArrayIntoSlot(
                                nestedField, nestedDestination, nestedSlot,
                                "into a fixed-array field", fi))
                        {
                            // The whole-array store below overwrites every live element, listed or not.
                            if (!destinationIsFresh && !foreignCxxArray && !insideUnion)
                                DestroyReplacedFixedArrayElements(compiler, nestedDestination, nestedField);
                            LLVMBackend::NativeBraceScope braceScope(*compiler);
                            compiler->CreateAssignment(nestedValue, nestedDestination, false,
                                compiler->GetType(nestedField));
                        }
                    }
                    continue;
                }

                // An unbuilt C++ aggregate field takes designators through the clang wrapper, in place.
                const bool freshDesignated = destinationIsFresh && !diagnosingDesignatedCxxList_
                    && nestedField.ConstArraySize == 0
                    && nestedField.Rare.get().ConstInnerDimensions.empty() && IsDesignatedList(nested)
                    && compiler->CxxAggregateBracesBuildInPlace(nestedField.TypeName)
                    && !CxxDesignationNeedsFieldPath(nestedField.TypeName, nested->fieldInit(), fi);
                if (!nestedField.Pointer && !nestedField.ElemPointer
                    && !nestedField.IsAlias && !nestedField.IsArrayView
                    && compiler->IsForeignCxxAggregateClass(nestedField.TypeName)
                    && (freshDesignated
                        || HasForeignCxxAggregateReferenceMember(nestedField.TypeName, fi)))
                {
                    suspendCompletedObject(nullptr, &fieldName, nestedDestination);
                    TryEmitForeignCxxAggregateBraceInit(
                        nestedField.TypeName, nested, fi, nestedDestination, true,
                        false, nullptr, false);
                    if (compiler->HasNonTrivialDestructor(nestedField.TypeName))
                        compiler->NoteUnwindPartial(
                            LLVMBackend::UnwindPartialEntry::Kind::Slot,
                            nestedDestination, nestedField.TypeName);
                    resumeCompletedObject();
                    continue;
                }

                bool isContainer = MangledBase(nestedField.TypeName) == "list"
                    || MangledBase(nestedField.TypeName) == "array"
                    || MangledBase(nestedField.TypeName) == "dictionary";
                if (isContainer)
                {
                    TryEmitContainerInitializer(nestedDestination, nestedField, nested);
                    continue;
                }

                auto nestedData = compiler->GetDataStructure(nestedField.TypeName);
                if (nestedData.StructType != nullptr)
                {
                    const bool nestedFresh = destinationIsFresh
                        && !compiler->IsCxxRecord(nestedField.TypeName)
                        && explicitNoArgConstructors_.count(nestedField.TypeName) == 0;
                    suspendCompletedObject(nullptr, &fieldName, nestedDestination);
                    compiler->NoteBraceNestedSlot(nestedDestination, structPtr, fieldName);
                    // A fresh slot holds no object yet: the field path replaces members of a built one.
                    if (destinationIsFresh && !diagnosingDesignatedCxxList_
                        && CxxDesignatedFieldPathNeedsSeed(nestedField.TypeName, nested, fi))
                    {
                        if (!EmitCxxDesignationSeed(nestedDestination, nestedField.TypeName, fi))
                        {
                            resumeCompletedObject();
                            continue;
                        }
                        // Built from here on: a later value that throws must destroy it.
                        if (compiler->HasNonTrivialDestructor(nestedField.TypeName))
                            compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                        nestedDestination, nestedField.TypeName);
                    }
                    const bool builtFresh = nestedFresh && EmitFreshBraceInitializeAggregate(
                        nestedDestination, nestedField.TypeName, nested, true);
                    if (builtFresh)
                        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                    nestedDestination, nestedField.TypeName);
                    else
                        EmitFieldInitializer(nestedDestination, nestedField.TypeName, nested,
                                             nestedFresh, nullptr, false,
                                             nestedDestination, &nestedField.TypeName);
                    resumeCompletedObject();
                    continue;
                }

                const auto& nestedItems = nested->fieldInit();
                const bool nestedScalar = !nestedField.Pointer && !nestedField.ElemPointer
                    && !nestedField.IsArrayView && nestedField.ConstArraySize == 0
                    && nestedField.Rare.get().ConstInnerDimensions.empty()
                    && LLVMBackend::IsPrimitiveTypeName(
                        compiler->ResolveTypeAlias(nestedField.TypeName));
                // Only C++ aggregates take a one-element nested brace; native structs keep refusing it.
                if (nestedScalar && compiler->IsCxxRecord(typeName) && nestedItems.size() == 1
                    && nestedItems.front()->Identifier() == nullptr
                    && nestedItems.front()->initializerList() == nullptr
                    && nestedItems.front()->assignmentExpression().size() == 1)
                {
                    // A one-element nested brace copy-list-initializes the scalar field.
                    auto* scalarInit = nestedItems.front();
                    size_t savedCastOcc = compiler->BeginCastOccurrence();
                    size_t thisCastOcc = compiler->CurrentCastOccurrence();
                    auto ownedTempMark = compiler->MarkOwnedTemps();
                    compiler->lastCallReturnsOwned = false;
                    auto rightNV = ParseAssignmentExpressionNamed(
                        scalarInit->assignmentExpression(0));
                    rightNV.CastOccurrenceId = thisCastOcc;
                    compiler->EndCastOccurrence(savedCastOcc);
                    suspendCompletedObject(&fieldName);
                    EmitOneFieldInit(structPtr, sd, typeName, fieldName, rightNV, ownedTempMark,
                                     scalarInit, destinationIsFresh, deferForeignReplacementDrop);
                    resumeCompletedObject();
                    continue;
                }

                LogErrorContext(fi, std::format(
                    "nested named brace initializer requires a struct or container field {}", nestedFieldPath));
                continue;
            }

            EmitExpressionFieldInit(structPtr, sd, typeName, fieldName, fi->assignmentExpression(0), fi,
                destinationIsFresh, deferForeignReplacementDrop,
                [&](const std::string* replaced) { suspendCompletedObject(replaced); },
                [&]() { resumeCompletedObject(); });
        }
    }

// The `field = {}` arm of a brace list, also a constructor initializer list's `field()`.
void MainListener::EmitEmptyFieldInit(
        llvm::Value* structPtr,
        const LLVMBackend::StructData& sd,
        const std::string& typeName,
        const std::string& fieldName,
        antlr4::ParserRuleContext* site,
        bool destinationIsFresh,
        bool insideUnion,
        bool copyListInit)
{
    auto* compiler = Compiler(site);
    auto spellTypeName = [&](const std::string& name) {
        return SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = name });
    };
    // Bitfields are not in StructFields: clear the window in the storage word (value 0).
    if (auto emptyBit = std::find_if(sd.Bitfields.begin(), sd.Bitfields.end(),
            [&](const auto& b) { return b.Name == fieldName; });
        emptyBit != sd.Bitfields.end())
    {
        const auto& storageField = sd.StructFields[emptyBit->StorageFieldIndex];
        auto* storageTy = compiler->GetType(storageField);
        auto* wordTy = compiler->GetBitfieldWordType(storageTy);
        auto* storagePtr = sd.IsUnion ? structPtr : compiler->builder->CreateStructGEP(
            sd.StructType, structPtr, emptyBit->StorageFieldIndex, fieldName + "_bf_empty");
        const unsigned w = emptyBit->BitWidth;
        const uint64_t valMask = (w == 64) ? ~uint64_t(0) : ((uint64_t(1) << w) - 1);
        const uint64_t windowMask = valMask << emptyBit->BitOffset;
        auto* word = compiler->LoadBitfieldWord(storagePtr, storageTy);
        auto* cleared = compiler->builder->CreateAnd(word,
            cflat_llvm::GetIntTruncated(wordTy, ~windowMask));
        compiler->StoreBitfieldWord(storagePtr, storageTy, cleared);
        return;
    }
    int emptyFieldIndex = -1;
    for (int i = 0; i < (int)sd.StructFields.size(); ++i)
        if (sd.StructFields[i].VariableName == fieldName)
        {
            emptyFieldIndex = i;
            break;
        }
    if (emptyFieldIndex < 0)
    {
        LogErrorContext(site, std::format("'{}' has no field named '{}'",
            spellTypeName(typeName), fieldName));
        return;
    }
    const auto& emptyField = sd.StructFields[emptyFieldIndex];
    const std::string emptyFieldPath = std::format("'{}.{}'",
        spellTypeName(typeName), fieldName);
    llvm::Value* emptyDestination = sd.IsUnion ? structPtr
        : compiler->CreateCxxFieldGEP(sd, structPtr, (unsigned)emptyFieldIndex,
                                       fieldName + "_empty_init");
    const bool emptyCxxClass = !emptyField.Pointer && !emptyField.ElemPointer
        && !emptyField.IsAlias && !emptyField.IsArrayView
        && emptyField.ConstArraySize == 0 && emptyField.Rare.get().ConstInnerDimensions.empty()
        && compiler->IsCxxRecord(emptyField.TypeName);
    if (emptyCxxClass)
    {
        // Copy-list-initialization of the member: an explicit constructor is refused.
        if (!EmitCxxEmptyBraceConstruct(emptyDestination, emptyField.TypeName, site, copyListInit))
            return;
        if (destinationIsFresh)
            compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                        emptyDestination, emptyField.TypeName);
        return;
    }
    // A CFlat struct with a C++ member lacking a usable default: refuse like an omitted field.
    std::string unavailableType;
    if (!emptyField.Pointer && !emptyField.ElemPointer && !emptyField.IsAlias
        && !emptyField.IsArrayView
        && compiler->GetDataStructureType(emptyField.TypeName) != nullptr
        && compiler->HasUnavailableNestedCxxDefault(emptyField.TypeName, &unavailableType))
    {
        const auto* info = compiler->GetCxxClassInfo(unavailableType);
        LogErrorContext(site, std::format(
            "C++ class '{}' has no default constructor cflat can call{}",
            compiler->DisplayCxxClassName(unavailableType),
            info != nullptr && info->hasDeletedDefaultCtor ? " (it is deleted)" : ""));
        return;
    }
    if (emptyField.ConstArraySize > 0 && !emptyField.Pointer && !emptyField.ElemPointer
        && !emptyField.IsAlias && !emptyField.IsArrayView)
    {
        // Build each slot in place: a temp copy would leave self-pointers at a dead address.
        if (compiler->IsCxxRecord(emptyField.TypeName) && emptyField.Rare.get().ConstInnerDimensions.empty())
        {
            auto* arrTy = llvm::dyn_cast_or_null<llvm::ArrayType>(compiler->GetType(emptyField));
            bool built = arrTy != nullptr;
            for (uint64_t slot = 0; built && slot < arrTy->getNumElements(); ++slot)
            {
                auto* slotPtr = compiler->builder->CreateConstInBoundsGEP2_64(
                    arrTy, emptyDestination, 0, slot);
                built = EmitCxxEmptyBraceConstruct(slotPtr, emptyField.TypeName, site, copyListInit);
                if (built && destinationIsFresh)
                    compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                                slotPtr, emptyField.TypeName);
            }
            if (!built)
                return;
        }
        else
        {
            // `{}` over a constructed array: the default-init below overwrites the live elements.
            if (!destinationIsFresh && !insideUnion)
                DestroyReplacedFixedArrayElements(compiler, emptyDestination, emptyField);
            GlobalScopeGuard emptyFieldScope(global_scope);
            EmitFixedArrayDefaultInit(emptyDestination, emptyField, site);
            llvm::Type* elemTy = nullptr;
            const uint64_t count = compiler->PeelFixedArrayType(
                compiler->GetType(emptyField), elemTy);
            if (destinationIsFresh)
                compiler->NoteUnwindArrayPrefix(emptyDestination, elemTy,
                    compiler->builder->getInt64(count), emptyField.TypeName);
        }
        return;
    }
    llvm::Value* emptyValue = nullptr;
    {
        GlobalScopeGuard emptyFieldScope(global_scope);
        emptyValue = GenerateDefaultValue(emptyField);
    }
    if (emptyValue == nullptr)
    {
        LogErrorContext(site, std::format(
            "empty brace initializer is not supported for field {} of type '{}'",
            emptyFieldPath, spellTypeName(emptyField.TypeName)));
        return;
    }
    compiler->builder->CreateStore(emptyValue, emptyDestination);
}

CFlatParser::AssignmentExpressionContext* MainListener::AsAssignmentExpression(
        antlr4::ParserRuleContext* operand)
{
    if (auto* expression = RuleAs<CFlatParser::ExpressionContext>(operand))
        return expression->assignmentExpression();
    if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(operand)) return assignment;
    auto& nodes = joinOperandNodes_[operand];
    auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(operand);
    const bool current = nodes.assignment != nullptr && (conditional != nullptr
        ? nodes.assignment->children.front() == operand
        : nodes.conditional != nullptr && nodes.conditional->children.front() == operand);
    if (current) return nodes.assignment.get();
    // The nodes the grammar would hold around a sole source; the tree itself is not edited.
    auto wrap = [](antlr4::ParserRuleContext* node, antlr4::ParserRuleContext* child) {
        node->children.push_back(child);
        node->start = child->start;
        node->stop = child->stop;
    };
    auto* parent = TreeAs<antlr4::ParserRuleContext>(operand->parent);
    nodes.conditional.reset();
    nodes.assignment = std::make_unique<CFlatParser::AssignmentExpressionContext>(parent, operand->invokingState);
    if (conditional == nullptr)
    {
        nodes.conditional = std::make_unique<CFlatParser::ConditionalExpressionContext>(
            nodes.assignment.get(), operand->invokingState);
        wrap(nodes.conditional.get(), operand);
        conditional = nodes.conditional.get();
    }
    wrap(nodes.assignment.get(), conditional);
    return nodes.assignment.get();
}

// Two exclusive blocks that meet again; each side owns its temporaries, postfix steps and moves,
// and ownership facts merge as after an `if` / `else`.
void MainListener::EmitFieldJoinBranches(antlr4::ParserRuleContext* site, llvm::BasicBlock* first,
        llvm::BasicBlock* second, const std::function<void()>& emitFirst,
        const std::function<void()>& emitSecond)
{
    auto* compiler = Compiler(site);
    auto* resume = compiler->CreateBasicBlock("fieldjoin_resume");
    auto* branchBlock = first->getSinglePredecessor();
    const auto entryTemps = compiler->MarkOwnedTemps();
    const auto entryMoved = compiler->SaveMovedState();
    const auto entryOwnFlags = compiler->SaveOwnFlagJoinState();
    const auto entryUnwind = compiler->unwindPartial_;
    auto emitArm = [&](llvm::BasicBlock* block, const std::function<void()>& emit) {
        compiler->SwitchToBlock(block);
        {
            OwnershipControlScope control(compiler);
            BranchPostfixScope postfix(this);
            LLVMBackend::CastOccurrenceScope occurrence(compiler);
            const auto temps = compiler->MarkOwnedTemps();
            emit();
            postfix.Flush();
            compiler->FlushOwnedTempsSince(temps, nullptr, branchBlock);
            compiler->FlushIndirectNullSets();
        }
        // A finished store is noted once, after the join; neither arm's entry holds in the other.
        compiler->unwindPartial_ = entryUnwind;
        if (compiler->IsInsertBlockLive()) compiler->builder->CreateBr(resume);
    };
    try
    {
        emitArm(first, emitFirst);
        const auto firstMoved = compiler->SaveMovedState();
        const auto firstOwnFlags = compiler->SaveOwnFlagJoinState();
        compiler->RestoreMovedState(entryMoved);
        compiler->RestoreOwnFlagJoinState(entryOwnFlags);
        emitArm(second, emitSecond);
        compiler->MergeMovedStates(firstMoved, compiler->SaveMovedState());
        compiler->RestoreOwnFlagJoinState(compiler->MergeOwnFlagJoinStates(firstOwnFlags,
            compiler->SaveOwnFlagJoinState(),
            compiler->IsInsideOwnershipControlFrame(LLVMBackend::OwnFlagLoopFrame)));
        compiler->SwitchToBlock(resume);
    }
    catch (...)
    {
        // A refused arm leaves open blocks: close them so the module still verifies (expect_error).
        if (compiler->IsInsertBlockLive()) compiler->builder->CreateBr(resume);
        for (auto* block : { first, second })
        {
            if (cflat_llvm::GetTerminatorOrNull(block) != nullptr) continue;
            compiler->SwitchToBlock(block);
            compiler->builder->CreateBr(resume);
        }
        compiler->SwitchToBlock(resume);
        compiler->DiscardOwnedTempsSince(entryTemps);
        compiler->unwindPartial_ = entryUnwind;
        throw;
    }
}

CFlatParser::ConditionalExpressionContext* MainListener::SoleJoinExpression(antlr4::tree::ParseTree* node)
{
    auto* ctx = TreeAs<antlr4::ParserRuleContext>(node);
    if (ctx == nullptr) return nullptr;
    if (auto* join = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
        join != nullptr && (join->Question() != nullptr || join->QuestionQuestion() != nullptr))
        return join->conditionalExpression() != nullptr
            && (join->Question() == nullptr || join->expression() != nullptr) ? join : nullptr;
    if (ctx->children.size() == 1) return SoleJoinExpression(ctx->children[0]);
    auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(ctx);
    return primary != nullptr && primary->expression() != nullptr && primary->children.size() == 3
        ? SoleJoinExpression(primary->expression()) : nullptr;
}

void MainListener::CollectFieldJoinArms(antlr4::ParserRuleContext* arm,
        std::vector<CFlatParser::AssignmentExpressionContext*>& arms)
{
    auto* source = AsAssignmentExpression(arm);
    auto* join = SoleJoinExpression(source);
    if (join == nullptr) return arms.push_back(source);
    CollectFieldJoinArms(join->Question() != nullptr
        ? static_cast<antlr4::ParserRuleContext*>(join->expression()) : join->logicalOrExpression(), arms);
    CollectFieldJoinArms(join->conditionalExpression(), arms);
}

// What `A ?? B` branches on: A's value, or `valid()` of a unique<T> A.
llvm::Value* MainListener::NullTestOfJoinOperand(LLVMBackend::NamedVariable& value,
        antlr4::ParserRuleContext* join)
{
    auto* compiler = Compiler(join);
    auto* test = LoadNamedVariable(value);
    if (test == nullptr || test->getType()->isVoidTy())
        LogErrorContext(join, "the left operand of '\?" "?' gives no value, so there is nothing to test for null");
    const std::string type = compiler->ResolveTypeAlias(value.TypeAndValue.TypeName);
    if (value.TypeAndValue.Pointer || !compiler->IsCoreUniqueType(type)) return test;
    LLVMBackend::NamedVariable receiver;
    receiver.Primary = test;
    receiver.BaseType = test->getType();
    receiver.TypeAndValue.TypeName = type;
    SpillMovedJoin(receiver);
    auto* valid = compiler->CreateOverloadedFunctionCall("valid", { receiver });
    return valid != nullptr ? valid : test;
}

void MainListener::EmitFieldJoinArm(antlr4::ParserRuleContext* arm, const FieldSourceStore& store)
{
    auto* source = AsAssignmentExpression(arm);
    auto* join = SoleJoinExpression(source);
    if (join == nullptr) return store(source, {});
    auto* compiler = Compiler(join);
    auto* taken = compiler->CreateBasicBlock("fieldjoin_first");
    auto* other = compiler->CreateBasicBlock("fieldjoin_second");
    if (join->Question() != nullptr)
    {
        {
            // The condition ends at a sequence point: its postfix ++/-- land before either arm.
            BranchPostfixScope conditionPostfix(this);
            auto condition = ParseConditionOperand(join, ResultUse::Value);
            conditionPostfix.Flush();
            compiler->CreateConditionJump(ConvertConditionToBool(condition), taken, other);
        }
        EmitFieldJoinBranches(join, taken, other,
            [&]() { EmitFieldJoinArm(join->expression(), store); },
            [&]() { EmitFieldJoinArm(join->conditionalExpression(), store); });
        return;
    }
    // `A ?? B`: A is evaluated once, then stored where it is not null; B is stored where it is.
    llvm::SaveAndRestore joinLends(fieldJoinLendsLocals_, true);
    store(AsAssignmentExpression(join->logicalOrExpression()),
        [&](LLVMBackend::NamedVariable& value, const std::function<void()>& storeValue) {
            compiler->CreateConditionJump(NullTestOfJoinOperand(value, join), taken, other);
            EmitFieldJoinBranches(join, taken, other, storeValue,
                [&]() { EmitFieldJoinArm(join->conditionalExpression(), store); });
        });
}

bool MainListener::JoinsTwoWholeOwners(antlr4::tree::ParseTree* node, LLVMBackend* compiler)
{
    auto* join = SoleJoinExpression(node);
    if (join == nullptr) return false;
    auto wholeOwner = [&](antlr4::tree::ParseTree* arm) {
        auto* name = BareIdentifierInExpression(arm);
        if (name == nullptr) return false;
        const auto* local = compiler->FindLiveNamedVariable(name->getText());
        const LLVMBackend::TypeAndValue type = local != nullptr ? local->TypeAndValue
            : compiler->GetGlobalVariableNV(name->getText()).TypeAndValue;
        return (type.IsUnique && type.Pointer) || (!type.Pointer && compiler->IsCoreUniqueType(type.TypeName));
    };
    antlr4::tree::ParseTree* first = join->Question() != nullptr
        ? static_cast<antlr4::tree::ParseTree*>(join->expression()) : join->logicalOrExpression();
    if (join->Question() != nullptr && wholeOwner(first) && wholeOwner(join->conditionalExpression())) return true;
    return JoinsTwoWholeOwners(first, compiler) || JoinsTwoWholeOwners(join->conditionalExpression(), compiler);
}

bool MainListener::JoinsMovedBorrowWithAllocation(antlr4::tree::ParseTree* node, LLVMBackend* compiler)
{
    auto* join = SoleJoinExpression(node);
    if (join == nullptr) return false;
    auto movedBorrow = [&](antlr4::ParserRuleContext* arm) {
        auto* move = TopLevelMoveExpression(arm);
        auto* name = move != nullptr ? BareIdentifierInExpression(move->unaryExpression()) : nullptr;
        const auto* local = name != nullptr ? compiler->FindLiveNamedVariable(name->getText()) : nullptr;
        return local != nullptr && compiler->IsFunctionParameterStorage(local->Storage) && !local->IsOwning
            && local->TypeAndValue.Pointer && !local->TypeAndValue.IsMove && !local->TypeAndValue.IsUnique;
    };
    auto allocates = [&](antlr4::ParserRuleContext* arm) {
        if (AsDirectNew(arm) != nullptr) return true;
        auto* source = AsAssignmentExpression(arm);
        if (!FieldInitializerIsSingleCall(source)) return false;
        const auto result = EvaluateOperandTypeOnly([&]() { return ParseAssignmentExpressionNamed(source); });
        return result.HasValue && result.Type.Pointer && result.Type.IsMove;
    };
    antlr4::ParserRuleContext* first = join->Question() != nullptr
        ? static_cast<antlr4::ParserRuleContext*>(join->expression()) : join->logicalOrExpression();
    antlr4::ParserRuleContext* second = join->conditionalExpression();
    return (movedBorrow(first) && allocates(second)) || (movedBorrow(second) && allocates(first))
        || JoinsMovedBorrowWithAllocation(first, compiler) || JoinsMovedBorrowWithAllocation(second, compiler);
}

bool MainListener::TryEmitFieldJoinPerArm(const LLVMBackend::DeclTypeAndValue& field,
        CFlatParser::AssignmentExpressionContext* expr, antlr4::ParserRuleContext* site,
        const FieldSourceStore& store)
{
    if (SoleJoinExpression(expr) == nullptr) return false;
    auto* compiler = Compiler(site);
    if (field.Pointer || field.ElemPointer || field.IsAlias || field.IsArrayView || field.IsFunctionPointer
        || field.IsInterfacePointer || field.ConstArraySize != 0
        || !field.Rare.get().ConstInnerDimensions.empty()
        || !(field.IsInterface || compiler->IsCoreUniqueType(field.TypeName)))
        return false;
    // A constant context has no block to branch from: it keeps the eager join.
    auto* block = compiler->builder->GetInsertBlock();
    if (block == nullptr || cflat_llvm::GetTerminatorOrNull(block) != nullptr
        || compiler->currentFunction == nullptr || block->getParent() != compiler->currentFunction)
        return false;
    std::vector<CFlatParser::AssignmentExpressionContext*> arms;
    CollectFieldJoinArms(expr, arms);
    // `default` takes its type from the other arm.
    if (std::ranges::any_of(arms, [&](auto* arm) { return IsDefaultOnlyExpression(arm); })) return false;
    // `{ f = c ? q : r }` with two whole `unique T*` variables stays the refused copy it always was.
    if (RuleAs<CFlatParser::FieldInitContext>(site) != nullptr && !field.IsInterface
        && !compiler->IsInterfaceType(MangledGenericArgument(*compiler, field.TypeName))
        && JoinsTwoWholeOwners(expr, compiler))
        return false;
    // `c ? move borrowed : make()` keeps the join's own refusal, which names both sides.
    if (!field.IsInterface && !compiler->IsInterfaceType(MangledGenericArgument(*compiler, field.TypeName))
        && JoinsMovedBorrowWithAllocation(expr, compiler))
        return false;
    // Only a named raw local (it may be lent) or a call (its raw result may be adopted) asks what the others are.
    const bool interfaceSlot = field.IsInterface
        || compiler->IsInterfaceType(MangledGenericArgument(*compiler, field.TypeName));
    const bool asks = interfaceSlot && std::ranges::any_of(arms, [&](auto* arm) {
        return field.IsInterface ? BareIdentifierInExpression(arm) != nullptr : FieldInitializerIsSingleCall(arm);
    });
    bool ownerArm = false;
    bool interfaceArm = false;
    if (asks)
        for (auto* arm : arms)
        {
            const auto operand = EvaluateOperandTypeOnly([&]() { return ParseAssignmentExpressionNamed(arm); });
            if (!operand.HasValue || operand.Type.Pointer || operand.Type.IsCxxNullptrT) continue;
            const bool owner = compiler->IsCoreUniqueType(operand.Type.TypeName);
            ownerArm |= owner;
            interfaceArm |= operand.Type.IsInterface
                || (owner && compiler->IsInterfaceType(MangledGenericArgument(*compiler, operand.Type.TypeName)));
        }
    llvm::SaveAndRestore joinShape(fieldJoinMixesShapes_, ownerArm || interfaceArm);
    llvm::SaveAndRestore joinLends(fieldJoinLendsLocals_, interfaceArm);
    EmitFieldJoinArm(expr, store);
    return true;
}

// The `field = expr` arm of a brace list, also a constructor initializer list's `field(expr)`.
void MainListener::EmitExpressionFieldInit(
        llvm::Value* structPtr,
        const LLVMBackend::StructData& sd,
        const std::string& typeName,
        const std::string& fieldName,
        CFlatParser::AssignmentExpressionContext* expr,
        antlr4::ParserRuleContext* site,
        bool destinationIsFresh,
        bool deferForeignReplacementDrop,
        const std::function<void(const std::string*)>& suspendCompletedObject,
        const std::function<void()>& resumeCompletedObject,
        const FieldValueHook& onValue)
{
    auto* compiler = Compiler(site);
    const auto joinField = std::ranges::find_if(sd.StructFields,
        [&](const auto& field) { return field.VariableName == fieldName; });
    if (joinField != sd.StructFields.end() && !onValue)
    {
        // By value: an arm that instantiates a template can touch the struct table.
        const LLVMBackend::DeclTypeAndValue field = *joinField;
        const auto index = static_cast<unsigned>(joinField - sd.StructFields.begin());
        if (TryEmitFieldJoinPerArm(field, expr, site,
                [&](CFlatParser::AssignmentExpressionContext* source, const FieldValueHook& hook) {
                    EmitExpressionFieldInit(structPtr, sd, typeName, fieldName, source, site, destinationIsFresh,
                        deferForeignReplacementDrop, suspendCompletedObject, resumeCompletedObject, hook);
                }))
        {
            if (destinationIsFresh && !field.IsInterface && compiler->HasNonTrivialDestructor(field.TypeName))
                compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot, sd.IsUnion ? structPtr
                    : compiler->CreateCxxFieldGEP(sd, structPtr, index, fieldName + "_join_init"), field.TypeName);
            return;
        }
    }
    auto spellTypeName = [&](const std::string& name) {
        return SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = name });
    };
    // Occurrence-scope this ONE field initializer (see codeValueDataCasts_): a brace list
    // evaluates multiple fields in one statement, the same collision shape as call args.
    size_t savedCastOcc = compiler->BeginCastOccurrence();
    size_t thisCastOcc = compiler->CurrentCastOccurrence();

    // Bitfield seeded-init: `Point p = {ready: 1}`. Resolve through the
    // side-table; emit a RMW into the storage slot. No address-of, no GEP
    // of the field name itself.
    const LLVMBackend::BitfieldInfo* bfHit = nullptr;
    for (const auto& b : sd.Bitfields)
        if (b.Name == fieldName) { bfHit = &b; break; }
    if (bfHit)
    {
        auto rightNV = ParseAssignmentExpressionNamed(expr);
        llvm::Value* val = LoadNamedVariable(rightNV);
        compiler->EndCastOccurrence(savedCastOcc);
        if (!val) return;

        EmitBitfieldScalarInit(sd, structPtr, *bfHit, rightNV, val, site);
        return;
    }

    // Thread the target field's closure signature into a lambda RHS so its return type is
    // inferred as `s.f = (int n) => ...` does. Spelled and ENCODED field types both.
    std::optional<DeclExpectedTypeScope> fieldExpectedScope;
    std::string stdFunctionField;
    const LLVMBackend::DeclTypeAndValue* initField = nullptr;
    unsigned initFieldIndex = 0;
    for (unsigned i = 0; i < sd.StructFields.size(); ++i)
    {
        const auto& field = sd.StructFields[i];
        if (field.VariableName != fieldName) continue;
        initField = &field;
        initFieldIndex = i;
        if (field.IsFunctionPointer) lambdaExpectedType = field;
        else if (const auto* enc = compiler->GetEncodedClosureType(field.TypeName))
            lambdaExpectedType = *enc;
        else if (const auto* signature = compiler->StdFunctionClosureSignature(field.TypeName);
                 signature != nullptr && !field.Pointer)
        {
            lambdaExpectedType = *signature;
            stdFunctionField = field.TypeName;
        }
        // The FIELD's type is the context for an immediately-invoked literal in its
        // initializer, the same way a declarator's type is.
        fieldExpectedScope.emplace(&declExpectedType, field, true);
        if (field.AllocAlignValue > LLVMBackend::kDefaultNewAlign
            && AsDirectNew(expr) != nullptr)
            compiler->pendingInitAllocAlign = field.AllocAlignValue;
        break;
    }
    if (initField != nullptr && !initField->Pointer
        && compiler->ResolveTypeAlias(initField->TypeName) == "string"
        && IsNullptrLiteralExpressionTree(expr))
        LogErrorContext(expr, std::format(
            "cannot initialize string '{}' from nullptr", fieldName));
    llvm::Value* fieldDestination = nullptr;
    bool armFieldSret = false;
    if (destinationIsFresh && initField != nullptr && !initField->Pointer
        && !initField->IsAlias && !initField->IsArrayView
        && initField->ConstArraySize == 0
        && (compiler->ReturnsViaInPlaceSret(initField->TypeName)
            || compiler->IsNativeValueConstructor(initField->TypeName,
                LLVMBackend::TypeAndValue{ .TypeName = initField->TypeName }, {}))
        && FieldInitializerIsSingleCall(expr))
    {
        fieldDestination = sd.IsUnion ? structPtr
            : compiler->CreateCxxFieldGEP(sd, structPtr, initFieldIndex,
                                           fieldName + "_sret_init");
        compiler->pendingCxxSretDest_ = fieldDestination;
        compiler->pendingCxxSretTypeName_ = initField->TypeName;
        compiler->pendingCxxSretReturn_ = true;
        compiler->pendingCxxSretForFixedArray_ = true;
        armFieldSret = true;
    }
    // RETELIDE: a CFlat callee fed nested calls or temporaries builds its result in the field
    // slot like a declaration; the call-site guard keeps argument calls off the slot.
    std::optional<CxxSretResultSlotScope> fieldCallSlot;
    // A constructor list's `f(a, b)` is built in the field like `f(T(a, b))`, whatever its arguments call.
    const bool inPlaceConstruction = !armFieldSret && initField != nullptr
        && constructionCallees_.contains(expr->start)
        && (compiler->ReturnsViaInPlaceSret(initField->TypeName)
            || compiler->IsNativeValueConstructor(initField->TypeName,
                LLVMBackend::TypeAndValue{ .TypeName = initField->TypeName }, {}));
    const void* fieldCallSite = !armFieldSret && destinationIsFresh && !sd.IsUnion
        && initField != nullptr && !initField->Pointer && !initField->IsAlias
        && !initField->IsArrayView && initField->ConstArraySize == 0
        && initField->Rare.get().ConstInnerDimensions.empty()
        ? (inPlaceConstruction ? CxxSretPostfixResultSite(expr)
            : CxxSretElementCallSite(expr, initField->TypeName)) : nullptr;
    if (fieldCallSite != nullptr)
    {
        fieldDestination = compiler->CreateCxxFieldGEP(sd, structPtr, initFieldIndex,
                                                       fieldName + "_sret_init");
        fieldCallSlot.emplace(compiler, true, fieldCallSite, fieldDestination,
                              initField->TypeName);
    }
    // A fresh C++ class or [immovable] field initialized by a `?:` arms the field slot like a declaration:
    // each selected arm is built in place (C++17 guaranteed elision), never joined and moved.
    const bool armFieldTernary = !armFieldSret && destinationIsFresh && !sd.IsUnion
        && initField != nullptr && !initField->Pointer && !initField->IsAlias
        && !initField->IsArrayView && initField->ConstArraySize == 0
        && (compiler->IsForeignNontrivialCxxClass(initField->TypeName)
            || compiler->IsImmovableCFlatStruct(initField->TypeName))
        && SoleTernaryExpression(expr) != nullptr;
    if (armFieldTernary)
    {
        fieldDestination = compiler->CreateCxxFieldGEP(sd, structPtr, initFieldIndex,
                                                       fieldName + "_ternary_init");
        compiler->pendingCxxTernaryDeclDest_ = fieldDestination;
        compiler->pendingCxxTernaryDeclTypeName_ = initField->TypeName;
        compiler->pendingCxxTernaryDeclConsumed_ = false;
        compiler->pendingCxxTernaryDeclFailed_ = false;
    }
    auto ownedTempMark = compiler->MarkOwnedTemps();
    compiler->lastCxxRetTemp_ = nullptr;
    compiler->lastCxxRetValue_ = nullptr;
    // `f = move x` into a lowered CFlat struct with C++ members: the move is deferred to a
    // member-wise construct into the slot (T258, the named twin of the T253 element path).
    auto* fieldMoveExpr = TopLevelMoveExpression(expr);
    const bool loweredMoveField = fieldMoveExpr != nullptr && initField != nullptr
        && !sd.IsUnion && IsLoweredMoveFieldTarget(compiler, *initField);
    llvm::Value* loweredMoveSlot = loweredMoveField
        ? compiler->CreateCxxFieldGEP(sd, structPtr, initFieldIndex, fieldName + "_move_init")
        : nullptr;
    LLVMBackend::NamedVariable rightNV;
    compiler->lastCallReturnsOwned = false;  // an earlier field's call must not vouch for this value
    // STRARM: a `const char*` field's `?:` string arms join as data pointers (see
    // IsBraceCharPtrValueChain). Any other field clears the scope for its own RHS.
    const bool charPtrField = initField != nullptr && initField->Pointer
        && initField->ConstArraySize == 0 && !initField->IsArrayView
        && compiler->ResolveTypeAlias(initField->TypeName) == "char"
        && true;
    llvm::SaveAndRestore<CFlatParser::AssignmentExpressionContext*> charPtrRhsScope(
        braceCharPtrRhs_, charPtrField ? expr : nullptr);
    if (loweredMoveField)
    {
        LoweredBraceMoveScope deferMove(*this, fieldMoveExpr, initField->TypeName, loweredMoveSlot);
        rightNV = ParseAssignmentExpressionNamed(expr);
    }
    else
    {
        WholeArrayMoveScope arrayMove(*this, expr,
            initField != nullptr && initField->ConstArraySize > 0);
        rightNV = ParseAssignmentExpressionNamed(expr);
    }
    // `{ f = a }` with f a whole fixed array: the one-field struct's construction of f.
    if (initField != nullptr && initField->ConstArraySize > 0 && !initField->IsArrayView
        && !initField->IsAlias && !initField->IsSimd && !initField->IsFlexibleArrayMember)
        SpillReturnedArrayField(rightNV);
    if (LLVMBackend::TypeAndValue sourceType; initField != nullptr
        && initField->ConstArraySize > 0 && !initField->IsArrayView && !initField->IsAlias
        && !initField->IsSimd && !initField->IsFlexibleArrayMember)
        if (llvm::Value* sourceStorage = nullptr;
            NamesWholeFixedArray(rightNV, sourceType, sourceStorage))
        {
            auto* slot = sd.IsUnion ? structPtr
                : compiler->CreateCxxFieldGEP(sd, structPtr, initFieldIndex, fieldName + "_array_init");
            StoreWholeFixedArray(site, *initField, slot, rightNV,
                destinationIsFresh ? WholeArrayStore::Field : WholeArrayStore::FieldReplace);
            compiler->EndCastOccurrence(savedCastOcc);
            if (destinationIsFresh && !LLVMBackend::FixedArrayElementIsAddress(*initField))
            {
                llvm::Type* elemType = nullptr;
                const uint64_t count = LLVMBackend::PeelFixedArrayType(
                    compiler->GetType(*initField), elemType);
                compiler->NoteUnwindArrayPrefix(slot, elemType,
                    compiler->builder->getInt64(count), initField->TypeName);
            }
            return;
        }
    // `{ f = nullptr }` into a `unique I` field is the empty owner, as `h.f = nullptr` makes it.
    if (initField != nullptr && !initField->Pointer && initField->ConstArraySize == 0
        && IsNullptrLiteralExpressionTree(expr) && compiler->IsCoreUniqueType(initField->TypeName)
        && compiler->IsInterfaceType(MangledGenericArgument(*compiler, initField->TypeName)))
    {
        rightNV = {};
        rightNV.TypeAndValue.TypeName = initField->TypeName;
        rightNV.TypeAndValue.IsMove = true;
        rightNV.BaseType = compiler->GetType(*initField);
        rightNV.Primary = llvm::Constant::getNullValue(rightNV.BaseType);
    }
    if (initField != nullptr)
        GuardRawPointerIntoOwningTempField(
            rightNV, *initField, true, initField->IsAlias, fieldName, site);
    // A pointer is no value of a native struct field (`{ b = p }` is refused as `B b = p` is). A pointer
    // a converting constructor may take is judged where that conversion runs, in the field store.
    if (initField != nullptr && !IsNullptrLiteralExpressionTree(expr)
        && NativeStructFieldRefusesPointer(*initField, rightNV.TypeAndValue)
        && !compiler->HasNativeConvertingCtorCandidate(initField->TypeName))
    {
        RefuseNativeStructFieldSource(*initField, fieldName, rightNV.TypeAndValue, expr);
        compiler->EndCastOccurrence(savedCastOcc);
        return;
    }
    if (onValue)
    {
        lambdaExpectedType = {};
        rightNV.CastOccurrenceId = thisCastOcc;
        compiler->EndCastOccurrence(savedCastOcc);
        onValue(rightNV, [&]() {
            suspendCompletedObject(&fieldName);
            llvm::SaveAndRestore valueSource(fieldValueSource_, expr);
            llvm::SaveAndRestore armStore(compiler->joinArmStore_, true);
            EmitOneFieldInit(structPtr, sd, typeName, fieldName, rightNV, ownedTempMark, site,
                             destinationIsFresh, deferForeignReplacementDrop);
            resumeCompletedObject();
        });
        return;
    }
    const bool initializedInPlace = (armFieldSret
        && compiler->pendingCxxSretDest_ == nullptr)
        || (fieldCallSlot.has_value() && fieldCallSlot->Consumed());
    fieldCallSlot.reset();
    if (armFieldSret)
    {
        compiler->pendingCxxSretDest_ = nullptr;
        compiler->pendingCxxSretTypeName_.clear();
        compiler->pendingCxxSretReturn_ = false;
        compiler->pendingCxxSretForFixedArray_ = false;
    }
    if (armFieldTernary)
    {
        const bool ternaryConsumed = compiler->pendingCxxTernaryDeclConsumed_;
        const bool ternaryFailed = compiler->pendingCxxTernaryDeclFailed_;
        compiler->pendingCxxTernaryDeclDest_ = nullptr;
        compiler->pendingCxxTernaryDeclTypeName_.clear();
        compiler->pendingCxxTernaryDeclConsumed_ = false;
        compiler->pendingCxxTernaryDeclFailed_ = false;
        if (ternaryFailed)
        {
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
            if (compiler->IsImmovableCFlatStruct(initField->TypeName))
            {
                LogErrorContext(site, std::format(
                    "cannot initialize field '{}' from a value of type '{}': the type is [immovable], so the "
                    "value may not be copied or moved into the aggregate (initialize the field in place)",
                    fieldName, SpellDiagnosticType(*compiler, *initField)));
                compiler->EndCastOccurrence(savedCastOcc);
                return;
            }
            LogErrorContext(site, std::format(
                "cannot initialize C++ class '{}' from this expression; use '{}(args)', a '{}' "
                "lvalue, or 'move <{}> lvalue' in each arm",
                compiler->DisplayCxxClassName(initField->TypeName),
                compiler->DisplayCxxClassName(initField->TypeName),
                compiler->DisplayCxxClassName(initField->TypeName),
                compiler->DisplayCxxClassName(initField->TypeName)));
            compiler->EndCastOccurrence(savedCastOcc);
            return;
        }
        if (ternaryConsumed)
        {
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
            compiler->EndCastOccurrence(savedCastOcc);
            compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                        fieldDestination, initField->TypeName);
            return;
        }
    }
    if (initializedInPlace)
    {
        compiler->EndCastOccurrence(savedCastOcc);
        compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                    fieldDestination, initField->TypeName);
        return;
    }
    // [immovable]: a brace-init field copies or moves its source into the new aggregate. A
    // borrowed field (pointer or alias) keeps the source in place; a fresh value is built in place.
    const auto declField = std::find_if(sd.StructFields.begin(), sd.StructFields.end(),
        [&](const auto& f) { return f.VariableName == fieldName; });
    if (declField != sd.StructFields.end() && !declField->Pointer && !declField->IsAlias
        && !rightNV.TypeAndValue.Pointer
        && !IsDefaultOnlyExpression(expr)
        && (rightNV.IsExplicitMove || !compiler->IsImmovableFreshOperand(rightNV))
        && compiler->IsImmovableType(rightNV.TypeAndValue.TypeName))
    {
        LogErrorContext(site, std::format(
            "cannot initialize field '{}' from a value of type '{}': the type is [immovable], so the "
            "value may not be copied or moved into the aggregate (initialize the field in place)",
            fieldName, SpellDiagnosticType(*compiler, rightNV.TypeAndValue)));
    }
    bool emittedLoweredMove = false;
    if (loweredMoveField)
    {
        suspendCompletedObject(&fieldName);
        emittedLoweredMove = EmitDeferredLoweredMoveIntoField(
            loweredMoveSlot, initField->TypeName, rightNV, fieldMoveExpr,
            destinationIsFresh, ownedTempMark);
        resumeCompletedObject();
    }
    if (emittedLoweredMove)
    {
        compiler->EndCastOccurrence(savedCastOcc);
        return;
    }
    if (initField != nullptr && rightNV.GenericFunctionValue)
        BindNamedFunctionToFuncPtrSlot(compiler, rightNV, *initField, site);
    // A bare named function binds its function-pointer field through the same by-name
    // rule as a declaration (GetFunctionForFuncPtr refuses what cannot bind).
    if (initField != nullptr && initField->IsFunctionPointer
        && llvm::isa_and_nonnull<llvm::Function>(rightNV.Primary) && !rightNV.CallerName.empty())
    {
        if (auto* correctFn = compiler->GetFunctionForFuncPtr(rightNV.CallerName,
                (int)initField->Rare.get().FuncPtrParams.size(), &initField->Rare.get().FuncPtrParams,
                initField, /*compareReturnOwnership*/ true))
            rightNV.Primary = correctFn;
    }
    // Variadic-ness and the bind rule are part of a function-pointer field's type, as for a declaration.
    // A generic-substituted closure field carries an encoded type name; its signature is the encoded one.
    LLVMBackend::TypeAndValue initSlotSig;
    if (initField != nullptr) initSlotSig = *initField;
    if (initField != nullptr && !initSlotSig.IsFunctionPointer && !initSlotSig.Pointer)
        if (const auto* enc = compiler->GetEncodedClosureType(initSlotSig.TypeName))
            initSlotSig = *enc;
    LLVMBackend::TypeAndValue initSourceSig = rightNV.TypeAndValue;
    if (initSourceSig.Rare.get().FuncPtrReturnTypeName.empty() && !initSourceSig.Pointer)
        if (const auto* enc = compiler->GetEncodedClosureType(initSourceSig.TypeName))
            initSourceSig = *enc;
    const bool initSourceIsNamedFunction =
        llvm::isa_and_nonnull<llvm::Function>(rightNV.Primary);
    if (initField != nullptr && initSlotSig.IsFunctionPointer
        && (initSourceSig.IsFunctionPointer || initSourceIsNamedFunction))
    {
        if (std::string why = compiler->FuncPtrValueOwnershipReason(
                rightNV, initSlotSig); !why.empty())
            LogErrorContext(site, std::format(
                "incompatible function pointer initializer: {}", why));
        if (initSourceSig.IsFunctionPointer)
        {
            if (compiler->ClosureValueCanAdaptToSlot(rightNV, initSlotSig))
                compiler->AdaptClosureValueToSlot(
                    LoadNamedVariable(rightNV), rightNV, initSlotSig);
            if (std::string why = compiler->DescribeFuncPtrValueMismatch(
                    initSlotSig, rightNV); !why.empty())
                LogErrorContext(site, why);
            else if (std::string constWhy = compiler->DescribeFuncPtrConstMismatch(
                    initSlotSig, rightNV); !constWhy.empty())
                LogErrorContext(site, constWhy);
        }
    }
    lambdaExpectedType = {};
    if (!stdFunctionField.empty())
    {
        // A std.function field takes a lambda through its function-pointer constructor.
        compiler->LowerNonCapturingClosureForCxx(
            rightNV, compiler->StdFunctionClosureSignature(stdFunctionField));
        if (std::string refusal = compiler->CxxClosureArgumentRefusal(
                rightNV, compiler->DisplayCxxClassName(stdFunctionField),
                compiler->StdFunctionClosureSignature(stdFunctionField));
            !refusal.empty())
            LogErrorContext(site, refusal);
    }
    rightNV.CastOccurrenceId = thisCastOcc;
    compiler->EndCastOccurrence(savedCastOcc);
    suspendCompletedObject(&fieldName);
    // A C++ aggregate field with reference members inherits its source's binding facts.
    llvm::Value* provenanceSource = rightNV.Storage;
    llvm::Value* provenanceValue = rightNV.Primary;
    {
        llvm::SaveAndRestore valueSource(fieldValueSource_, expr);
        const bool joinArm = expr != site->getRuleContext<CFlatParser::AssignmentExpressionContext>(0)
            && expr != site;
        llvm::SaveAndRestore armStore(compiler->joinArmStore_, joinArm);
        EmitOneFieldInit(structPtr, sd, typeName, fieldName, rightNV, ownedTempMark, site,
                         destinationIsFresh, deferForeignReplacementDrop);
    }
    if (initField != nullptr && !initField->Pointer && !initField->IsAlias
        && !initField->IsArrayView && initField->ConstArraySize == 0
        && !CollectCxxReferenceMembers(initField->TypeName).empty())
    {
        llvm::Value* fieldSlot = compiler->CreateCxxFieldGEP(sd, structPtr,
            initFieldIndex, fieldName + "_provenance");
        if (provenanceSource == nullptr
            || !CopyCxxReferenceMemberProvenance(fieldSlot, provenanceSource))
            RecordCxxCallResultReferenceProvenance(fieldSlot, initField->TypeName,
                provenanceValue, site);
    }
    resumeCompletedObject();
}

void MainListener::EmitConstructedFieldOverrides(
        llvm::Value* structPtr,
        const std::string& typeName,
        CFlatParser::InitializerListContext* ctx,
        bool retainUnwind,
        std::vector<std::pair<llvm::Value*, std::string>>* retainedUnwindSlots) {
        auto* compiler = Compiler(ctx);
        if (compiler->HasNonTrivialDestructor(typeName))
        {
            // The default constructor completed, so a later override may unwind through the full object.
            std::optional<LLVMBackend::UnwindPartialScope> completedObject;
            if (!retainUnwind) completedObject.emplace(*compiler);
            compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                        structPtr, typeName);
            if (retainUnwind && retainedUnwindSlots != nullptr)
                retainedUnwindSlots->emplace_back(structPtr, typeName);
            EmitFieldInitializer(structPtr, typeName, ctx, false, nullptr, false,
                                 structPtr, &typeName);
            return;
        }
        EmitFieldInitializer(structPtr, typeName, ctx, false, nullptr, false);
}

void MainListener::CoerceElementToString(
        LLVMBackend* compiler,
        LLVMBackend::NamedVariable& nv,
        llvm::Value*& val,
        antlr4::ParserRuleContext* ctx) {
        if (!val || val->getType() != cflat_llvm::PointerTo(compiler->builder->getInt8Ty()))
            return;
        // Every brace element into a string (list, dictionary, array, view) lands here: a proven
        // non-char pointer is refused before operator string(char*) reads it as text.
        LLVMBackend::TypeAndValue stringTV;
        stringTV.TypeName = "string";
        if (LLVMBackend::TypeAndValue shown; compiler->IsNonCharPointerValueIntoString(nv, stringTV, &shown, true))
        {
            LogErrorContext(ctx, compiler->NonCharPointerIntoStringText(shown));
            return;
        }

        llvm::Value* strVal = nullptr;
        auto* c = llvm::dyn_cast<llvm::Constant>(val);
        if ((c && compiler->IsStringLiteralConstant(c)) || compiler->IsStringLiteralOffset(val))
        {
            strVal = compiler->WrapStringLiteralAsString(val);
        }
        else if (!compiler->VisibleOperatorCandidates("operator string", "char").empty())
        {
            LLVMBackend::NamedVariable argNV;
            argNV.Primary = val;
            argNV.BaseType = val->getType();
            argNV.TypeAndValue.TypeName = "char";
            argNV.TypeAndValue.Pointer = true;
            strVal = compiler->CreateOverloadedConversionOperatorCall(
                "operator string", { argNV }, "char");
        }
        if (!strVal)
            return;

        LLVMBackend::TypeAndValue strTV;
        strTV.TypeName = "string";
        auto* strTy = compiler->GetType(strTV);
        auto* strAlloca = compiler->AllocaAtEntry(strTy, nullptr, "initlist_str");
        compiler->builder->CreateStore(strVal, strAlloca);

        nv = {};
        nv.Storage = strAlloca;
        nv.BaseType = strTy;   // move-param handling dyn_casts BaseType; must not be null
        nv.TypeAndValue.TypeName = "string";
        val = strVal;
    }

void MainListener::EmitPositionalFixedArrayInit(
        const std::string& name,
        const LLVMBackend::TypeAndValue& tv,
        CFlatParser::InitializerListContext* initList,
        llvm::Value* arraySize,
        size_t line,
        std::vector<std::pair<std::string, llvm::AllocaInst*>>& allocList) {
        auto* compiler = Compiler(initList);
        auto* arrAlloc = compiler->CreateLocalVariable(tv, nullptr, arraySize, line);
        allocList.push_back(std::pair(name, llvm::dyn_cast<llvm::AllocaInst>(arrAlloc)));
        EmitPositionalFixedArrayIntoSlot(name, tv, initList, arrAlloc);
    }

// A constructor call built over a live element: its arguments may read the old one, so the old value
// is set aside right before the call and destroyed after it.
void MainListener::DestroyElementBuiltOver(LLVMBackend* compiler, llvm::Value* elemPtr,
                                           llvm::Type* elemTy, const std::string& typeName) {
        auto* dtor = compiler->GetOrCreateFullDestructor(typeName);
        if (dtor == nullptr) return;
        auto* function = compiler->builder->GetInsertBlock()->getParent();
        for (auto* user : elemPtr->users())
        {
            auto* call = llvm::dyn_cast<llvm::CallBase>(user);
            if (call == nullptr || call->getFunction() != function || call->arg_size() == 0
                || call->getArgOperand(0) != elemPtr)
                continue;
            llvm::AllocaInst* old = nullptr;
            {
                llvm::IRBuilderBase::InsertPointGuard guard(*compiler->builder);
                compiler->builder->SetInsertPoint(call);
                old = compiler->AllocaAtEntry(elemTy, nullptr, "replaced.element");
                compiler->builder->CreateStore(
                    compiler->builder->CreateLoad(elemTy, elemPtr, "replaced.value"), old);
            }
            compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { old });
            return;
        }
    }

void MainListener::EmitPositionalFixedArrayIntoSlot(
        const std::string& name,
        const LLVMBackend::TypeAndValue& tv,
        CFlatParser::InitializerListContext* initList,
        llvm::Value* arrAlloc,
        bool updateExistingElements,
        bool rejectFrameBoundReferences) {
        auto* compiler = Compiler(initList);
        // `arr = { name = {...} }` names an ARRAY slot, which has no name. A brace element one
        // level down is a struct element and is routed to EmitFieldInitializer below, so this
        // check stays at the array level instead of recursing.
        bool rejectedNamedBrace = false;
        for (auto* fi : initList->fieldInit())
            if (fi->Identifier() != nullptr && fi->initializerList() != nullptr)
            {
                LogErrorContext(fi,
                    "nested named brace initializer is not supported in positional fixed-array elements");
                rejectedNamedBrace = true;
            }
        if (rejectedNamedBrace) return;
        auto elements = initList->fieldInit();
        const auto initialElements = elements;
        bool multidim = !tv.Rare.get().ConstInnerDimensions.empty();
        // A STRUCT element type is the only one a braced element can construct.
        auto* elemStructTy = (FixedArrayElementStars(tv) == 0 && !tv.IsArrayView
                              && !compiler->IsInterfaceType(tv.TypeName))
            ? compiler->GetDataStructureType(tv.TypeName)
            : nullptr;
        uint64_t n = tv.ConstArraySize;
        for (uint64_t d : tv.Rare.get().ConstInnerDimensions) n *= d;

        auto* arrTy = llvm::cast<llvm::ArrayType>(compiler->GetType(tv));
        auto* elemTy = arrTy->getElementType();
        // Inside a union the slot's bytes may belong to another member: destruction is explicit there.
        const bool insideUnion = IsUnionBraceSlot(arrAlloc);
        const bool dropLiveElements = updateExistingElements && !insideUnion;
        UnionBraceSlotScope unionElements(unionBraceSlots_);
        const bool cxxReferenceAggregateElements = elemStructTy != nullptr
            && compiler->IsForeignCxxAggregateClass(tv.TypeName)
            && HasForeignCxxAggregateReferenceMember(tv.TypeName, initList);
        std::function<size_t(const std::string&)> aggregateLeafCount;
        aggregateLeafCount = [&](const std::string& recordName) -> size_t {
            if (!compiler->IsForeignCxxAggregateClass(recordName)) return 1;
            const auto record = compiler->GetDataStructure(recordName);
            if (record.IsUnion) return record.StructFields.empty() ? 0 : 1;
            size_t count = 0;
            const size_t baseCount = compiler->CxxAggregateBaseCount(recordName);
            for (size_t baseIndex = 0; baseIndex < baseCount; ++baseIndex)
            {
                const std::string baseType = compiler->CxxAggregateBaseTypeAt(
                    recordName, baseIndex);
                if (!baseType.empty()) count += aggregateLeafCount(baseType);
            }
            for (const auto& field : record.StructFields)
            {
                const std::string fieldType = compiler->ResolveTypeAlias(field.TypeName);
                if (field.Pointer || field.ElemPointer || field.IsArrayView)
                {
                    ++count;
                    continue;
                }
                uint64_t arrayCount = field.ConstArraySize;
                for (uint64_t dimension : field.Rare.get().ConstInnerDimensions)
                    arrayCount *= dimension;
                if (arrayCount > 0)
                {
                    count += (size_t)arrayCount * aggregateLeafCount(fieldType);
                    continue;
                }
                count += aggregateLeafCount(fieldType);
            }
            return count;
        };
        const size_t elementLeafCount = cxxReferenceAggregateElements
            ? aggregateLeafCount(tv.TypeName) : 0;
        std::vector<std::pair<size_t, std::vector<CFlatParser::FieldInitContext*>>>
            referenceAggregateRows;
        std::vector<CFlatParser::FieldInitContext*> mappedArrayElements;
        bool hasMappedArrayElements = false;
        auto hasUninitializedReferenceMember = [&]() {
            return HasUninitializedForeignCxxAggregateReferenceMember(tv.TypeName, initList);
        };

        if (multidim)
        {
            uint64_t rowWidth = tv.Rare.get().ConstInnerDimensions.back();
            auto isEmptyBraceRow = [](CFlatParser::FieldInitContext* fi) {
                return fi->Identifier() == nullptr && fi->assignmentExpression().empty()
                    && fi->initializerList() == nullptr;
            };
            bool hasNested = false;
            for (auto* fi : elements)
                if (fi->initializerList() != nullptr || isEmptyBraceRow(fi))
                { hasNested = true; break; }

            bool hasBracedOuterElement = false;
            bool hasElidedOuterElement = false;
            for (auto* fi : elements)
            {
                hasBracedOuterElement |= fi->initializerList() != nullptr;
                hasElidedOuterElement |= !fi->assignmentExpression().empty();
            }
            if (!cxxReferenceAggregateElements && hasBracedOuterElement && hasElidedOuterElement)
            {
                LogErrorContext(initList,
                    "mixed braced and elided initializers are not supported for multi-dimensional fixed arrays");
                return;
            }

            // A char row can also be value-initialized with an empty brace.
            const bool charStringRows = tv.Rare.get().ConstInnerDimensions.size() == 1
                && elemTy->isArrayTy()
                && elemTy->getArrayElementType()->isIntegerTy(8)
                && std::all_of(elements.begin(), elements.end(), [&](auto* fi) {
                    return isEmptyBraceRow(fi) || fi->assignmentExpression().size() == 1;
                });
            if (charStringRows)
            {
                if (elements.size() > tv.ConstArraySize)
                {
                    LogErrorContext(initList, std::format(
                        "too many string rows for '{}[{}][{}]': got {} rows",
                        SpellType(*compiler, tv), tv.ConstArraySize, rowWidth, elements.size()));
                    return;
                }
                compiler->builder->CreateStore(llvm::Constant::getNullValue(arrTy), arrAlloc);
                llvm::Value* zero = compiler->builder->getInt32(0);
                for (size_t row = 0; row < elements.size(); row++)
                {
                    auto* fi = elements[row];
                    if (isEmptyBraceRow(fi)) continue;
                    if (fi->assignmentExpression().size() != 1)
                    {
                        LogErrorContext(fi, "multi-dimensional fixed-array initializers require nested braces or one string per char row");
                        return;
                    }
                    auto nv = ParseAssignmentExpressionNamed(fi->assignmentExpression(0));
                    auto* literal = llvm::dyn_cast_or_null<llvm::Constant>(LoadNamedVariable(nv));
                    auto* global = literal == nullptr ? nullptr
                        : llvm::dyn_cast<llvm::GlobalVariable>(literal->stripPointerCasts());
                    auto* bytes = global == nullptr ? nullptr
                        : llvm::dyn_cast<llvm::ConstantDataSequential>(global->getInitializer());
                    if (bytes == nullptr || !compiler->IsStringLiteralConstant(literal))
                    {
                        LogErrorContext(fi, "multi-dimensional char arrays require string literal rows");
                        return;
                    }
                    std::string text = bytes->getAsString().str();
                    if (!text.empty() && text.size() - 1 > rowWidth)
                    {
                        LogErrorContext(fi, std::format("string row has {} characters but '{}' has width {}",
                            text.size() - 1, SpellType(*compiler, tv), rowWidth));
                        return;
                    }
                    for (uint64_t col = 0; col < rowWidth; col++)
                    {
                        auto* colVal = compiler->builder->getInt32((uint32_t)col);
                        auto* rowVal = compiler->builder->getInt32((uint32_t)row);
                        auto* cell = compiler->builder->CreateInBoundsGEP(arrTy, arrAlloc,
                            {zero, rowVal, colVal}, "charrow");
                        uint8_t ch = col < text.size() ? (uint8_t)text[col] : 0;
                        compiler->builder->CreateStore(compiler->builder->getInt8(ch), cell);
                    }
                }
                return;
            }

            if (!hasNested && !cxxReferenceAggregateElements)
            {
                LogErrorContext(initList, std::format(
                    "flat initializer lists are not supported for '{}[{}]'; use nested braces matching each dimension",
                    SpellType(*compiler, tv), tv.ConstArraySize));
                return;
            }

            std::vector< CFlatParser::FieldInitContext* > flattened;
            const size_t dimensionCount = 1 + tv.Rare.get().ConstInnerDimensions.size();
            bool flattenFailed = false;
            std::function<void(CFlatParser::InitializerListContext*, size_t)> flatten =
                [&](CFlatParser::InitializerListContext* list, size_t depth) {
                    if (flattenFailed) return;
                    uint64_t expected = depth == 0 ? tv.ConstArraySize
                        : tv.Rare.get().ConstInnerDimensions[depth - 1];
                    if (list->fieldInit().size() > expected
                        && !(cxxReferenceAggregateElements
                            && depth + 1 == dimensionCount))
                    {
                        LogErrorContext(list, std::format(
                            "too many initializers at dimension {}: expected at most {}, got {}",
                            depth + 1, expected, list->fieldInit().size()));
                        flattenFailed = true;
                        return;
                    }
                    for (auto* fi : list->fieldInit())
                    {
                        if (depth + 1 < dimensionCount)
                        {
                            if (fi->initializerList() == nullptr)
                            {
                                if (isEmptyBraceRow(fi)) continue;
                                if (cxxReferenceAggregateElements) {
                                    flattened.push_back(fi);
                                    continue;
                                }
                                LogErrorContext(fi, "multi-dimensional fixed-array initializers require nested braces matching each dimension");
                                flattenFailed = true;
                                return;
                            }
                            flatten(fi->initializerList(), depth + 1);
                            if (flattenFailed) return;
                        }
                        else
                        {
                            // At the innermost dimension a brace IS the element for a struct
                            // element type ('P[2][2] a = { { {x=1}, ... } }'); for any other
                            // element type there is nothing a brace could construct.
                            if (fi->initializerList() != nullptr && elemStructTy == nullptr)
                            {
                                LogErrorContext(fi, "too many nested braces for fixed-array element");
                                flattenFailed = true;
                                return;
                            }
                            flattened.push_back(fi);
                        }
                    }
                };
            if (hasNested)
            {
                flatten(initList, 0);
                if (flattenFailed) return;
                elements = std::move(flattened);

                bool validRows = true;
                std::vector<std::pair<size_t,
                    std::vector<CFlatParser::FieldInitContext*>>> collectedRows;
                std::function<void(CFlatParser::InitializerListContext*, size_t, size_t)>
                    collectRows = [&](CFlatParser::InitializerListContext* list,
                                      size_t depth, size_t rowOrdinal) {
                        const size_t rank = 1 + tv.Rare.get().ConstInnerDimensions.size();
                        if (depth + 1 == rank)
                        {
                            collectedRows.emplace_back(rowOrdinal, list->fieldInit());
                            return;
                        }
                        const size_t expected = depth == 0
                            ? (size_t)tv.ConstArraySize
                            : (size_t)tv.Rare.get().ConstInnerDimensions[depth - 1];
                        size_t rowsPerElement = 1;
                        for (size_t dim = depth; dim + 1 < tv.Rare.get().ConstInnerDimensions.size(); ++dim)
                            rowsPerElement *= (size_t)tv.Rare.get().ConstInnerDimensions[dim];
                        const auto fields = list->fieldInit();
                        for (size_t i = 0; i < fields.size(); ++i)
                        {
                            if (isEmptyBraceRow(fields[i]))
                            {
                                for (size_t row = 0; row < rowsPerElement; ++row)
                                    collectedRows.emplace_back(rowOrdinal + i * rowsPerElement + row,
                                        std::vector<CFlatParser::FieldInitContext*>{});
                                continue;
                            }
                            if (fields[i]->initializerList() == nullptr)
                            {
                                validRows = false;
                                return;
                            }
                            collectRows(fields[i]->initializerList(), depth + 1,
                                rowOrdinal + i * rowsPerElement);
                            if (!validRows) return;
                        }
                        for (size_t i = fields.size(); i < expected; ++i)
                            for (size_t row = 0; row < rowsPerElement; ++row)
                                collectedRows.emplace_back(rowOrdinal + i * rowsPerElement + row,
                                    std::vector<CFlatParser::FieldInitContext*>{});
                    };
                collectRows(initList, 0, 0);
                if (validRows)
                {
                    if (cxxReferenceAggregateElements)
                        referenceAggregateRows = std::move(collectedRows);
                    else
                    {
                        mappedArrayElements.resize(n, nullptr);
                        size_t mappedCount = 0;
                        for (const auto& [rowOrdinal, row] : collectedRows)
                        {
                            for (size_t col = 0; col < row.size(); ++col)
                            {
                                const size_t slot = rowOrdinal * rowWidth + col;
                                if (slot >= mappedArrayElements.size())
                                {
                                    validRows = false;
                                    break;
                                }
                                mappedArrayElements[slot] = row[col];
                                ++mappedCount;
                            }
                            if (!validRows) break;
                        }
                        hasMappedArrayElements = validRows && mappedCount == elements.size();
                        if (!hasMappedArrayElements) mappedArrayElements.clear();
                    }
                }
            }
        }

        if (elements.size() > n && !cxxReferenceAggregateElements)
        {
            LogErrorContext(initList, std::format(
                "too many initializers for '{}[{}]': got {} elements",
                SpellType(*compiler, tv), n, elements.size()));
            return;
        }

        if (multidim)
        {
            while (elemTy->isArrayTy()) elemTy = elemTy->getArrayElementType();
        }
        // Zero-fill the whole array so unspecified trailing slots are well-defined.
        if (!updateExistingElements)
            compiler->builder->CreateStore(llvm::Constant::getNullValue(arrTy), arrAlloc);

        // The ELEMENT's type is what a stored value has to agree with, not the array's.
        LLVMBackend::TypeAndValue fixedElemTV = tv;
        int fixedElemTVStars = FixedArrayElementStars(tv);
        fixedElemTV.Pointer = fixedElemTVStars >= 1;
        fixedElemTV.ElemPointer = fixedElemTVStars >= 2;
        fixedElemTV.ConstArraySize = 0;
        fixedElemTV.IsArrayView = false;

        llvm::Value* zero = compiler->builder->getInt32(0);
        std::vector<llvm::Value*> elementPtrs;
        if (multidim)
        {
            // This caller needs every static element pointer; the shared walk may switch to a runtime loop.
            std::vector<uint64_t> dimensions;
            dimensions.reserve(tv.Rare.get().ConstInnerDimensions.size() + 1);
            dimensions.push_back(tv.ConstArraySize);
            dimensions.insert(dimensions.end(), tv.Rare.get().ConstInnerDimensions.begin(),
                              tv.Rare.get().ConstInnerDimensions.end());
            for (uint64_t flatIndex = 0; flatIndex < n; ++flatIndex)
            {
                uint64_t remaining = flatIndex;
                std::vector<llvm::Value*> indices{ zero };
                for (size_t dim = 0; dim < dimensions.size(); ++dim)
                {
                    uint64_t stride = 1;
                    for (size_t trailing = dim + 1; trailing < dimensions.size(); ++trailing)
                        stride *= dimensions[trailing];
                    uint64_t index = stride == 0 ? 0 : remaining / stride;
                    remaining = stride == 0 ? 0 : remaining % stride;
                    indices.push_back(compiler->builder->getInt32((uint32_t)index));
                }
                elementPtrs.push_back(compiler->builder->CreateInBoundsGEP(
                    arrTy, arrAlloc, indices, "arrelem"));
            }
        }
        // An unwind out of element i (or the value-initialized tail) destroys the elements
        // already built, newest first; element i itself never.
        LLVMBackend::UnwindPartialScope builtElements(*compiler);
        llvm::Value* builtElemPtr = nullptr;
        auto noteBuiltElement = [&]() {
            if (builtElemPtr != nullptr && elemStructTy != nullptr)
                compiler->NoteUnwindPartial(LLVMBackend::UnwindPartialEntry::Kind::Slot,
                                            builtElemPtr, tv.TypeName);
            builtElemPtr = nullptr;
        };
        uint64_t initializedElementCount = hasMappedArrayElements ? n : elements.size();
        const bool allAggregateElementsBraced = cxxReferenceAggregateElements
            && !elements.empty()
            && std::all_of(elements.begin(), elements.end(), [](auto* element) {
                return element->LeftBrace() != nullptr;
            });
        const bool hasUnbracedAggregateElement = cxxReferenceAggregateElements
            && std::any_of(elements.begin(), elements.end(), [](auto* element) {
                return element->LeftBrace() == nullptr;
            });
        const bool groupedReferenceAggregateElements = cxxReferenceAggregateElements
            && elementLeafCount > 0 && !elements.empty()
            && (allAggregateElementsBraced || hasUnbracedAggregateElement);
        if (groupedReferenceAggregateElements)
        {
            std::vector<std::vector<CFlatParser::FieldInitContext*>> aggregateElements;
            std::vector<size_t> aggregateElementIndices;
            const bool groupedByRows = multidim && !referenceAggregateRows.empty()
                && std::all_of(initialElements.begin(), initialElements.end(),
                    [](auto* row) { return row->LeftBrace() != nullptr; });
            if (groupedByRows)
            {
                const size_t rowWidth = (size_t)tv.Rare.get().ConstInnerDimensions.back();
                for (const auto& [rowOrdinal, row] : referenceAggregateRows)
                {
                    size_t sourceIndex = 0;
                    size_t rowElementIndex = 0;
                    while (sourceIndex < row.size())
                    {
                        auto* first = row[sourceIndex];
                        if (rowElementIndex >= rowWidth)
                        {
                            LogErrorContext(first, std::format(
                                "too many initializers at dimension {}: expected at most {}, got more",
                                tv.Rare.get().ConstInnerDimensions.size() + 1, rowWidth));
                            return;
                        }
                        if (first->LeftBrace() != nullptr)
                        {
                            aggregateElements.push_back({ first });
                            ++sourceIndex;
                        }
                        else
                        {
                            if (elementLeafCount > row.size() - sourceIndex)
                            {
                                LogErrorContext(first, std::format(
                                    "too few initializer clauses for C++ aggregate array element '{}'",
                                    SpellType(*compiler, fixedElemTV)));
                                return;
                            }
                            aggregateElements.emplace_back(
                                row.begin() + static_cast<std::ptrdiff_t>(sourceIndex),
                                row.begin() + static_cast<std::ptrdiff_t>(sourceIndex + elementLeafCount));
                            sourceIndex += elementLeafCount;
                        }
                        aggregateElementIndices.push_back(rowOrdinal * rowWidth + rowElementIndex);
                        ++rowElementIndex;
                    }
                    while (rowElementIndex < rowWidth)
                    {
                        aggregateElements.emplace_back();
                        aggregateElementIndices.push_back(rowOrdinal * rowWidth + rowElementIndex);
                        ++rowElementIndex;
                    }
                }
                initializedElementCount = referenceAggregateRows.size() * rowWidth;
            }
            else
            {
                size_t sourceIndex = 0;
                while (sourceIndex < elements.size())
                {
                    auto* first = elements[sourceIndex];
                    if (first->LeftBrace() != nullptr)
                    {
                        aggregateElements.push_back({ first });
                        ++sourceIndex;
                    }
                    else
                    {
                        if (elementLeafCount > elements.size() - sourceIndex)
                        {
                            LogErrorContext(first, std::format(
                                "too few initializer clauses for C++ aggregate array element '{}'",
                                SpellType(*compiler, fixedElemTV)));
                            return;
                        }
                        aggregateElements.emplace_back(
                            elements.begin() + static_cast<std::ptrdiff_t>(sourceIndex),
                            elements.begin() + static_cast<std::ptrdiff_t>(sourceIndex + elementLeafCount));
                        sourceIndex += elementLeafCount;
                    }
                    aggregateElementIndices.push_back(aggregateElements.size() - 1);
                }
                initializedElementCount = aggregateElements.size();
            }
            if (aggregateElements.size() > n
                || std::any_of(aggregateElementIndices.begin(), aggregateElementIndices.end(),
                    [&](size_t index) { return index >= n; }))
            {
                LogErrorContext(initList, std::format(
                    "too many initializers for '{}[{}]': expected at most {} elements",
                    SpellType(*compiler, tv), n, n));
                return;
            }
            auto* globalOwner = llvm::dyn_cast<llvm::GlobalVariable>(arrAlloc);
            for (size_t index = 0; index < aggregateElements.size(); ++index)
            {
                noteBuiltElement();
                const size_t elementIndex = aggregateElementIndices[index];
                auto* elemPtr = multidim
                    ? elementPtrs[elementIndex]
                    : compiler->builder->CreateInBoundsGEP(arrTy, arrAlloc,
                        { zero, compiler->builder->getInt32((uint32_t)elementIndex) }, "arrelem");
                auto& group = aggregateElements[index];
                if (group.empty())
                {
                    if (!updateExistingElements && hasUninitializedReferenceMember())
                    {
                        LogErrorContext(initList, std::format(
                            "reference member must be initialized in C++ aggregate array element '{}'",
                            SpellType(*compiler, fixedElemTV)));
                        return;
                    }
                    builtElemPtr = updateExistingElements ? nullptr : elemPtr;
                    if (!updateExistingElements
                        && compiler->CxxElementNeedsDefaultConstruction(tv.TypeName))
                    {
                        if (compiler->CxxEmptyBraceUsesListCtor(tv.TypeName))
                            EmitCxxEmptyBraceConstruct(elemPtr, tv.TypeName, initList, true);
                        else
                        {
                            std::string ctorError;
                            if (!compiler->EmitCxxArrayDefaultConstruction(tv.TypeName,
                                    elemPtr, elemStructTy, compiler->builder->getInt64(1),
                                    ctorError))
                                LogErrorContext(initList, ctorError);
                        }
                    }
                    continue;
                }
                auto* first = group.front();
                builtElemPtr = updateExistingElements ? nullptr : elemPtr;
                if (dropLiveElements)
                    if (auto* dtor = compiler->GetOrCreateFullDestructor(tv.TypeName))
                        compiler->EmitReplacementDestructor(dtor, elemPtr, tv.TypeName);
                if (group.size() == 1 && first->LeftBrace() != nullptr
                    && first->initializerList() != nullptr
                    && !first->initializerList()->fieldInit().empty())
                {
                    TryEmitForeignCxxAggregateBraceInit(tv.TypeName,
                        first->initializerList(), first, elemPtr, true, false,
                        globalOwner, rejectFrameBoundReferences);
                }
                else if (group.size() == 1 && first->LeftBrace() != nullptr)
                    EmitBraceElementIntoFixedSlot(elemPtr, elemStructTy, tv.TypeName,
                        first, rejectFrameBoundReferences);
                else
                    TryEmitForeignCxxAggregateBraceInitFields(tv.TypeName, group,
                        first, elemPtr, true, false, globalOwner,
                        rejectFrameBoundReferences);
            }
            noteBuiltElement();
        }
        const size_t elementLoopCount = hasMappedArrayElements ? (size_t)n : elements.size();
        for (size_t i = 0; !groupedReferenceAggregateElements && i < elementLoopCount; i++)
        {
            noteBuiltElement();
            auto* fi = hasMappedArrayElements ? mappedArrayElements[i] : elements[i];
            // Each element is one full expression: its `++` lands before the next element reads.
            FullExpressionPostfixScope elementPostfix(this, ExpressionHasPostfixIncDec(fi));
            llvm::Value* idx = compiler->builder->getInt32((uint32_t)i);
            auto* elemPtr = multidim
                ? elementPtrs[i]
                : compiler->builder->CreateInBoundsGEP(arrTy, arrAlloc, { zero, idx }, "arrelem");
            builtElemPtr = updateExistingElements ? nullptr : elemPtr;
            if (fi == nullptr)
            {
                builtElemPtr = nullptr;
                if (!updateExistingElements && elemStructTy != nullptr)
                {
                    if (compiler->GetFunction(tv.TypeName) != nullptr)
                    {
                        ConstructDefaultArrayElement(compiler, tv.TypeName, elemPtr, false);
                        builtElemPtr = elemPtr;
                    }
                    else if (compiler->CxxElementNeedsDefaultConstruction(tv.TypeName))
                    {
                        if (hasUninitializedReferenceMember())
                        {
                            LogErrorContext(initList, std::format(
                                "reference member must be initialized in C++ aggregate array element '{}'",
                                SpellType(*compiler, fixedElemTV)));
                            return;
                        }
                        if (compiler->CxxEmptyBraceUsesListCtor(tv.TypeName))
                            EmitCxxEmptyBraceConstruct(elemPtr, tv.TypeName, initList, true);
                        else
                        {
                            std::string ctorError;
                            if (!compiler->EmitCxxArrayDefaultConstruction(
                                    tv.TypeName, elemPtr, elemStructTy,
                                    compiler->builder->getInt64(1), ctorError))
                                LogErrorContext(initList, ctorError);
                        }
                        builtElemPtr = elemPtr;
                    }
                }
                continue;
            }
            // A BRACED element carries no assignmentExpression at all (CFlat.g4 fieldInit's
            // '{' initializerList? '}' alternative), so it must be split off before the
            // expression read - that read is what walked a null context and crashed.
            if (FieldInitIsBraceElement(fi))
            {
                if (elemStructTy == nullptr)
                {
                    LogErrorContext(fi, std::format(
                        "a brace initializer is not allowed for element {} of '{}': element type "
                        "'{}' is not a struct, so there are no fields to initialize",
                        i, name,
                        [&]() {
                            auto elementTV = tv;
                            elementTV.Pointer = false;
                            elementTV.ElemPointer = false;
                            elementTV.PointerDepth = 0;
                            elementTV.IsArrayView = false;
                            elementTV.IsNullable = false;
                            return SpellType(*compiler, elementTV)
                                + std::string(FixedArrayElementStars(tv), '*');
                        }()));
                    continue;
                }
                llvm::Value* braceIdx = compiler->builder->getInt32((uint32_t)i);
                auto* braceElemPtr = multidim
                    ? elementPtrs[i]
                    : compiler->builder->CreateInBoundsGEP(arrTy, arrAlloc, { zero, braceIdx }, "arrelem");
                if (updateExistingElements)
                {
                    if (auto* elementList = fi->initializerList())
                    {
                        if (insideUnion) unionBraceSlots_.push_back(braceElemPtr);
                        LLVMBackend::UnwindPartialScope elementOverride(*compiler);
                        EmitFieldInitializer(braceElemPtr, tv.TypeName, elementList, false,
                                             nullptr, /*deferForeignReplacementDrop*/ true);
                    }
                }
                else
                {
                    if (!multidim)
                        compiler->NoteBraceNestedSlot(braceElemPtr, arrAlloc,
                            "[" + std::to_string(i) + "]");
                    EmitBraceElementIntoFixedSlot(braceElemPtr, elemStructTy, tv.TypeName, fi,
                                                  rejectFrameBoundReferences);
                }
                continue;
            }
            auto* assignment = fi->assignmentExpression(0);
            const bool clangMovePick = compiler->CxxMovePickNeedsClang(tv.TypeName);
            const bool cxxElement = !fixedElemTV.Pointer && !fixedElemTV.ElemPointer
                && !fixedElemTV.IsArrayView
                && (compiler->IsForeignNontrivialCxxClass(tv.TypeName) || clangMovePick);
            const bool loweredCxxElement = !fixedElemTV.Pointer && !fixedElemTV.ElemPointer
                && !fixedElemTV.IsArrayView && compiler->IsLoweredCFlatOnlyStruct(tv.TypeName);
            auto* moveExpr = TopLevelMoveExpression(assignment);

            // A C++ move keeps the source object alive; do not route it through CFlat's
            // destructive ParseMoveExpression before calling the C++ move constructor.
            if (cxxElement && moveExpr != nullptr)
            {
                auto* inner = moveExpr->unaryExpression();
                const std::string sourceName = inner != nullptr ? inner->getText() : std::string();
                if (IsBareIdentifierText(sourceName))
                {
                    auto* source = compiler->FindLiveNamedVariable(sourceName);
                    if (source != nullptr && source->Storage != nullptr
                        && !source->TypeAndValue.Pointer
                        && source->TypeAndValue.TypeName == tv.TypeName)
                    {
                        if (source->IsMoved || source->ExplicitlyMovedNull)
                        {
                            LogMovedUse(moveExpr, sourceName,
                                        IsPointeeMoveUse(*source) && source->CallerName == sourceName, true);
                        }
                        else
                        {
                            compiler->SetCurrentDebugLocation(moveExpr->getStart()->getLine());
                            compiler->EmitCxxCopyOrMoveConstruct(
                                tv.TypeName, elemPtr, source->Storage, /*useMove*/ true,
                                "into a fixed-array element", {}, false, false,
                                /*forceClangPick*/ true);
                            compiler->MarkVariableMoved(sourceName);
                        }
                        continue;
                    }
                }
            }

            // A single C++ call can construct directly in the fresh array slot, matching the
            // scalar declaration path. More complex expressions use the temporary-then-move path.
            bool cxxSretArmed = false;
            std::optional<CxxSretResultSlotScope> elementCallSlot;
            if (cxxElement)
            {
                // Per element: a temporary left by an EARLIER element must not mark this one movable.
                compiler->lastCxxRetTemp_ = nullptr;
                compiler->lastCxxRetValue_ = nullptr;
            }
            if (cxxElement && moveExpr == nullptr)
            {
                const std::string text = assignment->getText();
                // An assignment shows the slot only to its own operator call (CxxAssignSretScope).
                const bool singleCall = (!text.empty() && text.back() == ')'
                        && std::count(text.begin(), text.end(), '(') == 1)
                    || SoleAssignmentExpression(assignment) != nullptr;
                if (singleCall)
                {
                    compiler->pendingCxxSretDest_ = elemPtr;
                    compiler->pendingCxxSretTypeName_ = tv.TypeName;
                    compiler->pendingCxxSretForFixedArray_ = true;
                    cxxSretArmed = true;
                }
                // RETELIDE: a CFlat callee fed nested calls or temporaries builds in the element slot.
                else if (const void* site = CxxSretElementCallSite(assignment, tv.TypeName))
                    elementCallSlot.emplace(compiler, true, site, elemPtr, tv.TypeName);
            }
            // A native ctor that may capture `this` builds the element in its slot (one ctor call).
            else if (!cxxElement && moveExpr == nullptr && !fixedElemTV.Pointer
                && !fixedElemTV.ElemPointer && !fixedElemTV.IsArrayView
                && compiler->IsNativeValueConstructor(tv.TypeName,
                    LLVMBackend::TypeAndValue{ .TypeName = tv.TypeName }, {})
                && FieldInitializerIsSingleCall(assignment))
            {
                compiler->pendingCxxSretDest_ = elemPtr;
                compiler->pendingCxxSretTypeName_ = tv.TypeName;
                compiler->pendingCxxSretForFixedArray_ = true;
                cxxSretArmed = true;
            }
            auto elementOwnedTempMark = compiler->MarkOwnedTemps();
            LLVMBackend::NamedVariable nv;
            {
                DeclExpectedTypeScope elementExpectedScope(&declExpectedType, fixedElemTV, true);
                if (loweredCxxElement && moveExpr != nullptr)
                {
                    LoweredBraceMoveScope deferMove(*this, moveExpr, tv.TypeName, elemPtr);
                    nv = ParseAssignmentExpressionNamed(assignment);
                }
                else
                    nv = ParseAssignmentExpressionNamed(assignment);
            }
            BindNamedFunctionToFuncPtrSlot(compiler, nv, fixedElemTV, assignment);
            if (std::string why = compiler->FuncPtrValueOwnershipReason(nv, fixedElemTV); !why.empty())
                LogErrorContext(assignment, std::format(
                    "incompatible function pointer initializer: {}", why));
            const bool cxxSretConsumed = (cxxSretArmed
                && compiler->pendingCxxSretDest_ == nullptr)
                || (elementCallSlot.has_value() && elementCallSlot->Consumed());
            elementCallSlot.reset();
            if (cxxSretArmed)
            {
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                compiler->pendingCxxSretForFixedArray_ = false;
            }
            if (cxxSretConsumed)
            {
                if (dropLiveElements && !cxxElement)
                    DestroyElementBuiltOver(compiler, elemPtr, elemTy, tv.TypeName);
                continue;
            }
            if (loweredCxxElement && moveExpr != nullptr && nv.TypeAndValue.IsMove
                && nv.Storage != nullptr && nv.Storage != elemPtr)
            {
                if (dropLiveElements)
                    if (auto* dtor = compiler->GetOrCreateFullDestructor(tv.TypeName))
                        compiler->EmitReplacementDestructor(dtor, elemPtr, tv.TypeName);
                const std::string movedName = compiler->FindVariableNameByStorage(nv.Storage);
                if (!movedName.empty()) compiler->MarkVariableNotExplicitlyMovedNull(movedName);
                compiler->EmitCxxCopyOrMoveConstruct(tv.TypeName, elemPtr, nv.Storage,
                    /*useMove*/ true, "into a fixed-array element");
                compiler->FlushOwnedTempsSince(elementOwnedTempMark, nullptr, nullptr);
                noteBuiltElement();
                continue;
            }
            if (loweredCxxElement && moveExpr != nullptr && nv.Storage == nullptr)
            {
                if (dropLiveElements)
                    if (auto* dtor = compiler->GetOrCreateFullDestructor(tv.TypeName))
                        compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { elemPtr });
                auto sourceNV = nv;
                sourceNV.TypeAndValue.IsMove = true;
                sourceNV.IsExplicitMove = true;
                sourceNV.IsRvalue = true;
                auto* sourceValue = sourceNV.Primary != nullptr
                    ? sourceNV.Primary : LoadNamedVariable(sourceNV);
                if (sourceValue == nullptr || !EmitLoweredValueIntoSlot(compiler, tv.TypeName,
                        elemPtr, sourceNV, sourceValue, moveExpr, "into a fixed-array element"))
                    continue;
                compiler->FlushOwnedTempsSince(elementOwnedTempMark, nullptr, nullptr);
                noteBuiltElement();
                continue;
            }
            llvm::Value* val = LoadNamedVariable(nv);
            if (!val) continue;

            if (RejectUnusableElementCopy(fi, nv, fixedElemTV, i, name))
                continue;

            // A scalar element of a struct array is `T(u)`, as a struct brace field is (plan part 2).
            if (elemStructTy != nullptr && !fixedElemTV.Pointer && fixedElemTV.ConstArraySize == 0
                && !nv.TypeAndValue.Pointer
                && (val->getType()->isIntegerTy() || val->getType()->isFloatingPointTy())
                && compiler->ConvertThroughNativeConvertingCtor(nv, fixedElemTV,
                    /*cxxValueClass*/ true, assignment->getText())
                    == LLVMBackend::CxxConvertingCtorResult::Converted)
            {
                val = nv.Primary != nullptr ? nv.Primary : LoadNamedVariable(nv);
                if (val == nullptr) continue;
            }

            // A class-holding struct is built, moved or copied in the slot, never stored by bits.
            if (loweredCxxElement && !dropLiveElements && !nv.TypeAndValue.Pointer
                && val->getType() == compiler->GetType(fixedElemTV))
            {
                EmitClassValueIntoFieldSlot("into a fixed-array element", fixedElemTV,
                                            assignment, nv, val, elemPtr);
                compiler->FlushOwnedTempsSince(elementOwnedTempMark, nullptr, nullptr);
                noteBuiltElement();
                continue;
            }

            compiler->RejectImplicitPointeePointerStore(nv, fixedElemTV);

            if (RejectImplicitPrimitiveToPointer(
                    fi, fixedElemTV, nv, val, "brace-initialize",
                    std::format("element {} of '{}'", i, name)))
                continue;

            if (RejectImplicitPointerToNumber(
                    fi, fixedElemTV, nv, val, "brace-initialize",
                    std::format("element {} of '{}'", i, name)))
                continue;
            if (RejectConstDiscardingConversion(fi, nv, val, fixedElemTV))
                continue;

            // Aggregate leg of the code-value store gate: `Rec*[2] arr = { w, w };`.
            RejectCodeValueIntoDataSlot(fi, nv, fixedElemTV, "brace-initialize",
                                        std::format("element {} of '{}' of", i, name));
            // A string LITERAL is a 'const char*', never a 'T*' - the ELEMENT leg of the same gate
            // the scalar store sites apply. The element's type is what a stored value must agree
            // with, so this reads fixedElemTV, not the array's own type.
            RejectStringLiteralIntoStructPointer(fi, fixedElemTV, val,
                                        std::format("element {} of '{}'", i, name));
            // A C++ class pointer element converts like any store (base offset, downcast refused).
            val = compiler->AdjustCxxPointerForStore(fixedElemTV, nv.TypeAndValue, val,
                                                     std::format("element {} of '{}'", i, name));

            // Thin sibling of the widen elsewhere: positional fixed-array brace-init into a
            // thin function<> element fed a raw pointer (spelled or generic-encoded).
            {
                const LLVMBackend::TypeAndValue* clo = fixedElemTV.IsFunctionPointer
                    ? &fixedElemTV : compiler->GetEncodedClosureType(fixedElemTV.TypeName);
                if (clo && clo->IsThinFnPtr() && !fixedElemTV.Pointer && fixedElemTV.ConstArraySize == 0
                    && val->getType()->isPointerTy() && !val->getType()->isStructTy())
                {
                    compiler->CheckThinFnPtrAssignProvenance(val, nv,
                        std::format("'{}[{}]'", name, i));
                    val = compiler->BareFunctionToThinValue(val, clo);
                }
            }

            // Array-aggregate leg of the temp-unique-field escape. This lowering is NOT
            // EmitOneFieldInit, so the struct brace-init leg could never see it.
            GuardOwningTempUniqueFieldEscape(
                nv, std::format("element {} of array '{}'", i, name), fi);

            if (tv.TypeName == "string"
                && val->getType() == cflat_llvm::PointerTo(compiler->builder->getInt8Ty()))
            {
                LLVMBackend::NamedVariable tmp = nv;
                CoerceElementToString(compiler, tmp, val, fi);
            }
            // Interface element: same boxing/rebox the struct-field brace path applies.
            if (!tv.ElemPointer && compiler->IsInterfaceType(tv.TypeName))
            {
                // `I[2] q = { u, u }`: a unique owner lends its object, as `q[0] = u` does.
                if (!tv.IsUnique) LendCoreUniqueToImplementedInterface(fi, nv, val, tv.TypeName);
                val = CoerceInitValueToInterface(nv, val, tv.TypeName, fi);
            }

            if (cxxElement)
            {
                EmitForeignCxxValueIntoSlot(fixedElemTV, elemPtr, nv, val,
                    elementOwnedTempMark, "into a fixed-array element", fi,
                    /*intoFreshSlot*/ true);
                continue;
            }
            // `T*[2] a = { px, ... }`: element twin of the `a[0] = px;` borrow door.
            if (!multidim && fixedElemTV.Pointer && !fixedElemTV.IsArrayView
                && compiler->StoredValueMayBorrowAddress(nv))
                compiler->NoteBraceSlotBorrow(arrAlloc, "[" + std::to_string(i) + "]");
            // `unique I[2] a = { um(4) };`: an owner of a concrete class is released into the element's
            // interface through the core ctor, as `a[0] = um(4);` does.
            if (!fixedElemTV.Pointer && !fixedElemTV.ElemPointer && !fixedElemTV.IsArrayView
                && compiler->IsCoreUniqueType(fixedElemTV.TypeName)
                && compiler->IsInterfaceType(MangledGenericArgument(*compiler, fixedElemTV.TypeName))
                && !UnmovedCoalesceOwner(assignment).empty())
            {
                const std::string owner = UnmovedCoalesceOwner(assignment);
                LogErrorContext(fi, std::format(
                    "cannot initialize a unique interface array element from a borrowed value - '{}' still "
                    "owns its object; write 'move {}', or use each arm in its own branch", owner, owner));
            }
            if (val->getType()->isStructTy() && !fixedElemTV.Pointer && !fixedElemTV.ElemPointer
                && !nv.TypeAndValue.Pointer && compiler->IsCoreUniqueType(fixedElemTV.TypeName)
                && compiler->IsInterfaceType(MangledGenericArgument(*compiler, fixedElemTV.TypeName))
                && !(compiler->IsCoreUniqueType(nv.TypeAndValue.TypeName)
                    && compiler->ResolveTypeAlias(nv.TypeAndValue.TypeName)
                        == compiler->ResolveTypeAlias(fixedElemTV.TypeName)))
            {
                const std::string sourceName = compiler->BorrowedSourceDisplayName(nv);
                if (nv.IsBorrowed || nv.IsAliasBorrow || nv.TypeAndValue.IsAlias
                    || !IsOwnedUniqueInitializerSource(compiler, nv, val, false))
                    LogErrorContext(fi, sourceName.empty()
                        ? std::string("cannot initialize a unique interface array element from a borrowed value - "
                                      "the source still owns it; use 'new', a 'move' expression, or a move-returning call")
                        : std::format("cannot initialize a unique interface array element from borrowed value '{}' - "
                                      "the source still owns it; use 'new', a 'move' expression, or a move-returning call",
                                      sourceName));
                else
                {
                    auto ctorArg = nv;
                    ctorArg.Primary = val;
                    ctorArg.BaseType = val->getType();
                    ctorArg.IsOwning = true;
                    ctorArg.IsExplicitMove = true;
                    if (auto* converted = compiler->CreateOverloadedFunctionCall(
                            fixedElemTV.TypeName, { ctorArg }, true))
                        val = converted;
                    compiler->lastOwningResult = false;
                    compiler->lastCallReturnsOwned = false;
                }
            }
            ConsumeOwningBraceElementSource(nv, val, elemPtr, fixedElemTV, tv.TypeName,
                "an array element", fi);
            // Update mode: the element is live (the aggregate's constructor built it), so destroy
            // it before the store, as the braced override does. val is already an owned value.
            if (dropLiveElements)
                if (auto* dtor = compiler->GetOrCreateFullDestructor(tv.TypeName))
                    compiler->builder->CreateCall(dtor->getFunctionType(), dtor, { elemPtr });
            // SINKOWN r2 e1/e4: a named closure source is cloned as `a[0] = f` clones it (`move f` transfers).
            // The element then owns that env, so the owned-closure flush must not free it (SINKOWN B2).
            if (val->getType() == compiler->GetClosureFatPtrType())
            {
                val = CloneClosureFromNamedSource(nv, val, fi);
                compiler->UnregisterOwnedClosureTemp(val);
            }
            {
                LLVMBackend::NativeBraceScope braceScope(*compiler);
                compiler->CreateAssignment(val, elemPtr,
                    nv.TypeAndValue.IsUnsignedInteger() != -1, elemTy, fixedElemTV.IsUnsignedInteger() != -1);
            }
        }
        noteBuiltElement();

        /*
         * C++ VALUE-INITIALIZES the slots past a short positional list, which for a class with a
         * nontrivial default constructor means calling it. The zero fill above left that tail
         * unconstructed while scope exit still destroyed all N. The tail is contiguous in the
         * flat layout (elementPtrs is built in row-major order), so one walk covers it.
         */
        if (elemStructTy != nullptr && initializedElementCount < n
            && compiler->GetFunction(tv.TypeName) == nullptr)
        {
            if (hasUninitializedReferenceMember())
            {
                LogErrorContext(initList, std::format(
                    "reference member must be initialized in C++ aggregate array element '{}'",
                    SpellType(*compiler, fixedElemTV)));
                return;
            }
            if (compiler->CxxElementNeedsDefaultConstruction(tv.TypeName))
            {
                uint64_t first = initializedElementCount;
                llvm::Value* tailBase = multidim
                    ? elementPtrs[first]
                    : compiler->builder->CreateInBoundsGEP(
                        arrTy, arrAlloc, { zero, compiler->builder->getInt32((uint32_t)first) },
                        "arrtail");
                std::string ctorError;
                if (compiler->CxxEmptyBraceUsesListCtor(tv.TypeName))
                {
                    // Each unlisted slot is value-initialized from `{}`: the list constructor, n == 0.
                    for (uint64_t slot = first; slot < n; ++slot)
                    {
                        llvm::Value* slotPtr = multidim
                            ? elementPtrs[slot]
                            : compiler->builder->CreateInBoundsGEP(
                                arrTy, arrAlloc, { zero, compiler->builder->getInt32((uint32_t)slot) },
                                "arrslot");
                        EmitCxxEmptyBraceConstruct(slotPtr, tv.TypeName, initList, true);
                    }
                }
                else if (!compiler->EmitCxxArrayDefaultConstruction(
                        tv.TypeName, tailBase, elemStructTy,
                        compiler->builder->getInt64(n - first), ctorError))
                {
                    LogErrorContext(initList, ctorError);
                    return;
                }
            }
        }
        /*
         * A native struct tail takes the element's own default, field defaults or CFlat constructor,
         * exactly as an omitted element does; the zero fill above would leave `0` where clang keeps
         * `7`. Update mode keeps the elements the containing aggregate already built.
         */
        if (!updateExistingElements && elemStructTy != nullptr && initializedElementCount < n
            && compiler->GetFunction(tv.TypeName) != nullptr)
        {
            uint64_t first = initializedElementCount;
            llvm::Value* tailBase = multidim
                ? elementPtrs[first]
                : compiler->builder->CreateInBoundsGEP(
                    arrTy, arrAlloc, { zero, compiler->builder->getInt32((uint32_t)first) }, "arrtail");
            compiler->EmitArrayConstructionWalk(
                tailBase, elemStructTy, n - first, tv.TypeName,
                [&](llvm::Value* elemPtr)
                {
                    ConstructDefaultArrayElement(compiler, tv.TypeName, elemPtr, false);
                });
        }
    }

/*
 * The element-CONSTRUCTION twin of the fixed-array-element assignment arm. A positional brace
 * list bit-copied an owning lvalue source into the slot, so the source and the new element both
 * destructed one resource (double free). Defer to T through the shared decision: a copyable owner
 * COPIES (source stays live), a non-copyable one MOVES and the source lvalue is zeroed, with
 * MarkVariableMoved for a named slot. NO drop-old - the slot was zero-filled by the caller and is
 * being constructed, not overwritten; that is the container-slot decision, not the assignment one.
 * `string` elements carry a runtime owned bit instead of a copy()/move classification, so they get
 * their own deep-copy leg, exactly as in the assignment arm.
 */
bool MainListener::ConsumeOwningBraceElementSource(
        const LLVMBackend::NamedVariable& nv,
        llvm::Value*& val,
        llvm::Value* elemPtr,
        const LLVMBackend::TypeAndValue& elemTV,
        const std::string& elemTypeName,
        const char* destKind,
        antlr4::ParserRuleContext* ctx) {
        auto* compiler = Compiler(ctx);
        if (val == nullptr || !val->getType()->isStructTy()) return false;
        if (elemTV.Pointer || elemTV.ElemPointer || elemTV.IsArrayView) return false;
        if (elemTypeName == "string")
        {
            // The slot is CONSTRUCTED (the caller zero-filled the array), so no drop-old: deep-copy
            // an LVALUE source so the element owns an independent buffer, and adopt a `move` /
            // owned temp as-is (dropping it from the temp-flush list, or the flush frees the
            // element's buffer at end of statement). Mirrors the struct-field brace-init arm.
            // With no storage, a string nothing here owns (a call result, a temporary's field) is a view.
            const bool view = nv.Storage == nullptr && !nv.IsOwningString
                && !compiler->IsPendingOwnedStringTemp(val) && !llvm::isa<llvm::Constant>(val);
            if ((nv.Storage != nullptr || view) && !nv.TypeAndValue.IsMove)
            {
                if (view && compiler->IsProducedStringCallResult(val))
                    compiler->RegisterOwnedStringTemp(val);
                val = compiler->EmitOwnedStringDeepCopy(val);
            }
            compiler->UnregisterOwnedStringTemp(val);
            TransferMoveStringOwnershipOnStore(nv, ctx);
            return true;
        }
        if (compiler->IsInterfaceType(elemTypeName)) return false;

        const bool sameResolvedType = compiler->ResolveTypeAlias(nv.TypeAndValue.TypeName)
            == compiler->ResolveTypeAlias(elemTypeName);
        const bool sourceIsOwningValue = compiler->IsOwningValueType(nv.TypeAndValue.TypeName);
        if (!nv.TypeAndValue.IsMove
            && !nv.TypeAndValue.Pointer && !nv.TypeAndValue.ElemPointer
            && !nv.TypeAndValue.IsArrayView && !nv.TypeAndValue.IsInterfacePointer
            && !nv.TypeAndValue.IsFunctionPointer
            && elemPtr != nv.Storage
            && sameResolvedType
            && sourceIsOwningValue
            && RejectAliasBorrowAdoption(nv, val, destKind, ctx))
            return false;

        // An owning value read off a temporary moves out of it, as in a brace field.
        if (nv.MovableTempField && sameResolvedType && sourceIsOwningValue
            && !nv.TypeAndValue.Pointer && !nv.TypeAndValue.IsMove
            && nv.RarePtrs.get().MoveTempStructAlloca != nullptr)
        {
            compiler->ClearMovableTempField(nv.RarePtrs.get().MoveTempStructType,
                nv.RarePtrs.get().MoveTempStructAlloca, nv.RarePtrs.get().MoveTempFieldIndex,
                val->getType(), nv.TernaryTempAlreadyRegistered);
            return true;
        }

        // A source with STORAGE is an lvalue: a named slot (alloca/global) or an INDIRECT one
        // (`*ap`, `w.b`, `arr[i]`) whose Storage is the GEP / loaded address, and has no name.
        bool srcIsNamedSlot = nv.Storage != nullptr
            && (llvm::isa<llvm::AllocaInst>(nv.Storage)
                || llvm::isa<llvm::GlobalVariable>(nv.Storage))
            && !nv.CallerName.empty();
        bool srcIsOwningAssignLvalue = nv.Storage != nullptr
            && !SourceIsDanglingAliasBorrow(compiler, nv)
            && (srcIsNamedSlot || nv.TypeAndValue.TypeName != "string");
        if (!srcIsOwningAssignLvalue) return false;
        // An explicit `move` source keeps its existing lowering (it already nulls the source), so
        // it is excluded here on the same predicate the assignment arm uses.
        if (nv.TypeAndValue.IsMove && !nv.IsOwningStruct) return false;
        if (nv.TypeAndValue.Pointer || nv.TypeAndValue.IsArrayView
            || nv.TypeAndValue.IsInterfacePointer || nv.TypeAndValue.IsFunctionPointer) return false;
        if (elemPtr == nv.Storage) return false;
        // Same type on both sides (alias-resolved, per the `using` lesson): a mismatch must fall
        // through untouched to the existing cast diagnostic.
        if (!sameResolvedType) return false;
        if (!sourceIsOwningValue) return false;
        // A tuple literal's owned strings already belong to its stage (call results adopted,
        // named sources copied by PrepareTupleLiteralStringsForAdoption): adopt the stage bits.
        // Copying them here leaked the stage's owner (HeapAudit).
        if (nv.IsTupleLiteral && nv.TupleStagePrepared) return true;

        AssignSourceKind kind;
        val = ClassifyOwningAssignSource(val, nv.TypeAndValue.TypeName,
                                         nv.TypeAndValue.IsMove, ctx, kind);
        if (kind != AssignSourceKind::Move) return true;
        if (RejectConsumeOfBorrowedByValueParamField(compiler, nv, ctx)) return false;
        if (RejectImplicitConsumeOfOutlivingOwner(compiler, nv, nv.TypeAndValue.IsMove, ctx)) return false;
        compiler->builder->CreateStore(
            llvm::ConstantAggregateZero::get(val->getType()), nv.Storage);
        // Only a named slot has a spelling to report a later use of; an indirect lvalue
        // (field/element/deref) is consumed silently, exactly as `move w.b` already is.
        if (srcIsNamedSlot)
            compiler->MarkVariableMoved(nv.CallerName);
        return true;
    }

std::string MainListener::DescribeInitializerPath(const std::string& callerName,
                                               const std::string& fieldName) {
        if (callerName.empty()) return "arr";
        if (fieldName.empty()) return callerName;
        return callerName + "." + fieldName;
    }

int MainListener::FixedArrayElementStars(const LLVMBackend::TypeAndValue& tv) {
        return tv.ValuePointerDepth();
    }

std::string MainListener::DescribeArrayShape(const LLVMBackend::TypeAndValue& tv) const {
        // A simd element keeps its own spelling: TypeName is only the LANE type, so without this
        // a simd<float,4>[2] reads as 'float[2]'. Wording only - the shape is unchanged.
        LLVMBackend::TypeAndValue elemType = tv;
        elemType.Pointer = false;
        elemType.ElemPointer = false;
        elemType.PointerDepth = 0;
        elemType.IsArrayView = false;
        std::string elem = SpellType(*compilerLLVM, elemType);
        if (tv.IsSimd) elem = std::format("simd<{},{}>", elem, tv.SimdLanes);
        std::string text = elem + std::string(FixedArrayElementStars(tv), '*');
        text += std::format("[{}]", tv.ConstArraySize);
        for (uint64_t d : tv.Rare.get().ConstInnerDimensions) text += std::format("[{}]", d);
        return text;
    }

std::string MainListener::DescribeArrayShape(const std::string& typeName, int stars, uint64_t n,
                                          const std::vector<uint64_t>& innerDims) {
        std::string text = typeName + std::string(stars, '*');
        text += std::format("[{}]", n);
        for (uint64_t d : innerDims) text += std::format("[{}]", d);
        return text;
    }

void MainListener::EmitFixedArrayLiteralStore(antlr4::ParserRuleContext* ctx,
                                 const LLVMBackend::TypeAndValue& typeAndValue,
                                 llvm::Value* alloc, llvm::ArrayType* destArrTy,
                                 llvm::Constant* rightConst) {
        if (auto* elements = FixedArrayLiteralConstant(ctx, typeAndValue, destArrTy, rightConst))
            Compiler(ctx)->builder->CreateStore(elements, alloc);
}

llvm::Constant* MainListener::FixedArrayLiteralConstant(antlr4::ParserRuleContext* ctx,
                                 const LLVMBackend::TypeAndValue& typeAndValue,
                                 llvm::ArrayType* destArrTy,
                                 llvm::Constant* rightConst) {
        auto* compiler = Compiler(ctx);
        // The literal's GLOBAL byte initializer is lowered into the destination aggregate:
        // a pointer-to-array cast reads pointer bits and is invalid IR.
        auto* literalGlobal = llvm::dyn_cast<llvm::GlobalVariable>(rightConst->stripPointerCasts());
        llvm::Constant* literalInit = literalGlobal == nullptr ? nullptr : literalGlobal->getInitializer();
        // An all-NUL pooled literal, "" included, is stored as zeroinitializer.
        const bool literalKnown = llvm::isa_and_nonnull<llvm::ConstantAggregateZero,
                                                        llvm::ConstantDataSequential>(literalInit);
        if (!literalKnown || !destArrTy->getElementType()->isIntegerTy(8))
        {
            LogErrorContext(ctx, std::format(
                "cannot initialize fixed array '{}' from this string literal",
                DescribeArrayShape(typeAndValue)));
            return nullptr;
        }
        std::string bytes;
        if (auto* zeroInit = llvm::dyn_cast<llvm::ConstantAggregateZero>(literalInit))
            bytes.assign(llvm::cast<llvm::ArrayType>(zeroInit->getType())->getNumElements(), '\0');
        else
            bytes = llvm::cast<llvm::ConstantDataSequential>(literalInit)->getAsString().str();
        // The pooled global includes its terminating NUL. C permits an exact
        // fit without it, but not fewer slots than the visible bytes.
        size_t visible = bytes.empty() ? 0 : bytes.size() - 1;
        if (visible > typeAndValue.ConstArraySize)
            LogErrorContext(ctx, std::format(
                "too many initializers for '{}[{}]': string literal has {} characters",
                SpellType(*compiler, typeAndValue), typeAndValue.ConstArraySize, visible));
        std::vector<llvm::Constant*> elements;
        elements.reserve((size_t)typeAndValue.ConstArraySize);
        for (size_t i = 0; i < typeAndValue.ConstArraySize; ++i)
        {
            uint8_t ch = i < bytes.size() ? (uint8_t)bytes[i] : 0;
            elements.push_back(llvm::ConstantInt::get(destArrTy->getElementType(), ch));
        }
        return llvm::ConstantArray::get(destArrTy, elements);
}

std::string MainListener::OwningWholeArrayCopyError(antlr4::ParserRuleContext* ctx,
                                                    const LLVMBackend::TypeAndValue& tv)
{
    return std::format("cannot copy or move a whole fixed array '{}' - its element type '{}' owns "
        "a resource and has no copy. Use 'move' on the source array, or move its elements one by one.",
        DescribeArrayShape(tv), SpellType(*Compiler(ctx), tv));
}

bool MainListener::NamesWholeFixedArray(const LLVMBackend::NamedVariable& nv,
                                        LLVMBackend::TypeAndValue& type, llvm::Value*& storage)
{
        type = LLVMBackend::RowAsFixedArray(nv.TypeAndValue);
        if (type.ConstArraySize == 0 || type.IsArrayView || type.IsFlexibleArrayMember
            || type.IsZeroLengthArrayMember || type.IsIncompleteArrayGlobal)
            return false;
        storage = nv.Storage;
        if (storage == nullptr && nv.Primary != nullptr && nv.Primary->getType()->isPointerTy()
            && !llvm::isa<llvm::Constant>(nv.Primary))
            storage = nv.Primary;
        return storage != nullptr
            && llvm::isa_and_nonnull<llvm::ArrayType>(compilerLLVM->GetType(type));
}

bool MainListener::StoreWholeFixedArray(antlr4::ParserRuleContext* ctx,
        const LLVMBackend::TypeAndValue& destType, llvm::Value* dest,
        const LLVMBackend::NamedVariable& source, WholeArrayStore kind,
        const LLVMBackend::NamedVariable* destNV)
{
        auto* compiler = Compiler(ctx);
        LLVMBackend::TypeAndValue sourceType;
        llvm::Value* sourceStorage = nullptr;
        if (!NamesWholeFixedArray(source, sourceType, sourceStorage)) return false;
        const bool assign = kind == WholeArrayStore::Assign || kind == WholeArrayStore::FieldReplace;
        const std::string destText = DescribeArrayShape(destType);
        const std::string sourceText = DescribeArrayShape(sourceType);
        const bool sameElement = compiler->ResolveTypeAlias(sourceType.TypeName)
                == compiler->ResolveTypeAlias(destType.TypeName)
            && FixedArrayElementStars(sourceType) == FixedArrayElementStars(destType)
            && sourceType.IsSimd == destType.IsSimd
            && (!destType.IsFunctionPointer || destText == sourceText);
        if (!sameElement || sourceType.ConstArraySize != destType.ConstArraySize
            || sourceType.Rare.get().ConstInnerDimensions != destType.Rare.get().ConstInnerDimensions)
        {
            if (kind == WholeArrayStore::Assign)
                LogErrorContext(ctx, std::format(
                    "cannot assign fixed array '{}' from '{}' - a fixed-array copy requires "
                    "identical element type and extents", destText, sourceText));
            else
                LogErrorContext(ctx, std::format(
                    "cannot initialize fixed array '{}' from '{}' - a fixed-array copy requires "
                    "identical element type and extents", destText, sourceText));
            return false;
        }

        // A moved source was checked where `move` read it.
        if (!source.IsExplicitMove) CheckMovedValueRead(source, sourceStorage);
        const std::string& elem = destType.TypeName;
        const bool address = LLVMBackend::FixedArrayElementIsAddress(destType);
        const bool plain = compiler->FixedArrayElementIsPlain(destType);
        const bool runsCxx = !plain && compiler->FixedArrayElementRunsCxx(elem);
        // An array field of a temporary this statement owns hands its elements over.
        const bool useMove = source.IsExplicitMove
            || (source.FromOwningTempField && source.MovableTempField)
            || (runsCxx && compiler->IsFieldOfOwnedStructTemp(sourceStorage, source.Primary));
        if (address)
        {
            // The conversion rules of one element: `const T*` elements never become `T*` ones.
            LLVMBackend::NamedVariable sourceElement;
            sourceElement.TypeAndValue = sourceType;
            LLVMBackend::TypeAndValue destElement = destType;
            for (auto* element : { &sourceElement.TypeAndValue, &destElement })
            {
                element->ConstArraySize = 0;
                if (element->Rare.engaged()) element->Rare.mut().ConstInnerDimensions.clear();
            }
            if (!destType.IsFunctionPointer && !destType.IsInterface)
            {
                const std::string destName = destNV == nullptr ? destType.VariableName
                    : !destNV->FieldName.empty() ? destNV->FieldName.get() : destNV->CallerName.get();
                if (RejectConstRecordPointeeStore(ctx, destElement, sourceElement, "array element", destName))
                    return false;
                // The check reads the const levels off the loaded element; the load is for it alone.
                auto& builder = *compiler->builder;
                std::vector<llvm::Value*> first(2 + sourceType.Rare.get().ConstInnerDimensions.size(),
                                                builder.getInt64(0));
                auto* slot = builder.Insert(llvm::GetElementPtrInst::CreateInBounds(
                    compiler->GetType(sourceType), sourceStorage, first, "array.const.slot"));
                auto* loaded = builder.CreateLoad(builder.getPtrTy(), slot, "array.const.elem");
                const bool rejected = RejectConstDiscardingConversion(ctx, sourceElement, loaded, destElement);
                loaded->eraseFromParent();
                slot->eraseFromParent();
                if (rejected) return false;
            }
        }
        if (!address && !source.IsExplicitMove && compiler->IsImmovableType(elem))
        {
            LogErrorContext(ctx, std::format(
                "cannot copy fixed array '{}': its element type is [immovable], so an element may not be "
                "copied or moved (construct the elements in place instead)", sourceText));
            return false;
        }
        if (!plain)
        {
            // The struct-valued store checks; only the presence and class of the value are read.
            auto* value = llvm::UndefValue::get(compiler->builder->getInt8Ty());
            if (destNV != nullptr && RejectStoreIntoBorrowedField(compiler, *destNV, ctx)) return false;
            const bool toField = kind == WholeArrayStore::Field || kind == WholeArrayStore::FieldReplace
                || (destNV != nullptr && !destNV->FieldName.empty());
            if (toField ? RejectAliasStoreIntoField(source, value, ctx)
                        : sourceStorage != dest && RejectAliasBorrowAdoption(source, value,
                              "an owning variable", ctx))
                return false;
            if (!useMove && !compiler->IsForeignNontrivialCxxClass(elem)
                && !compiler->IsCopyableType(elem))
            {
                LogErrorContext(ctx, OwningWholeArrayCopyError(ctx, sourceType));
                return false;
            }
        }

        auto* arrayType = compiler->GetType(destType);
        compiler->SetCurrentDebugLocation(ctx->getStart()->getLine());
        // Both sides spell one slot (`a = a`, `p.h = p.h`, `h = h` in a method).
        const bool sameSlotSpelled = destNV != nullptr && (dest == sourceStorage
            || (destNV->CallerName == source.CallerName && destNV->FieldName == source.FieldName
                && destNV->FieldPathText == source.FieldPathText && destNV->MovePathKey == source.MovePathKey
                && (!destNV->FieldName.empty()
                    || (!destNV->TypeAndValue.VariableName.empty()
                        && destNV->TypeAndValue.VariableName == source.TypeAndValue.VariableName))));
        auto emit = [&](bool live) {
            return compiler->EmitWholeFixedArrayStore(destType, arrayType, dest, sourceStorage, live,
                useMove, sameSlotSpelled, assign ? "in fixed-array assignment" : "in fixed-array initialization");
        };
        const bool wholeVariable = destNV != nullptr && !destNV->CallerName.empty()
            && destNV->FieldName.empty() && !destNV->IsElementAccess;
        // A released array (`_ = move a;`) holds destroyed C++ objects: they are constructed, not assigned.
        llvm::Value* liveFlag = assign && runsCxx && wholeVariable
            ? destNV->RarePtrs.get().ConditionalDropFlag : nullptr;
        bool emitted = true;
        if (liveFlag != nullptr)
        {
            auto* liveBlock = compiler->CreateBasicBlock("array.assign.live");
            auto* rawBlock = compiler->CreateBasicBlock("array.assign.raw");
            auto* joinBlock = compiler->CreateBasicBlock("array.assign.join");
            compiler->CreateConditionJump(compiler->builder->CreateLoad(
                compiler->builder->getInt1Ty(), liveFlag, "array.assign.livef"), liveBlock, rawBlock);
            compiler->SwitchToBlock(liveBlock);
            emitted = emit(true);
            if (compiler->IsInsertBlockLive()) compiler->CreateJump(joinBlock);
            compiler->SwitchToBlock(rawBlock);
            emitted = emit(false) && emitted;
            if (compiler->IsInsertBlockLive()) compiler->CreateJump(joinBlock);
            compiler->SwitchToBlock(joinBlock);
        }
        else
            emitted = emit(assign && !(runsCxx && wholeVariable && destNV->ExplicitlyMovedNull));
        if (!emitted)
        {
            LogErrorContext(ctx, std::format("cannot {} fixed array '{}' element by element",
                                             useMove ? "move" : "copy", sourceText));
            return false;
        }
        // A row of a temporary's array field was moved out of the spilled copy: the temporary
        // still owns those elements, so they are emptied there too.
        if (useMove && !runsCxx && source.FromOwningTempField && source.MovableTempField)
            compiler->ClearMovableTempField(source.RarePtrs.get().MoveTempStructType,
                source.RarePtrs.get().MoveTempStructAlloca, source.RarePtrs.get().MoveTempFieldIndex,
                arrayType, source.TernaryTempAlreadyRegistered);
        // The destination is live again.
        if (wholeVariable)
        {
            compiler->MarkVariableUnmoved(destNV->CallerName);
            compiler->MarkVariableNotExplicitlyMovedNull(destNV->CallerName);
        }
        return true;
}

void MainListener::RefuseFixedArraySource(antlr4::ParserRuleContext* ctx,
                                 const LLVMBackend::TypeAndValue& destTV,
                                 const std::string& srcTypeName, bool srcPointer,
                                 bool srcElemPointer, int srcPointerDepth,
                                 uint64_t srcConstArraySize,
                                 const std::vector<uint64_t>& srcInnerDims) {
        auto* compiler = Compiler(ctx);
        std::string destText = DescribeArrayShape(destTV);

        // A VIEW source is the only array-shaped thing with no compile-time extent, so the copy
        // cannot be sized. (The caller guarantees array-shaped, so this IS the view case.)
        if (srcConstArraySize == 0)
        {
            LogErrorContext(ctx, std::format(
                "cannot initialize fixed array '{}' from array-view '{}[]' - a view carries no "
                "compile-time extent, so the copy cannot be sized. Declare '{}[] {}' to bind the "
                "view instead, or copy the elements in a loop.",
                destText, SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = srcTypeName }),
                SpellType(*compiler, destTV), destTV.VariableName));
            return;
        }

        int destStars = FixedArrayElementStars(destTV);
        int srcStars = srcPointerDepth > 0 ? srcPointerDepth
            : (srcElemPointer ? 2 : (srcPointer ? 1 : 0));
        LLVMBackend::TypeAndValue srcBase;
        srcBase.TypeName = srcTypeName;
        const std::string srcSpelling = SpellType(*compiler, srcBase);
        std::string srcText = DescribeArrayShape(srcSpelling, srcStars, srcConstArraySize,
                                                 srcInnerDims);
        if (srcTypeName != destTV.TypeName || srcStars != destStars
            || srcConstArraySize != destTV.ConstArraySize
            || srcInnerDims != destTV.Rare.get().ConstInnerDimensions)
        {
            LogErrorContext(ctx, std::format(
                "cannot initialize fixed array '{}' from '{}' - a fixed-array copy requires "
                "identical element type and extents", destText, srcText));
            return;
        }

        LogErrorContext(ctx, std::format(
            "cannot copy fixed array '{}' from this expression - it does not name an array in memory. "
            "Bind the array to a local first.", destText));
    }

void MainListener::EmitFixedArrayDefaultInit(llvm::Value* arrAlloc, const LLVMBackend::TypeAndValue& tv,
                                             antlr4::ParserRuleContext* where, bool forceRoot) {
        auto* compiler = Compiler(where);
        auto structData = compiler->GetDataStructure(tv.TypeName);
        auto* arrTy = llvm::dyn_cast_or_null<llvm::ArrayType>(compiler->GetType(tv));
        if (structData.StructType == nullptr || arrTy == nullptr) return;

        // Total slots: the outer extent times every inner dimension (T[N][M] is N*M structs).
        uint64_t n = tv.ConstArraySize;
        for (uint64_t d : tv.Rare.get().ConstInnerDimensions) n *= d;
        if (n == 0) return;

        // A foreign C++ element with a nontrivial default constructor: run that constructor once
        // per slot. The zero store below would skip it while scope exit still destroys all N.
        if (compiler->GetFunction(tv.TypeName) == nullptr
            && compiler->CxxElementNeedsDefaultConstruction(tv.TypeName))
        {
            std::string ctorError;
            if (!compiler->EmitCxxArrayDefaultConstruction(
                    tv.TypeName, arrAlloc, structData.StructType,
                    compiler->builder->getInt64(n), ctorError))
            {
                if (where != nullptr) LogErrorContext(where, ctorError);
                else compiler->LogErrorMessage("{}", { ctorError });
            }
            return;
        }

        // An owning default (its constructor allocates a resource) must be built independently in
        // each slot: a single seed replicated bitwise would alias one resource across all N slots
        // and double-free at teardown. The walk is shared with the destruction path so the two
        // traversals cannot drift.
        if (compiler->GetFunction(tv.TypeName) && compiler->IsOwningValueType(tv.TypeName))
        {
            compiler->EmitArrayConstructionWalk(
                arrAlloc, structData.StructType, n, tv.TypeName,
                [&](llvm::Value* elemPtr)
                {
                    ConstructDefaultArrayElement(compiler, tv.TypeName, elemPtr, forceRoot);
                });
            return;
        }

        // No default constructor: one store of the whole array, which lowers to a single memset.
        if (compiler->GetFunction(tv.TypeName) == nullptr)
        {
            compiler->builder->CreateStore(llvm::Constant::getNullValue(arrTy), arrAlloc);
            return;
        }

        // A construction that folds to a COMPILE-TIME CONSTANT has no side effect to run (the
        // fold declines on any callee that writes memory), so replicating it is observationally
        // identical to constructing N times - and keeps the single store for the common case.
        LLVMBackend::DeclTypeAndValue elemDecl;
        static_cast<LLVMBackend::TypeAndValue&>(elemDecl) = tv;
        elemDecl.ConstArraySize = 0;
        if (elemDecl.Rare.engaged()) elemDecl.Rare.mut().ConstInnerDimensions.clear();
        if (auto* folded = TryFoldGlobalDefaultConstruction(elemDecl))
        {
            if (folded->isNullValue())
                compiler->builder->CreateStore(llvm::Constant::getNullValue(arrTy), arrAlloc);
            else
                compiler->builder->CreateStore(
                    SplatConstantOverFixedArray(folded, arrTy), arrAlloc);
            return;
        }

        // Otherwise the element default is non-trivial: run it ONCE PER ELEMENT, the same rule
        // C++ applies to `S a[N]`. A single seed replicated bitwise runs its effects once.
        compiler->EmitArrayConstructionWalk(
            arrAlloc, structData.StructType, n, tv.TypeName,
            [&](llvm::Value* elemPtr)
            {
                ConstructDefaultArrayElement(compiler, tv.TypeName, elemPtr, forceRoot);
            });
    }

llvm::Constant* MainListener::CoerceConstantToArrayElement(
        LLVMBackend* compiler, llvm::Constant* c, llvm::Type* elemTy,
        const LLVMBackend::TypeAndValue& sourceTV) {
        if (c->getType() == elemTy) return c;
        if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(c))
        {
            if (elemTy->isIntegerTy())
            {
                const bool sourceUnsigned = sourceTV.IsUnsignedInteger() != -1
                    || compiler->ResolveTypeAlias(sourceTV.TypeName) == "bool"
                    || ci->getBitWidth() == 1;
                const unsigned destBits = elemTy->getIntegerBitWidth();
                const llvm::APInt value = sourceUnsigned
                    ? ci->getValue().zextOrTrunc(destBits)
                    : ci->getValue().sextOrTrunc(destBits);
                return llvm::ConstantInt::get(elemTy, value);
            }
            if (elemTy->isFloatingPointTy())
            {
                const bool sourceUnsigned = sourceTV.IsUnsignedInteger() != -1
                    || compiler->ResolveTypeAlias(sourceTV.TypeName) == "bool"
                    || ci->getBitWidth() == 1;
                return LLVMBackend::ConvertIntegerConstantToFloatingPoint(
                    ci, elemTy, sourceUnsigned);
            }
        }
        else if (auto* cf = llvm::dyn_cast<llvm::ConstantFP>(c))
        {
            if (elemTy->isFloatingPointTy())
            {
                llvm::APFloat v = cf->getValueAPF();
                bool lost = false;
                v.convert(elemTy->getFltSemantics(), llvm::APFloat::rmNearestTiesToEven, &lost);
                return llvm::ConstantFP::get(elemTy->getContext(), v);
            }
        }
        else if (c->isNullValue())
        {
            return llvm::Constant::getNullValue(elemTy);
        }
        return nullptr;
    }

void MainListener::EmitGlobalFixedArrayInit(
        const std::string& name,
        const LLVMBackend::TypeAndValue& tv,
        CFlatParser::InitializerListContext* initList,
        bool positionalArray,
        CFlatParser::DirectDeclaratorContext* direct,
        antlr4::ParserRuleContext* errCtx, bool threadLocal,
        bool hiddenBacking, llvm::ArrayType* typeOverride,
        llvm::GlobalVariable** backingResult) {
        auto* compiler = Compiler(errCtx);
        if (backingResult != nullptr) *backingResult = nullptr;
        // The whole array lowers as the local does (the fallback) when the element type allows it.
        if (globalArrayFallbackAllowed_ && HasNestedNamedBrace(initList))
        {
            globalArrayFallbackRequested_ = true;
            return;
        }
        if (RejectNestedNamedBraceInitializer(initList,
                "nested named brace initializer is not supported in global fixed-array elements")) return;
        auto* arrTy = typeOverride != nullptr ? typeOverride
            : llvm::dyn_cast<llvm::ArrayType>(compiler->GetType(tv));
        if (arrTy == nullptr)
        {
            LogErrorContext(errCtx, "invalid global fixed-array initializer type");
            return;
        }
        auto* elemTy = arrTy->getElementType();
        uint64_t n = tv.ConstArraySize;

        bool emptyInit = (initList == nullptr || initList->fieldInit().empty());
        llvm::Constant* arrConst = nullptr;
        const bool cxxReferenceAggregateArray = !emptyInit && positionalArray
            && !tv.Pointer && !tv.ElemPointer && !tv.IsAlias && !tv.IsArrayView
            && compiler->IsForeignCxxAggregateClass(tv.TypeName)
            && HasForeignCxxAggregateReferenceMember(tv.TypeName, errCtx);
        // Every element `{}` of a C++ class: the startup walk builds each one through the empty-brace
        // route (the default ctor, else the list ctor), so the stored constant is only zero storage.
        // The outer `{}` of a C++-class array is the same thing: every element value-initialized at startup.
        const bool cxxEmptyBraceElems = emptyInit
            ? (n != 0 && compiler->IsCxxRecord(tv.TypeName) && !tv.Pointer && !tv.ElemPointer && !tv.IsAlias
               && !tv.IsArrayView && tv.Rare.get().ConstInnerDimensions.empty())
            : (positionalArray && IsCxxEmptyBraceArrayInit(tv, initList));

        if (hiddenBacking && n != 0 && cxxReferenceAggregateArray)
            LogErrorContext(errCtx, std::format(
                "a global array view of '{}' cannot initialize elements that need a runtime constructor",
                SpellType(*compiler, tv)));
        if (hiddenBacking && n != 0 && cxxEmptyBraceElems
            && compiler->CxxElementNeedsDefaultConstruction(tv.TypeName))
            LogErrorContext(errCtx, std::format(
                "a global array view of '{}' cannot initialize elements that need a runtime constructor",
                SpellType(*compiler, tv)));
        if (hiddenBacking && n != 0 && emptyInit
            && compiler->GetFunction(tv.TypeName) != nullptr)
            LogErrorContext(errCtx, std::format(
                "a global array view of '{}' cannot initialize elements that need a runtime constructor",
                SpellType(*compiler, tv)));

        if (cxxReferenceAggregateArray)
            arrConst = llvm::Constant::getNullValue(arrTy);
        else if (emptyInit)
        {
            if (compiler->IsCxxRecord(tv.TypeName))
            {
                std::string ctorError;
                compiler->TryBindCxxImplicitDefaultCtor(tv.TypeName, ctorError);
                if (!ctorError.empty()) LogErrorContext(errCtx, ctorError);
                if (compiler->FindCxxDefaultCtor(tv.TypeName) == nullptr
                    && !compiler->CxxEmptyBraceUsesListCtor(tv.TypeName))
                {
                    std::string ambiguityError;
                    if (compiler->CxxDefaultCtorAmbiguityError(tv.TypeName, ambiguityError))
                        LogErrorContext(errCtx, ambiguityError);
                    LogErrorContext(errCtx, std::format(
                        "C++ class '{}' has no default constructor cflat can call",
                        compiler->DisplayCxxClassName(tv.TypeName)));
                }
            }
            // Empty `{}` -> zero-init, same as `= default`.
            arrConst = llvm::Constant::getNullValue(arrTy);
        }
        else if (positionalArray)
        {
            if (!tv.Rare.get().ConstInnerDimensions.empty())
            {
                std::vector<uint64_t> dimensions{ tv.ConstArraySize };
                dimensions.insert(dimensions.end(), tv.Rare.get().ConstInnerDimensions.begin(),
                                 tv.Rare.get().ConstInnerDimensions.end());
                uint64_t totalElements = 1;
                for (uint64_t dimension : dimensions) totalElements *= dimension;

                std::vector<llvm::ArrayType*> arrayTypes;
                llvm::Type* leafTy = arrTy;
                for (size_t depth = 0; depth < dimensions.size(); ++depth)
                {
                    auto* dimensionTy = llvm::dyn_cast<llvm::ArrayType>(leafTy);
                    if (dimensionTy == nullptr)
                    {
                        LogErrorContext(errCtx, "invalid nested fixed-array initializer type");
                        return;
                    }
                    arrayTypes.push_back(dimensionTy);
                    leafTy = dimensionTy->getElementType();
                }

                auto elements = initList->fieldInit();
                auto isEmptyBraceRow = [](CFlatParser::FieldInitContext* fi) {
                    return fi->Identifier() == nullptr && fi->assignmentExpression().empty()
                        && fi->initializerList() == nullptr;
                };
                const bool hasNested = std::any_of(elements.begin(), elements.end(),
                    [&](auto* fi) { return fi->initializerList() != nullptr || isEmptyBraceRow(fi); });
                const bool hasBracedOuterElement = std::any_of(elements.begin(), elements.end(),
                    [](auto* fi) { return fi->initializerList() != nullptr; });
                const bool hasElidedOuterElement = std::any_of(elements.begin(), elements.end(),
                    [](auto* fi) { return !fi->assignmentExpression().empty(); });
                if (hasBracedOuterElement && hasElidedOuterElement)
                {
                    LogErrorContext(initList,
                        "mixed braced and elided initializers are not supported for multi-dimensional fixed arrays");
                    return;
                }

                const bool charStringRows = dimensions.size() == 2 && leafTy->isIntegerTy(8)
                    && std::all_of(elements.begin(), elements.end(), [&](auto* fi) {
                        return isEmptyBraceRow(fi) || fi->assignmentExpression().size() == 1;
                    });
                std::vector<CFlatParser::FieldInitContext*> leaves;
                std::vector<size_t> leafIndices;
                if (charStringRows)
                {
                    if (elements.size() > dimensions.front())
                    {
                        LogErrorContext(initList, std::format(
                            "too many string rows for '{}[{}][{}]': got {} rows",
                            SpellType(*compiler, tv), dimensions.front(), dimensions.back(), elements.size()));
                        return;
                    }
                }
                else
                {
                    if (!hasNested)
                    {
                        LogErrorContext(initList, std::format(
                            "flat initializer lists are not supported for '{}[{}]'; use nested braces matching each dimension",
                            SpellType(*compiler, tv), tv.ConstArraySize));
                        return;
                    }
                    std::vector<std::pair<size_t,
                        std::vector<CFlatParser::FieldInitContext*>>> rows;
                    bool validRows = true;
                    std::function<void(CFlatParser::InitializerListContext*, size_t, size_t)>
                        collectRows = [&](CFlatParser::InitializerListContext* list,
                                          size_t depth, size_t rowOrdinal) {
                            const auto fields = list->fieldInit();
                            const size_t expected = dimensions[depth];
                            if (fields.size() > expected)
                            {
                                validRows = false;
                                LogErrorContext(list, std::format(
                                    "too many initializers at dimension {}: expected at most {}, got {}",
                                    depth + 1, expected, fields.size()));
                                return;
                            }
                            if (depth + 1 == dimensions.size())
                            {
                                rows.emplace_back(rowOrdinal, fields);
                                return;
                            }
                            size_t rowsPerElement = 1;
                            for (size_t inner = depth + 1; inner + 1 < dimensions.size(); ++inner)
                                rowsPerElement *= dimensions[inner];
                            for (size_t i = 0; i < fields.size(); ++i)
                            {
                                if (isEmptyBraceRow(fields[i]))
                                {
                                    for (size_t row = 0; row < rowsPerElement; ++row)
                                        rows.emplace_back(rowOrdinal + i * rowsPerElement + row,
                                            std::vector<CFlatParser::FieldInitContext*>{});
                                    continue;
                                }
                                if (fields[i]->initializerList() == nullptr)
                                {
                                    validRows = false;
                                    LogErrorContext(fields[i],
                                        "multi-dimensional fixed-array initializers require nested braces matching each dimension");
                                    return;
                                }
                                collectRows(fields[i]->initializerList(), depth + 1,
                                    rowOrdinal + i * rowsPerElement);
                                if (!validRows) return;
                            }
                            for (size_t i = fields.size(); i < expected; ++i)
                                for (size_t row = 0; row < rowsPerElement; ++row)
                                    rows.emplace_back(rowOrdinal + i * rowsPerElement + row,
                                        std::vector<CFlatParser::FieldInitContext*>{});
                        };
                    collectRows(initList, 0, 0);
                    if (!validRows) return;
                    const size_t rowWidth = dimensions.back();
                    for (const auto& [rowOrdinal, row] : rows)
                        for (size_t col = 0; col < row.size(); ++col)
                        {
                            const size_t slot = rowOrdinal * rowWidth + col;
                            if (slot >= totalElements)
                            {
                                LogErrorContext(initList,
                                    "multi-dimensional fixed-array initializers exceed the array bounds");
                                return;
                            }
                            leaves.push_back(row[col]);
                            leafIndices.push_back(slot);
                        }
                }

                LLVMBackend::TypeAndValue globalElemTV = tv;
                int globalElemTVStars = FixedArrayElementStars(tv);
                globalElemTV.Pointer = globalElemTVStars >= 1;
                globalElemTV.ElemPointer = globalElemTVStars >= 2;
                globalElemTV.ConstArraySize = 0;
                if (globalElemTV.Rare.engaged()) globalElemTV.Rare.mut().ConstInnerDimensions.clear();
                globalElemTV.IsArrayView = false;
                llvm::Constant* leafDefault = llvm::Constant::getNullValue(leafTy);
                if (leafTy->isStructTy() && leaves.size() < totalElements
                    && !compiler->IsCxxRecord(tv.TypeName))
                {
                    LLVMBackend::DeclTypeAndValue defaultType;
                    static_cast<LLVMBackend::TypeAndValue&>(defaultType) = globalElemTV;
                    leafDefault = TryFoldGlobalDefaultConstruction(defaultType);
                    if (leafDefault == nullptr || leafDefault->getType() != leafTy)
                    {
                        // T524 refuses a written constructor for a global with no listed element; a partial list runs.
                        if (globalArrayFallbackAllowed_
                            && (!leaves.empty() || !compiler->gts.userDefaultCtorTypes.contains(tv.TypeName)))
                        {
                            globalArrayFallbackRequested_ = true;
                            return;
                        }
                        LogErrorContext(errCtx, std::format(
                            "native global '{}' of type '{}' has a default construction that could not be reduced to a compile-time constant; "
                            "it must be constructed in main or made foldable",
                            name, tv.TypeName));
                        return;
                    }
                }

                LLVMBackend::BuilderStateGuard savedState(compiler);
                auto* voidTy = llvm::FunctionType::get(compiler->builder->getVoidTy(), false);
                auto* tmpFn = llvm::Function::Create(
                    voidTy, llvm::Function::PrivateLinkage, "__global_arr_init_tmp", compiler->module.get());
                auto* tmpBB = llvm::BasicBlock::Create(*compiler->context, "entry", tmpFn);
                compiler->builder->SetInsertPoint(tmpBB);
                LLVMBackend::ConstantFoldScope elementFoldScope(compiler, tmpFn);

                std::vector<llvm::Constant*> leafConstants(totalElements, leafDefault);
                CFlatParser::FieldInitContext* codeValueElem = nullptr;
                size_t codeValueIndex = 0;
                CFlatParser::FieldInitContext* braceElem = nullptr;
                CFlatParser::FieldInitContext* globalError = nullptr;
                std::string globalErrorMessage;
                bool ok = true;

                if (charStringRows)
                {
                    const size_t rowWidth = dimensions.back();
                    for (size_t row = 0; row < elements.size(); ++row)
                    {
                        auto* fi = elements[row];
                        if (isEmptyBraceRow(fi)) continue;
                        auto nv = ParseAssignmentExpressionNamed(fi->assignmentExpression(0));
                        auto* literal = llvm::dyn_cast_or_null<llvm::Constant>(LoadNamedVariable(nv));
                        auto* global = literal == nullptr ? nullptr
                            : llvm::dyn_cast<llvm::GlobalVariable>(literal->stripPointerCasts());
                        auto* bytes = global == nullptr ? nullptr
                            : llvm::dyn_cast<llvm::ConstantDataSequential>(global->getInitializer());
                        if (bytes == nullptr || !compiler->IsStringLiteralConstant(literal))
                        {
                            globalError = fi;
                            globalErrorMessage = "multi-dimensional char arrays require string literal rows";
                            ok = false;
                            break;
                        }
                        std::string text = bytes->getAsString().str();
                        if (!text.empty() && text.size() - 1 > rowWidth)
                        {
                            globalError = fi;
                            globalErrorMessage = std::format(
                                "string row has {} characters but '{}' has width {}",
                                text.size() - 1, SpellType(*compiler, tv), rowWidth);
                            ok = false;
                            break;
                        }
                        for (size_t col = 0; col < rowWidth; ++col)
                        {
                            const uint8_t ch = col < text.size() ? (uint8_t)text[col] : 0;
                            leafConstants[row * rowWidth + col] = llvm::ConstantInt::get(leafTy, ch);
                        }
                    }
                }
                else
                {
                    for (size_t i = 0; i < leaves.size(); ++i)
                    {
                        auto* fi = leaves[i];
                        if (FieldInitIsBraceElement(fi) && cxxEmptyBraceElems) continue;
                        if (FieldInitIsBraceElement(fi))
                        {
                            braceElem = fi;
                            ok = false;
                            break;
                        }
                        if (fi->assignmentExpression().size() != 1)
                        {
                            globalError = fi;
                            globalErrorMessage =
                                "multi-dimensional fixed-array initializers require nested braces matching each dimension";
                            ok = false;
                            break;
                        }
                        auto nv = ParseAssignmentExpressionNamed(fi->assignmentExpression(0));
                        llvm::Value* val = LoadNamedVariable(nv);
                        if (const auto* gclo = globalElemTV.IsFunctionPointer
                                ? &globalElemTV : compiler->GetEncodedClosureType(globalElemTV.TypeName);
                            gclo && gclo->IsThinFnPtr() && !globalElemTV.Pointer)
                            val = compiler->BareFunctionToThinValue(val, gclo);
                        compiler->RejectImplicitPointeePointerStore(nv, globalElemTV);
                        RejectConstDiscardingConversion(fi, nv, val, globalElemTV);
                        val = compiler->AdjustCxxPointerForStore(globalElemTV, nv.TypeAndValue, val,
                            std::format("element {} of '{}'", leafIndices[i], name));
                        if (compiler->CodeValueIntoDataDestination(nv, globalElemTV))
                        {
                            codeValueElem = fi;
                            codeValueIndex = leafIndices[i];
                            ok = false;
                            break;
                        }
                        if (val != nullptr && leafTy == llvm::StructType::getTypeByName(*compiler->context, "string")
                            && val->getType() == cflat_llvm::PointerTo(compiler->builder->getInt8Ty()))
                        {
                            auto* lit = llvm::dyn_cast<llvm::Constant>(val);
                            if (lit != nullptr && compiler->IsStringLiteralConstant(lit))
                                val = compiler->WrapStringLiteralAsString(val);
                        }
                        auto* c = llvm::dyn_cast_or_null<llvm::Constant>(val);
                        if (c)
                        {
                            LLVMBackend::NativeBraceScope braceScope(*compiler);
                            compiler->RefuseImplicitFloatToInt(c, leafTy,
                                globalElemTV.IsUnsignedInteger() != -1);
                            compiler->RefuseNarrowingBraceConstant(c,
                                nv.TypeAndValue.IsUnsignedInteger() != -1, leafTy,
                                globalElemTV.IsUnsignedInteger() != -1);
                            c = CoerceConstantToArrayElement(compiler, c, leafTy, nv.TypeAndValue);
                        }
                        if (c == nullptr && globalArrayFallbackAllowed_)
                        {
                            globalArrayFallbackRequested_ = true;
                            ok = false;
                            break;
                        }
                        if (c == nullptr)
                        {
                            globalError = fi;
                            globalErrorMessage = leafTy->isStructTy()
                                ? std::format("a global array of '{}' can only be initialized from compile-time constants; "
                                    "this element needs a runtime constructor - assign it at startup, or use "
                                    "'const char*[]' for a static table of literals", SpellType(*compiler, tv))
                                : "global array initializer elements must be compile-time constants";
                            ok = false;
                            break;
                        }
                        leafConstants[leafIndices[i]] = c;
                    }
                }

                tmpFn->eraseFromParent();
                savedState.restore();
                if (globalArrayFallbackRequested_) return;
                // A named element of a plain struct lowers with the whole array, as in one dimension.
                if (braceElem != nullptr && globalArrayFallbackAllowed_ && leafTy->isStructTy())
                {
                    globalArrayFallbackRequested_ = true;
                    return;
                }
                if (globalError != nullptr) LogErrorContext(globalError, globalErrorMessage);
                if (braceElem != nullptr)
                    LogErrorContext(braceElem, std::format(
                        "field initializers ('{{field = value}}') are not supported for elements of the "
                        "global array '{}' of type '{}' at global scope; assign the elements at startup, "
                        "or declare the array as a local",
                        name, SpellType(*compiler, tv)));
                if (codeValueElem != nullptr)
                    LogErrorContext(codeValueElem, compiler->DescribeCodeValueIntoData(
                        CodeValueDestSpelling(globalElemTV), "brace-initialize",
                        CodeValueCastAdvice(globalElemTV),
                        std::format("element {} of '{}' of", codeValueIndex, name)));
                if (!ok) return;

                std::vector<llvm::Constant*> level = std::move(leafConstants);
                for (size_t depth = dimensions.size(); depth-- > 0;)
                {
                    const size_t width = dimensions[depth];
                    std::vector<llvm::Constant*> next;
                    next.reserve(level.size() / width);
                    for (size_t offset = 0; offset < level.size(); offset += width)
                    {
                        std::vector<llvm::Constant*> children(
                            level.begin() + (std::ptrdiff_t)offset,
                            level.begin() + (std::ptrdiff_t)(offset + width));
                        next.push_back(llvm::ConstantArray::get(arrayTypes[depth], children));
                    }
                    level = std::move(next);
                }
                arrConst = level.front();
            }
            else
            {
            auto elements = initList->fieldInit();
            if (elements.size() > n)
            {
                LogErrorContext(initList, std::format(
                    "too many initializers for '{}[{}]': got {} elements",
                    SpellType(*compiler, tv), n, elements.size()));
                return;
            }

            // Evaluate element expressions inside a throwaway function so stray IR does
            // not corrupt the current insert block; each must fold to a constant.
            LLVMBackend::BuilderStateGuard savedState(compiler);
            auto* voidTy = llvm::FunctionType::get(compiler->builder->getVoidTy(), false);
            auto* tmpFn = llvm::Function::Create(
                voidTy, llvm::Function::PrivateLinkage, "__global_arr_init_tmp", compiler->module.get());
            auto* tmpBB = llvm::BasicBlock::Create(*compiler->context, "entry", tmpFn);
            compiler->builder->SetInsertPoint(tmpBB);
            LLVMBackend::ConstantFoldScope elementFoldScope(compiler, tmpFn);

            std::vector<llvm::Constant*> elems;
            elems.reserve(n);
            bool ok = true;
            // The ELEMENT's type is what a stored value has to agree with, not the array's.
            LLVMBackend::TypeAndValue globalElemTV = tv;
            int globalElemTVStars = FixedArrayElementStars(tv);
            globalElemTV.Pointer = globalElemTVStars >= 1;
            globalElemTV.ElemPointer = globalElemTVStars >= 2;
            globalElemTV.ConstArraySize = 0;
            globalElemTV.IsArrayView = false;
            auto foldGlobalInteger = [&](llvm::Value* value) -> llvm::Constant* {
                if (auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value))
                    return constant;
                if (hiddenBacking && value != nullptr && value->getType()->isIntegerTy())
                {
                    uint64_t folded = 0;
                    if (TryFoldConstInt(value, folded, &constFoldableGlobals_,
                                        &compiler->ImportedEnumeratorGlobals()))
                        return llvm::ConstantInt::get(value->getType(), folded,
                            /*IsSigned=*/false, /*ImplicitTrunc=*/true);
                }
                return nullptr;
            };
            // Code-value store reject, RECORDED not raised: LogErrorContext throws, and the
            // builder is redirected into a throwaway function here, so unwinding from inside the
            // loop would leave the insert point in `tmpFn` and skip the restore below.
            CFlatParser::FieldInitContext* codeValueElem = nullptr;
            size_t codeValueIndex = 0;
            // A braced element ('{field = v}') needs a runtime field-initializer, which a global
            // cannot have - the scalar spelling 'P g = {a = 1};' is rejected at global scope for
            // the same reason. RECORDED, not raised: the builder is redirected into tmpFn here.
            CFlatParser::FieldInitContext* braceElem = nullptr;
            CFlatParser::FieldInitContext* nonconstantStructElem = nullptr;
            bool namedFieldStructElem = false;
            bool needsRuntimeConstructorStructElem = false;
            auto needsGlobalRuntimeConstructor = [&](auto&& self,
                                                      const LLVMBackend::TypeAndValue& type,
                                                      int depth) -> bool {
                if (depth > 32 || type.Pointer || type.ElemPointer || type.IsAlias
                    || type.IsArrayView || type.IsFunctionPointer)
                    return false;
                const std::string typeName = compiler->ResolveTypeAlias(type.TypeName);
                if (compiler->IsCxxRecord(typeName))
                    return compiler->CxxElementNeedsDefaultConstruction(typeName);
                if (explicitNoArgConstructors_.count(typeName) != 0
                    || !compiler->CFlatStructHasOnlyNoArgCtor(typeName))
                    return true;
                const auto data = compiler->GetDataStructure(typeName);
                if (data.StructType == nullptr || data.IsUnion) return false;
                for (const auto& field : data.StructFields)
                {
                    if (field.Pointer || field.ElemPointer || field.IsAlias || field.IsArrayView
                        || field.IsFunctionPointer || field.IsSimd || field.IsBitfield
                        || field.IsPadding || field.TypeName == typeName)
                        continue;
                    if (self(self, field, depth + 1)) return true;
                }
                return false;
            };
            auto foldStructBrace = [&](auto&& self,
                                       const LLVMBackend::TypeAndValue& sourceTV,
                                       CFlatParser::InitializerListContext* fieldsList)
                                       -> llvm::Constant* {
                if (needsGlobalRuntimeConstructor(needsGlobalRuntimeConstructor, sourceTV, 0))
                {
                    needsRuntimeConstructorStructElem = true;
                    return nullptr;
                }
                if (fieldsList != nullptr)
                {
                    for (auto* fieldInit : fieldsList->fieldInit())
                    {
                        if (fieldInit->Identifier() != nullptr)
                        {
                            namedFieldStructElem = true;
                            return nullptr;
                        }
                    }
                }
                LLVMBackend::DeclTypeAndValue structTV;
                static_cast<LLVMBackend::TypeAndValue&>(structTV) = sourceTV;
                structTV.IsArrayView = false;
                structTV.ConstArraySize = 0;
                if (structTV.Rare.engaged()) structTV.Rare.mut().ConstInnerDimensions.clear();
                auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(compiler->GetType(structTV));
                auto data = compiler->GetDataStructure(structTV.TypeName);
                if (structTy == nullptr || data.StructType != structTy || data.IsUnion
                    || data.CxxOffsetLayout || !data.Interfaces.empty()
                    || compiler->IsCxxRecord(structTV.TypeName)
                    || data.StructFields.size() != structTy->getNumElements())
                    return nullptr;

                auto* base = TryFoldGlobalDefaultConstruction(structTV);
                if (base == nullptr || base->getType() != structTy) return nullptr;
                std::vector<llvm::Constant*> values;
                values.reserve(structTy->getNumElements());
                for (unsigned i = 0; i < structTy->getNumElements(); ++i)
                {
                    auto* value = base->getAggregateElement(i);
                    if (value == nullptr) return nullptr;
                    values.push_back(value);
                }
                if (fieldsList == nullptr || fieldsList->fieldInit().empty()) return base;

                size_t storageIndex = 0;
                for (auto* fieldInit : fieldsList->fieldInit())
                {
                    while (storageIndex < data.StructFields.size()
                        && data.StructFields[storageIndex].IsPadding)
                        ++storageIndex;
                    if (storageIndex >= data.StructFields.size()
                        || data.StructFields[storageIndex].IsBitfield
                        || fieldInit->Identifier() != nullptr)
                        return nullptr;

                    const auto& fieldTV = data.StructFields[storageIndex];
                    auto* fieldTy = structTy->getElementType((unsigned)storageIndex);
                    llvm::Constant* fieldValue = nullptr;
                    if (fieldInit->initializerList() != nullptr)
                    {
                        fieldValue = self(self, fieldTV, fieldInit->initializerList());
                    }
                    else if (fieldInit->assignmentExpression().size() == 1)
                    {
                        LLVMBackend::NamedVariable nv;
                        {
                            DeclExpectedTypeScope expectedScope(&declExpectedType, fieldTV, true);
                            nv = ParseAssignmentExpressionNamed(fieldInit->assignmentExpression(0));
                        }
                        BindNamedFunctionToFuncPtrSlot(compiler, nv, fieldTV, fieldInit);
                        llvm::Value* value = LoadNamedVariable(nv);
                        if (value != nullptr && fieldTV.TypeName == "string"
                            && value->getType() == cflat_llvm::PointerTo(compiler->builder->getInt8Ty()))
                            if (auto* literal = llvm::dyn_cast<llvm::Constant>(value);
                                literal != nullptr && compiler->IsStringLiteralConstant(literal))
                                value = compiler->WrapStringLiteralAsString(value);
                        if (value != nullptr && compiler->CodeValueIntoDataDestination(nv, fieldTV))
                            return nullptr;
                        if (value != nullptr)
                        {
                            compiler->RejectImplicitPointeePointerStore(nv, fieldTV);
                            RejectConstDiscardingConversion(fieldInit, nv, value, fieldTV);
                            fieldValue = foldGlobalInteger(value);
                        }
                        if (fieldValue != nullptr)
                        {
                            LLVMBackend::NativeBraceScope braceScope(*compiler);
                            compiler->RefuseImplicitFloatToInt(fieldValue, fieldTy,
                                fieldTV.IsUnsignedInteger() != -1);
                            compiler->RefuseNarrowingBraceConstant(fieldValue,
                                nv.TypeAndValue.IsUnsignedInteger() != -1, fieldTy,
                                fieldTV.IsUnsignedInteger() != -1);
                            fieldValue = CoerceConstantToArrayElement(
                                compiler, fieldValue, fieldTy, nv.TypeAndValue);
                        }
                    }
                    else
                    {
                        LLVMBackend::DeclTypeAndValue defaultField;
                        static_cast<LLVMBackend::TypeAndValue&>(defaultField) = fieldTV;
                        fieldValue = TryFoldGlobalDefaultConstruction(defaultField);
                    }
                    if (fieldValue == nullptr || fieldValue->getType() != fieldTy) return nullptr;
                    values[storageIndex++] = fieldValue;
                }
                return llvm::ConstantStruct::get(structTy, values);
            };
            for (size_t i = 0; i < elements.size(); i++)
            {
                auto* fi = elements[i];
                if (FieldInitIsBraceElement(fi) && cxxEmptyBraceElems)
                {
                    elems.push_back(llvm::Constant::getNullValue(elemTy));
                    continue;
                }
                if (hiddenBacking && FieldInitIsBraceElement(fi) && elemTy->isStructTy())
                {
                    namedFieldStructElem = false;
                    auto* value = foldStructBrace(foldStructBrace, globalElemTV, fi->initializerList());
                    if (value == nullptr)
                    {
                        if (namedFieldStructElem)
                            braceElem = fi;
                        else
                            nonconstantStructElem = fi;
                        ok = false;
                        break;
                    }
                    elems.push_back(value);
                    continue;
                }
                if (FieldInitIsBraceElement(fi))
                {
                    braceElem = fi;
                    ok = false;
                    break;
                }
                auto nv = ParseAssignmentExpressionNamed(fi->assignmentExpression(0));
                llvm::Value* val = LoadNamedVariable(nv);
                // A named function element of a thin function<> array becomes its thin constant
                // (a Function or thunk bitcast) before folding, so it can join the initializer.
                if (const auto* gclo = globalElemTV.IsFunctionPointer
                        ? &globalElemTV : compiler->GetEncodedClosureType(globalElemTV.TypeName);
                    gclo && gclo->IsThinFnPtr() && !globalElemTV.Pointer)
                    val = compiler->BareFunctionToThinValue(val, gclo);
                compiler->RejectImplicitPointeePointerStore(nv, globalElemTV);
                RejectConstDiscardingConversion(fi, nv, val, globalElemTV);
                val = compiler->AdjustCxxPointerForStore(globalElemTV, nv.TypeAndValue, val,
                                                         std::format("element {} of '{}'", i, name));
                if (codeValueElem == nullptr
                    && compiler->CodeValueIntoDataDestination(nv, globalElemTV))
                {
                    codeValueElem = fi;
                    codeValueIndex = i;
                    ok = false;
                    break;
                }
                // A `string` element written as a literal is a borrowed {ptr,len} pair: fold it
                // exactly as a scalar `string g = "x";` global does instead of rejecting it.
                if (val != nullptr && elemTy == llvm::StructType::getTypeByName(*compiler->context, "string")
                    && val->getType() == cflat_llvm::PointerTo(compiler->builder->getInt8Ty()))
                {
                    auto* lit = llvm::dyn_cast<llvm::Constant>(val);
                    if (lit != nullptr && compiler->IsStringLiteralConstant(lit))
                        val = compiler->WrapStringLiteralAsString(val);
                }
                auto* c = foldGlobalInteger(val);
                if (c)
                {
                    LLVMBackend::NativeBraceScope braceScope(*compiler);
                    compiler->RefuseImplicitFloatToInt(c, elemTy, globalElemTV.IsUnsignedInteger() != -1);
                    compiler->RefuseNarrowingBraceConstant(c, nv.TypeAndValue.IsUnsignedInteger() != -1,
                        elemTy, globalElemTV.IsUnsignedInteger() != -1);
                    c = CoerceConstantToArrayElement(compiler, c, elemTy, nv.TypeAndValue);
                }
                if (!c && globalArrayFallbackAllowed_)
                {
                    globalArrayFallbackRequested_ = true;
                    ok = false;
                    break;
                }
                if (!c)
                {
                    if (elemTy->isStructTy()
                        && needsGlobalRuntimeConstructor(needsGlobalRuntimeConstructor,
                                                         globalElemTV, 0))
                        LogErrorContext(fi, std::format(
                            "a global array of '{}' can only be initialized from compile-time constants; "
                            "this element needs a runtime constructor - assign it at startup, or use "
                            "'const char*[]' for a static table of literals", SpellType(*compiler, tv)));
                    LogErrorContext(fi, "global array initializer elements must be compile-time constants");
                    ok = false;
                    break;
                }
                elems.push_back(c);
            }
            // Zero-fill unspecified trailing slots, matching local positional-init.
            for (size_t i = elements.size(); i < n; i++)
                elems.push_back(llvm::Constant::getNullValue(elemTy));

            tmpFn->eraseFromParent();
            savedState.restore();
            if (globalArrayFallbackRequested_) return;
            // A designated or positional struct element that does not fold lowers with the whole array.
            // (Through every inner dimension: P[2][2] lowers its rows of structs as one array.)
            llvm::Type* structLeaf = elemTy;
            while (auto* inner = llvm::dyn_cast<llvm::ArrayType>(structLeaf)) structLeaf = inner->getElementType();
            if (globalArrayFallbackAllowed_ && codeValueElem == nullptr && structLeaf->isStructTy()
                && (nonconstantStructElem != nullptr || braceElem != nullptr))
            {
                globalArrayFallbackRequested_ = true;
                return;
            }

            if (braceElem != nullptr)
                LogErrorContext(braceElem, std::format(
                    "field initializers ('{{field = value}}') are not supported for elements of the "
                    "global array '{}' of type '{}' at global scope; assign the elements at startup, "
                    "or declare the array as a local",
                    name, SpellType(*compiler, tv)));
            if (nonconstantStructElem != nullptr)
            {
                LLVMBackend::DeclTypeAndValue elemType;
                static_cast<LLVMBackend::TypeAndValue&>(elemType) = globalElemTV;
                elemType.ConstArraySize = 0;
                if (elemType.Rare.engaged()) elemType.Rare.mut().ConstInnerDimensions.clear();
                const bool needsRuntimeConstruction =
                    needsRuntimeConstructorStructElem
                    || compiler->CxxElementNeedsDefaultConstruction(tv.TypeName)
                    || TryFoldGlobalDefaultConstruction(elemType) == nullptr;
                if (needsRuntimeConstruction)
                    LogErrorContext(nonconstantStructElem, std::format(
                        "a global array of '{}' can only be initialized from compile-time constants; "
                        "this element needs a runtime constructor - assign it at startup, or use "
                        "'const char*[]' for a static table of literals", SpellType(*compiler, tv)));
                LogErrorContext(nonconstantStructElem,
                    "global array initializer elements must be compile-time constants");
            }
            if (codeValueElem != nullptr)
                LogErrorContext(codeValueElem, compiler->DescribeCodeValueIntoData(
                    CodeValueDestSpelling(globalElemTV), "brace-initialize",
                    CodeValueCastAdvice(globalElemTV),
                    std::format("element {} of '{}' of", codeValueIndex, name)));
            if (!ok) return;
            arrConst = llvm::ConstantArray::get(arrTy, elems);
            }
        }
        else
        {
            LogErrorContext(errCtx, std::format(
                "global array initializer for '{}' must be positional '{{v0, v1, ...}}' or empty '{{}}'; struct field-init '{{field=v}}' at global scope is not supported",
                SpellType(*compiler, tv)));
            return;
        }

        // CXXCALL: a C++ thread_local is reached through a per-thread accessor call, which a
        // constant initializer cannot make (the array-view backing comes through here too).
        if (const std::string tls = compiler->CxxThreadLocalInConstant(arrConst); !tls.empty())
        {
            LogErrorContext(errCtx, std::format(
                "address of C++ thread_local '{}' cannot initialize global '{}'; take it inside a function",
                tls, name));
            return;
        }
        auto* globalArr = hiddenBacking
            ? new llvm::GlobalVariable(*compiler->module, arrTy, false,
                llvm::GlobalValue::InternalLinkage, arrConst,
                UniqueHiddenGlobalName(compiler, "backing"))
            : compiler->CreateGlobalVariable(tv, arrConst, threadLocal);
        if (hiddenBacking && threadLocal)
            globalArr->setThreadLocalMode(llvm::GlobalVariable::GeneralDynamicTLSModel);
        if (backingResult != nullptr) *backingResult = globalArr;
        const size_t pendingConstructionsBefore = pendingGlobalDefaultConstructions_.size()
            + pendingGlobalCxxConstructions_.size();
        if (cxxReferenceAggregateArray && globalArr != nullptr
            && !globalArr->isDeclaration())
        {
            LLVMBackend::DeclTypeAndValue declTv;
            static_cast<LLVMBackend::TypeAndValue&>(declTv) = tv;
            declTv.threadLocal = threadLocal;
            QueuePendingGlobalConstruction(pendingGlobalCxxConstructions_,
                {globalArr, declTv, direct});
            pendingGlobalCxxConstructions_.back().BraceInitializer = initList;
            pendingGlobalCxxConstructions_.back().CopyListInit = true;
        }
        // `S*[2] a = {&tls, ...}`: a thread_local address is per thread, so the array starts zero and
        // the value is stored at its turn in the ordered (module or per-thread) initializer.
        if (globalArr != nullptr && !globalArr->isDeclaration() && globalArr->hasInitializer()
            && ConstantNamesThreadLocal(globalArr->getInitializer()))
        {
            if (hiddenBacking)
                LogErrorContext(errCtx,
                    "global array-view initializer elements cannot refer to thread_local storage");
            llvm::Constant* value = globalArr->getInitializer();
            globalArr->setInitializer(llvm::Constant::getNullValue(globalArr->getValueType()));
            LLVMBackend::DeclTypeAndValue declTv;
            static_cast<LLVMBackend::TypeAndValue&>(declTv) = tv;
            declTv.threadLocal = threadLocal;
            QueuePendingGlobalConstruction(pendingGlobalCxxConstructions_, {globalArr, declTv, direct});
            pendingGlobalCxxConstructions_.back().StoreValue = value;
        }
        // Every element is value-initialized at startup (a zero constant is only the storage).
        if (cxxEmptyBraceElems && globalArr != nullptr && !hiddenBacking)
        {
            LLVMBackend::DeclTypeAndValue declTv;
            static_cast<LLVMBackend::TypeAndValue&>(declTv) = tv;
            declTv.threadLocal = threadLocal;
            QueuePendingGlobalConstruction(pendingGlobalCxxConstructions_, {globalArr, declTv, direct, false, true, true});
        }
        // A native struct with a default (field defaults or a CFlat constructor): `T[N] g = {};`
        // default-constructs each element like `T[N] g;`, so the zero constant above is replaced.
        if (!hiddenBacking && emptyInit && globalArr != nullptr && !compiler->IsCxxRecord(tv.TypeName)
            && !tv.Pointer && !tv.ElemPointer && !tv.IsAlias && !tv.IsArrayView
            && compiler->GetFunction(tv.TypeName) != nullptr)
        {
            LLVMBackend::DeclTypeAndValue declTv;
            static_cast<LLVMBackend::TypeAndValue&>(declTv) = tv;
            declTv.threadLocal = threadLocal;
            QueuePendingGlobalConstruction(pendingGlobalDefaultConstructions_, {globalArr, declTv, direct});
        }

        if (!hiddenBacking && pendingConstructionsBefore == pendingGlobalDefaultConstructions_.size()
                + pendingGlobalCxxConstructions_.size())
            MarkConstGlobalReadOnly(globalArr, tv);

        if (hiddenBacking) return;

        // Register the global for LSP/--symbol, matching the scalar global path.
        if (auto* s = compiler->GetSymbolSink())
        {
            int dl = (int)direct->getStart()->getLine();
            int dc = (int)direct->getStart()->getCharPositionInLine();
            s->RegisterVariable(name, tv.TypeName, compiler->GetSourceFilePath(), dl, dc,
                                SpellTypeForSymbolDump(*compiler, tv));
            s->Register(SymbolKind::Variable, name, compiler->GetSourceFilePath(), dl, dc,
                        std::format("{}[{}] {}", SpellTypeForSymbolDump(*compiler, tv), n, name), {}, name);
        }
    }

void MainListener::EmitGlobalArrayViewInferredInit(
        const std::string& name,
        const LLVMBackend::TypeAndValue& tv,
        CFlatParser::InitializerListContext* initList,
        CFlatParser::DirectDeclaratorContext* direct,
        antlr4::ParserRuleContext* errCtx, bool threadLocal) {
        auto* compiler = Compiler(errCtx);
        std::vector<CFlatParser::FieldInitContext*> elements;
        if (initList != nullptr) elements = initList->fieldInit();

        if (elements.size() > (size_t)INT32_MAX)
            LogErrorContext(initList != nullptr ? static_cast<antlr4::ParserRuleContext*>(initList) : errCtx,
                "array size exceeds the maximum supported element count");
        for (auto* fi : elements)
            if (fi->Identifier() != nullptr
                || (fi->assignmentExpression().size() != 1 && !FieldInitIsBraceElement(fi)))
                LogErrorContext(fi, std::format(
                    "'{}' uses a positional initializer list; named or 'key: value' elements are not allowed",
                    SpellType(*compiler, tv)));

        LLVMBackend::TypeAndValue backingTV = tv;
        backingTV.IsArrayView = false;
        backingTV.Pointer = tv.ElemPointer;
        backingTV.ElemPointer = false;
        backingTV.ConstArraySize = elements.size();
        if (backingTV.Rare.engaged()) backingTV.Rare.mut().ConstInnerDimensions.clear();
        llvm::Type* elementTy = compiler->GetType(backingTV);
        auto* backingArrayTy = elements.empty()
            ? llvm::ArrayType::get(elementTy, 0)
            : llvm::dyn_cast<llvm::ArrayType>(compiler->GetType(backingTV));
        if (backingArrayTy == nullptr)
        {
            LogErrorContext(errCtx, "invalid global array-view backing type");
            return;
        }

        llvm::GlobalVariable* backing = nullptr;
        // A view's backing array has no dynamic lowering to fall back to.
        llvm::SaveAndRestore<bool> noFallback(globalArrayFallbackAllowed_, false);
        EmitGlobalFixedArrayInit(name, backingTV, initList, !elements.empty(), direct, errCtx,
            threadLocal, true, backingArrayTy, &backing);
        if (backing == nullptr) return;

        auto* indexTy = compiler->builder->getInt32Ty();
        llvm::Constant* zero = llvm::ConstantInt::get(indexTy, 0);
        llvm::Constant* indices[] = { zero, zero };
        auto* dataPtr = llvm::ConstantExpr::getInBoundsGetElementPtr(
            backingArrayTy, backing, indices);

        auto* viewGlobal = threadLocal
            ? compiler->CreateGlobalVariable(tv, nullptr, true)
            : compiler->CreateGlobalVariable(tv, dataPtr, false);
        if (viewGlobal == nullptr) return;
        if (threadLocal)
        {
            LLVMBackend::DeclTypeAndValue declTV;
            static_cast<LLVMBackend::TypeAndValue&>(declTV) = tv;
            declTV.threadLocal = true;
            QueuePendingGlobalConstruction(pendingGlobalCxxConstructions_,
                {viewGlobal, declTV, direct});
            pendingGlobalCxxConstructions_.back().StoreValue = dataPtr;
        }

        auto* lengthTy = compiler->builder->getInt64Ty();
        auto* lengthGlobal = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
            compiler->GetGlobalVariableNV(name).RawArrayLengthStorage);
        if (lengthGlobal == nullptr)
            lengthGlobal = new llvm::GlobalVariable(*compiler->module, lengthTy, false,
                llvm::GlobalValue::InternalLinkage,
                llvm::ConstantInt::get(lengthTy, elements.size()),
                UniqueHiddenGlobalName(compiler, "length"));
        else
            lengthGlobal->setInitializer(llvm::ConstantInt::get(lengthTy, elements.size()));
        if (threadLocal)
            lengthGlobal->setThreadLocalMode(llvm::GlobalVariable::GeneralDynamicTLSModel);
        viewGlobal->setMetadata("cflat.array-view.length",
            llvm::MDNode::get(*compiler->context, llvm::ValueAsMetadata::get(lengthGlobal)));
        compiler->SetRawArrayLengthKnown(name, true);
        compiler->SetViewOfFixedArrayStorage(name, true, "brace initializer backing storage");

        if (auto* sink = compiler->GetSymbolSink())
        {
            const int line = (int)direct->getStart()->getLine();
            const int column = (int)direct->getStart()->getCharPositionInLine();
            sink->RegisterVariable(name, tv.TypeName, compiler->GetSourceFilePath(), line, column,
                                   SpellTypeForSymbolDump(*compiler, tv));
            sink->Register(SymbolKind::Variable, name, compiler->GetSourceFilePath(), line, column,
                           std::format("{} {}", SpellTypeForSymbolDump(*compiler, tv), name), {}, name);
        }
    }

void MainListener::AdmitConstFloatingGlobal(LLVMBackend* compiler,
                                            const std::string& sourceName,
                                            llvm::GlobalVariable* global)
{
    if (compiler == nullptr
        || !llvm::isa_and_nonnull<llvm::ConstantFP>(LLVMBackend::GlobalConstantValue(global)))
        return;
    const std::string llvmName = global->getName().str();
    if (!compiler->IsConstGlobalFP(sourceName) && !compiler->IsConstGlobalFP(llvmName)) return;
    constFoldableGlobals_.insert(sourceName);
    constFoldableGlobals_.insert(llvmName);
}

/*
 * KFOLD: a const float / double C++ header global reads as its constant and keeps the header object
 * for a reference (CxxFoldedConstGlobal), exactly as a folded integer global does.
 */
bool MainListener::FoldCxxConstFloatingGlobal(LLVMBackend* compiler, LLVMBackend::NamedVariable& global)
{
    auto* storage = llvm::dyn_cast_or_null<llvm::GlobalVariable>(global.Storage);
    if (compiler == nullptr || storage == nullptr || !storage->hasInitializer()
        || !llvm::isa<llvm::ConstantFP>(storage->getInitializer())
        || compiler->cxxFoldedObjectSymbols_.count(storage->getName().str()) == 0
        || !compiler->IsConstHeaderGlobal(storage))
        return false;
    global.Primary = storage->getInitializer();
    global.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxFoldedConstGlobal, storage);
    global.Storage = nullptr;
    return true;
}

// An enumerator, or a constant with a fixed initializer, is foldable wherever it is named: an
// imported enum or struct static is in neither set. Other globals need a name in one of the sets.
static bool IsFoldableConstGlobal(const llvm::GlobalVariable* gv,
                                  const std::unordered_set<std::string>* constGlobals,
                                  const std::unordered_set<std::string>* extraGlobals) {
        if (gv->hasMetadata("cflat.enum_member")) return true;
        if (gv->isConstant() && gv->hasInitializer()
            && gv->getMetadata(LLVMBackend::kDynamicInitMetadata) == nullptr)
            return true;
        if (constGlobals == nullptr) return true;
        return constGlobals->count(std::string(gv->getName())) != 0
            || (extraGlobals != nullptr && extraGlobals->count(std::string(gv->getName())) != 0);
}

bool MainListener::TryFoldConstInt(llvm::Value* v, uint64_t& out,
                                const std::unordered_set<std::string>* constGlobals,
                                const std::unordered_set<std::string>* extraGlobals) {
        // Values are carried SIGN-extended to 64 bits (getSExtValue) so the signed ICmp cases
        // below can reinterpret `out` as int64_t correctly for negative constants. For same-width
        // operands, sign-extension preserves the unsigned ordering too, so the unsigned predicates
        // stay correct; ZExt casts re-zero the upper bits from the source width (see below).
        if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(v))
        {
            out = (uint64_t)ci->getSExtValue();
            return true;
        }
        if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(v))
        {
            if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(ld->getPointerOperand()))
                if (auto* value = LLVMBackend::GlobalConstantValue(gv))
                    if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(value))
                    {
                        if (!IsFoldableConstGlobal(gv, constGlobals, extraGlobals))
                            return false;
                        out = (uint64_t)ci->getSExtValue();
                        return true;
                    }
            return false;
        }
        auto fpValue = [&](llvm::Value* value) -> std::optional<llvm::APFloat> {
            if (auto* cf = llvm::dyn_cast<llvm::ConstantFP>(value)) return cf->getValueAPF();
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand()))
                    if (auto* stored = LLVMBackend::GlobalConstantValue(global))
                        if (auto* cf = llvm::dyn_cast<llvm::ConstantFP>(stored))
                        {
                            if (!IsFoldableConstGlobal(global, constGlobals, extraGlobals))
                                return std::nullopt;
                            return cf->getValueAPF();
                        }
            return std::nullopt;
        };
        if (auto* bo = llvm::dyn_cast<llvm::BinaryOperator>(v))
        {
            uint64_t l = 0, r = 0;
            if (!bo->getType()->isIntegerTy()
                || !TryFoldConstInt(bo->getOperand(0), l, constGlobals, extraGlobals)
                || !TryFoldConstInt(bo->getOperand(1), r, constGlobals, extraGlobals))
                return false;
            // Fold at the instruction's own width and signedness (leaves are carried sign-extended
            // to 64 bits), then carry the W-bit result sign-extended again.
            const unsigned W = bo->getType()->getIntegerBitWidth();
            auto widen = [W](uint64_t x) {
                llvm::APInt wide(64, x);
                return W <= 64 ? wide.trunc(W) : wide.sext(W);
            };
            const llvm::APInt a = widen(l), b = widen(r);
            llvm::APInt res(W, 0);
            switch (bo->getOpcode())
            {
                case llvm::Instruction::Add:  res = a + b; break;
                case llvm::Instruction::Sub:  res = a - b; break;
                case llvm::Instruction::Mul:  res = a * b; break;
                // Division by zero and INT_MIN / -1 are undefined: not a constant.
                case llvm::Instruction::SDiv:
                    if (b.isZero() || (a.isMinSignedValue() && b.isAllOnes())) return false;
                    res = a.sdiv(b); break;
                case llvm::Instruction::SRem:
                    if (b.isZero() || (a.isMinSignedValue() && b.isAllOnes())) return false;
                    res = a.srem(b); break;
                case llvm::Instruction::UDiv: if (b.isZero()) return false; res = a.udiv(b); break;
                case llvm::Instruction::URem: if (b.isZero()) return false; res = a.urem(b); break;
                // An over-shift (count >= W) is poison: not a constant.
                case llvm::Instruction::Shl:
                    if (b.uge(W)) return false;
                    res = a.shl((unsigned)b.getZExtValue()); break;
                // Right over-shifts keep their historical deterministic fold: LShr -> 0, AShr ->
                // the sign fill.
                case llvm::Instruction::LShr:
                    res = b.uge(W) ? llvm::APInt(W, 0) : a.lshr((unsigned)b.getZExtValue()); break;
                case llvm::Instruction::AShr:
                    res = a.ashr(b.uge(W) ? W - 1 : (unsigned)b.getZExtValue()); break;
                case llvm::Instruction::And:  res = a & b; break;
                case llvm::Instruction::Or:   res = a | b; break;
                case llvm::Instruction::Xor:  res = a ^ b; break;
                default: return false;
            }
            if (W > 64 && !res.isSignedIntN(64)) return false;
            out = (uint64_t)res.sextOrTrunc(64).getSExtValue();
            return true;
        }
        if (auto* cast = llvm::dyn_cast<llvm::CastInst>(v))
        {
            if ((cast->getOpcode() == llvm::Instruction::FPToSI
                    || cast->getOpcode() == llvm::Instruction::FPToUI)
                && cast->getDestTy()->isIntegerTy())
            {
                auto value = fpValue(cast->getOperand(0));
                if (!value) return false;
                const bool isUnsigned = cast->getOpcode() == llvm::Instruction::FPToUI;
                const unsigned destBits = cast->getDestTy()->getIntegerBitWidth();
                llvm::APSInt converted(destBits, isUnsigned);
                bool isExact = false;
                const auto status = value->convertToInteger(
                    converted, llvm::APFloat::rmTowardZero, &isExact);
                if (status & llvm::APFloat::opInvalidOp) return false;
                if (isUnsigned)
                {
                    if (destBits > 64 && converted.getActiveBits() > 64) return false;
                    out = converted.zextOrTrunc(64).getZExtValue();
                }
                else
                {
                    if (destBits > 64 && !converted.isSignedIntN(64)) return false;
                    out = (uint64_t)converted.sextOrTrunc(64).getSExtValue();
                }
                return true;
            }
            // SExt passes the sign-extended operand through unchanged (SExt of a value
            // already sign-extended from its own width is a no-op at 64 bits).
            if (cast->getOpcode() == llvm::Instruction::SExt)
                return TryFoldConstInt(cast->getOperand(0), out, constGlobals, extraGlobals);
            // Trunc keeps the low bits of the destination width, carried sign-extended.
            if (cast->getOpcode() == llvm::Instruction::Trunc && cast->getDestTy()->isIntegerTy())
            {
                if (!TryFoldConstInt(cast->getOperand(0), out, constGlobals, extraGlobals)) return false;
                const unsigned dstBits = cast->getDestTy()->getIntegerBitWidth();
                if (dstBits < 64)
                    out = (uint64_t)llvm::APInt(64, out).trunc(dstBits).sext(64).getZExtValue();
                return true;
            }
            // ZExt must discard the sign bits the leaf fold added: re-zero above the source width.
            if (cast->getOpcode() == llvm::Instruction::ZExt)
            {
                if (!TryFoldConstInt(cast->getOperand(0), out, constGlobals, extraGlobals)) return false;
                unsigned srcBits = cast->getSrcTy()->getIntegerBitWidth();
                if (srcBits < 64) out &= ((uint64_t)1 << srcBits) - 1;
                return true;
            }
            return false;
        }
        if (auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(v))
        {
            uint64_t l = 0, r = 0;
            if (!TryFoldConstInt(cmp->getOperand(0), l, constGlobals, extraGlobals) || !TryFoldConstInt(cmp->getOperand(1), r, constGlobals, extraGlobals))
                return false;
            bool res = false;
            // Signed predicates reinterpret the raw bits as int64_t, matching the uint64
            // arithmetic convention used above for the other opcodes.
            switch (cmp->getPredicate())
            {
                case llvm::CmpInst::ICMP_EQ:  res = (l == r); break;
                case llvm::CmpInst::ICMP_NE:  res = (l != r); break;
                case llvm::CmpInst::ICMP_UGT: res = (l > r); break;
                case llvm::CmpInst::ICMP_UGE: res = (l >= r); break;
                case llvm::CmpInst::ICMP_ULT: res = (l < r); break;
                case llvm::CmpInst::ICMP_ULE: res = (l <= r); break;
                case llvm::CmpInst::ICMP_SGT: res = ((int64_t)l >  (int64_t)r); break;
                case llvm::CmpInst::ICMP_SGE: res = ((int64_t)l >= (int64_t)r); break;
                case llvm::CmpInst::ICMP_SLT: res = ((int64_t)l <  (int64_t)r); break;
                case llvm::CmpInst::ICMP_SLE: res = ((int64_t)l <= (int64_t)r); break;
                default: return false;
            }
            out = res ? 1 : 0;
            return true;
        }
        if (auto* cmp = llvm::dyn_cast<llvm::FCmpInst>(v))
        {
            // Floating globals fold only when admitted, as the integer LoadInst path requires.
            auto lhs = fpValue(cmp->getOperand(0));
            auto rhs = fpValue(cmp->getOperand(1));
            if (!lhs || !rhs) return false;
            const auto relation = lhs->compare(*rhs);
            const bool unordered = relation == llvm::APFloat::cmpUnordered;
            const bool equal = relation == llvm::APFloat::cmpEqual;
            const bool less = relation == llvm::APFloat::cmpLessThan;
            const bool greater = relation == llvm::APFloat::cmpGreaterThan;
            bool res = false;
            switch (cmp->getPredicate())
            {
                case llvm::CmpInst::FCMP_FALSE: res = false; break;
                case llvm::CmpInst::FCMP_OEQ: res = !unordered && equal; break;
                case llvm::CmpInst::FCMP_OGT: res = !unordered && greater; break;
                case llvm::CmpInst::FCMP_OGE: res = !unordered && (greater || equal); break;
                case llvm::CmpInst::FCMP_OLT: res = !unordered && less; break;
                case llvm::CmpInst::FCMP_OLE: res = !unordered && (less || equal); break;
                case llvm::CmpInst::FCMP_ONE: res = !unordered && !equal; break;
                case llvm::CmpInst::FCMP_ORD: res = !unordered; break;
                case llvm::CmpInst::FCMP_UNO: res = unordered; break;
                case llvm::CmpInst::FCMP_UEQ: res = unordered || equal; break;
                case llvm::CmpInst::FCMP_UGT: res = unordered || greater; break;
                case llvm::CmpInst::FCMP_UGE: res = unordered || greater || equal; break;
                case llvm::CmpInst::FCMP_ULT: res = unordered || less; break;
                case llvm::CmpInst::FCMP_ULE: res = unordered || less || equal; break;
                case llvm::CmpInst::FCMP_UNE: res = unordered || !equal; break;
                case llvm::CmpInst::FCMP_TRUE: res = true; break;
                default: return false;
            }
            out = res ? 1 : 0;
            return true;
        }
        if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(v))
        {
            uint64_t c = 0;
            if (!TryFoldConstInt(sel->getCondition(), c, constGlobals, extraGlobals))
                return false;
            return TryFoldConstInt(c ? sel->getTrueValue() : sel->getFalseValue(), out, constGlobals, extraGlobals);
        }
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(v))
        {
            // A ternary join (two arms, one decider): fold only when the decider's condition folds,
            // then take the arm on the edge that condition selects.
            if (phi->getNumIncomingValues() != 2) return false;
            llvm::CondBrInst* decider = nullptr;
            bool takenWhenTrue[2] = {false, false};
            for (unsigned i = 0; i < 2; ++i)
            {
                // Walk single-predecessor edges up to the conditional branch that picks this arm.
                llvm::BasicBlock* blk = phi->getIncomingBlock(i);
                llvm::CondBrInst* found = nullptr;
                if (!llvm::isa<llvm::UncondBrInst>(blk->getTerminator())) return false;
                while (blk != nullptr && found == nullptr)
                {
                    llvm::BasicBlock* pred = blk->getSinglePredecessor();
                    if (pred == nullptr) return false;
                    if (auto* cb = llvm::dyn_cast<llvm::CondBrInst>(pred->getTerminator()))
                    {
                        if (cb->getSuccessor(0) == phi->getParent() || cb->getSuccessor(1) == phi->getParent())
                            return false;
                        if (cb->getSuccessor(0) == blk) takenWhenTrue[i] = true;
                        else if (cb->getSuccessor(1) == blk) takenWhenTrue[i] = false;
                        else return false;
                        found = cb;
                    }
                    else if (llvm::isa<llvm::UncondBrInst>(pred->getTerminator())) blk = pred;
                    else return false;
                }
                if (found == nullptr || (decider != nullptr && decider != found)) return false;
                decider = found;
            }
            if (takenWhenTrue[0] == takenWhenTrue[1]) return false;
            uint64_t c = 0;
            if (!TryFoldConstInt(decider->getCondition(), c, constGlobals, extraGlobals))
                return false;
            const unsigned taken = ((c != 0) == takenWhenTrue[0]) ? 0 : 1;
            return TryFoldConstInt(phi->getIncomingValue(taken), out, constGlobals, extraGlobals);
        }
        return false;
    }

llvm::ConstantInt* MainListener::EvalGlobalArrayDim(CFlatParser::AssignmentExpressionContext* expr) {
        auto* folded = TryFoldArrayDim(expr);
        auto* i64Ty = llvm::Type::getInt64Ty(*Compiler(expr)->context);
        if (folded == nullptr)
        {
            LogErrorContext(expr, "global array size must be a compile-time constant");
            return llvm::ConstantInt::get(i64Ty, 1);
        }
        return folded;
    }

void MainListener::ValidateArrayDimValue(antlr4::ParserRuleContext* expr, llvm::Value* value) {
        auto* ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
        if (ci == nullptr) return;
        const int64_t size = ci->getSExtValue();
        if (size <= 0)
            LogErrorContext(expr, "array size must be greater than zero");
        if (size > INT32_MAX)
            LogErrorContext(expr, "array size exceeds the maximum supported element count");
    }

void MainListener::ValidateArrayTotalElements(antlr4::ParserRuleContext* expr, uint64_t outer,
                                              const std::vector<uint64_t>& inner) {
        // Each dimension is range-checked on its own; a product past INT32_MAX (the single-dimension
        // cap) overflows the byte size (LLVM "invalid number of bytes"). A zero or oversized
        // dimension was already diagnosed, so it is skipped here to avoid a second error.
        if (inner.empty() || outer == 0 || outer > (uint64_t)INT32_MAX) return;
        uint64_t total = outer;
        for (uint64_t d : inner)
        {
            if (d == 0 || d > (uint64_t)INT32_MAX) return;
            if (total > (uint64_t)INT32_MAX / d)
            {
                LogErrorContext(expr, "array size exceeds the maximum supported element count");
                return;
            }
            total *= d;
        }
    }

llvm::Value* MainListener::FoldArrayDimValue(antlr4::ParserRuleContext* expr, llvm::Value* value) {
        // A function name, pointer or float is not a size (it reached the alloca and failed module
        // verification); size 1 keeps the declaration well-formed after the error, as EvalGlobalArrayDim does.
        if (value != nullptr && !value->getType()->isIntegerTy())
        {
            LogErrorContext(expr, std::format("array dimension '{}' must have an integer type",
                                              expr->getText()));
            return llvm::ConstantInt::get(llvm::Type::getInt64Ty(*Compiler(expr)->context), 1);
        }
        uint64_t folded = 0;
        // Only admitted (immutable) globals fold; a mutable global keeps the run-time size.
        if (!TryFoldConstInt(value, folded, &constFoldableGlobals_,
                             &Compiler(expr)->ImportedEnumeratorGlobals()))
        {
            ValidateArrayDimValue(expr, value);
            return value;
        }
        auto* i64Ty = llvm::Type::getInt64Ty(*Compiler(expr)->context);
        auto* constant = llvm::ConstantInt::get(i64Ty, folded);
        ValidateArrayDimValue(expr, constant);
        return constant;
    }

llvm::ConstantInt* MainListener::TryFoldArrayDim(CFlatParser::AssignmentExpressionContext* expr,
                                                 bool allowEmission) {
        auto* compiler = Compiler(expr);
        // Macros and imported enumerators fold here (and only here), see IsFoldingArrayDim.
        compiler->SetFoldingArrayDim(true);
        bool unsigned64 = false;
        auto constFold = FoldCompileTimeIntWide(compiler, expr, &unsigned64);
        compiler->SetFoldingArrayDim(false);
        if (constFold)
        {
            // An unsigned 64-bit size at or above 2^63 is a positive, too-large size (C: "array is too large").
            const bool hugeUnsigned = unsigned64 && *constFold < 0;
            if (!hugeUnsigned && *constFold <= 0)
                LogErrorContext(expr, "array size must be greater than zero");
            if (hugeUnsigned || *constFold > INT32_MAX)
                LogErrorContext(expr, "array size exceeds the maximum supported element count");
            auto* i64Ty = llvm::Type::getInt64Ty(*compiler->context);
            return llvm::ConstantInt::get(i64Ty, (uint64_t)*constFold);
        }
        if (!allowEmission) return nullptr;
        LLVMBackend::BuilderStateGuard savedState(compiler);
        auto* voidTy = llvm::FunctionType::get(compiler->builder->getVoidTy(), false);
        auto* tmpFn = llvm::Function::Create(
            voidTy, llvm::Function::PrivateLinkage, "__global_arr_dim_tmp", compiler->module.get());
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        auto* tmpBB = llvm::BasicBlock::Create(*compiler->context, "entry", tmpFn);
        compiler->builder->SetInsertPoint(tmpBB);
        // `&&` and `?:` create blocks in currentFunction; at file scope it is null, which left the
        // blocks detached (a segfault in the next load). Attach them to the throwaway function.
        auto* savedFn = compiler->currentFunction;
        compiler->currentFunction = tmpFn;

        llvm::Value* sizeVal = ParseAssignmentExpression(expr);
        uint64_t folded = 0;
        bool ok = sizeVal && TryFoldConstInt(sizeVal, folded, &constFoldableGlobals_,
                                             &compiler->ImportedEnumeratorGlobals());

        compiler->currentFunction = savedFn;
        tmpFn->eraseFromParent();
        savedState.restore();

        if (!ok) return nullptr;
        const int64_t signedFolded = (int64_t)folded;
        if (signedFolded <= 0)
            LogErrorContext(expr, "array size must be greater than zero");
        if (signedFolded > INT32_MAX)
            LogErrorContext(expr, "array size exceeds the maximum supported element count");
        auto* i64Ty = llvm::Type::getInt64Ty(*compiler->context);
        return llvm::ConstantInt::get(i64Ty, folded);
    }

void MainListener::EmitArrayViewInferredInit(
        const std::string& name,
        const LLVMBackend::TypeAndValue& tv,
        CFlatParser::InitializerListContext* initList,
        size_t line,
        std::vector<std::pair<std::string, llvm::AllocaInst*>>& allocList) {
        auto* compiler = Compiler(initList);
        if (RejectNestedNamedBraceInitializer(initList,
                "nested named brace initializer is not supported for inferred array-view elements")) return;
        std::vector<CFlatParser::FieldInitContext*> elements;
        if (initList != nullptr)
            elements = initList->fieldInit();
        if (elements.empty())
        {
            compiler->LogError(std::format(
                "cannot infer the length of '{}' from an empty initializer list; use an explicit size '{}[N]'",
                SpellType(*compiler, tv), SpellType(*compiler, tv)));
            return;
        }

        // Every element must be positional (no `field =` or `key: value`).
        for (auto* fi : elements)
        {
            if (fi->Identifier() != nullptr
                || (fi->assignmentExpression().size() != 1 && !FieldInitIsBraceElement(fi)))
            {
                LogErrorContext(fi, std::format(
                    "'{}' uses a positional initializer list; named or 'key: value' elements are not allowed",
                    SpellType(*compiler, tv)));
                return;
            }
        }

        // The element type is T (or T* when the declaration was T*[]): strip the
        // array-view-ness off a copy of the declared type.
        LLVMBackend::TypeAndValue elemTV = tv;
        elemTV.IsArrayView = false;
        elemTV.Pointer = tv.ElemPointer;
        elemTV.ElemPointer = false;
        elemTV.ConstArraySize = 0;
        llvm::Type* elemTy = compiler->GetType(elemTV);

        uint64_t n = elements.size();
        auto* arrTy = llvm::ArrayType::get(elemTy, n);
        auto* backing = compiler->AllocaAtEntry(arrTy, nullptr, "arrview_backing");

        llvm::Value* zero = compiler->builder->getInt32(0);
        for (size_t i = 0; i < elements.size(); i++)
        {
            auto* fi = elements[i];
            // Each element is one full expression: its `++` lands before the next element reads.
            FullExpressionPostfixScope elementPostfix(this, ExpressionHasPostfixIncDec(fi));
            llvm::Value* idx = compiler->builder->getInt32((uint32_t)i);
            auto* elemPtr = compiler->builder->CreateInBoundsGEP(
                arrTy, backing, { zero, idx }, "arrview_elem");
            if (FieldInitIsBraceElement(fi))
            {
                auto* elemStructTy = llvm::dyn_cast<llvm::StructType>(elemTy);
                if (elemStructTy == nullptr)
                {
                    LogErrorContext(fi, std::format(
                        "nested brace initializer elements of '{}' require a struct element type",
                        SpellType(*compiler, tv)));
                    continue;
                }
                EmitBraceElementIntoFixedSlot(elemPtr, elemStructTy, elemTV.TypeName, fi);
                continue;
            }
            LLVMBackend::NamedVariable nv;
            {
                DeclExpectedTypeScope elementExpectedScope(&declExpectedType, elemTV, true);
                nv = ParseAssignmentExpressionNamed(fi->assignmentExpression(0));
            }
            BindNamedFunctionToFuncPtrSlot(compiler, nv, elemTV, fi);
            if (std::string why = compiler->FuncPtrValueOwnershipReason(nv, elemTV); !why.empty())
                LogErrorContext(fi, std::format(
                    "incompatible function pointer initializer: {}", why));
            llvm::Value* val = LoadNamedVariable(nv);
            if (!val) continue;
            if (RejectUnusableElementCopy(fi, nv, elemTV, i, name))
                continue;

            if (RejectImplicitPrimitiveToPointer(
                    fi, elemTV, nv, val, "brace-initialize",
                    std::format("element {} of '{}'", i, name)))
                continue;

            if (RejectImplicitPointerToNumber(
                    fi, elemTV, nv, val, "brace-initialize",
                    std::format("element {} of '{}'", i, name)))
                continue;
            if (RejectConstDiscardingConversion(fi, nv, val, elemTV))
                continue;

            // Aggregate leg of the code-value store gate: `Rec*[] v = { w, w };`.
            RejectCodeValueIntoDataSlot(fi, nv, elemTV, "brace-initialize",
                                        std::format("element {} of '{}' of", i, name));
            // A string LITERAL is a 'const char*', never a 'T*' - the ELEMENT leg of the same gate
            // the scalar store sites apply. The element's type is what a stored value must agree
            // with, so this reads elemTV, not the array's own type.
            RejectStringLiteralIntoStructPointer(fi, elemTV, val,
                                        std::format("element {} of '{}'", i, name));
            val = compiler->AdjustCxxPointerForStore(elemTV, nv.TypeAndValue, val,
                                                     std::format("element {} of '{}'", i, name));

            // Thin sibling of the widen elsewhere: array-view brace-init into a thin
            // function<> element fed a raw pointer (spelled or generic-encoded).
            {
                const LLVMBackend::TypeAndValue* clo = elemTV.IsFunctionPointer
                    ? &elemTV : compiler->GetEncodedClosureType(elemTV.TypeName);
                if (clo && clo->IsThinFnPtr() && !elemTV.Pointer && elemTV.ConstArraySize == 0
                    && val->getType()->isPointerTy() && !val->getType()->isStructTy())
                {
                    compiler->CheckThinFnPtrAssignProvenance(val, nv,
                        std::format("'{}[{}]'", name, i));
                    val = compiler->BareFunctionToThinValue(val, clo);
                }
            }

            // Array-VIEW twin of the fixed-array leg above; a separate lowering reached by
            // neither the fixed path nor EmitOneFieldInit.
            GuardOwningTempUniqueFieldEscape(
                nv, std::format("element {} of array '{}'", i, name), fi);

            if (tv.TypeName == "string"
                && val->getType() == cflat_llvm::PointerTo(compiler->builder->getInt8Ty()))
            {
                LLVMBackend::NamedVariable tmp = nv;
                CoerceElementToString(compiler, tmp, val, fi);
            }
            // Interface element: same boxing/rebox the struct-field brace path applies.
            if (!elemTV.Pointer && compiler->IsInterfaceType(elemTV.TypeName))
            {
                if (!elemTV.IsUnique) LendCoreUniqueToImplementedInterface(fi, nv, val, elemTV.TypeName);
                val = CoerceInitValueToInterface(nv, val, elemTV.TypeName, fi);
            }

            compiler->CreateAssignment(val, elemPtr,
                nv.TypeAndValue.IsUnsignedInteger() != -1, elemTy, elemTV.IsUnsignedInteger() != -1);
        }

        // Create the T* local and point it at element 0 of the backing array.
        auto* alloc = compiler->CreateLocalVariable(tv, nullptr, nullptr, line);
        allocList.push_back(std::pair(name, llvm::dyn_cast<llvm::AllocaInst>(alloc)));
        auto* elem0 = compiler->builder->CreateInBoundsGEP(arrTy, backing, { zero, zero }, "arrview_data");
        compiler->builder->CreateStore(elem0, alloc);
        auto& view = compiler->GetOrCreateStackVariable(name);
        compiler->StoreRawArrayLength(view, compiler->builder->getInt64(n));
        compiler->SetRawArrayLengthStateForStorage(view.Storage,
            LLVMBackend::RawArrayLengthState{ true, true, {} });
        compiler->SetViewOfFixedArrayStorage(name, true, "brace initializer backing storage");
    }

bool MainListener::TryEmitContainerInitializer(
        llvm::Value* alloc,
        const LLVMBackend::TypeAndValue& tv,
        CFlatParser::InitializerListContext* initList) {
        auto* compiler = Compiler(initList);
        CallPostfixScope initializerPostfix(this);
        const std::string& typeName = tv.TypeName;
        const std::string displayTypeName = SpellType(*compiler, tv);

        const bool isList  = MangledBase(typeName) == "list";
        const bool isArray = MangledBase(typeName) == "array";
        const bool isDict  = MangledBase(typeName) == "dictionary";
        if (!isList && !isArray && !isDict)
            return false;
        if (RejectNestedNamedBraceInitializer(initList,
                "nested named brace initializer is not supported in container elements")) return true;

        auto elements = initList->fieldInit();

        // self NV referencing the (already default-constructed) container storage.
        // Rebuilt per call since CreateOverloadedFunctionCall may consume/null move args.
        auto makeSelf = [&]() {
            LLVMBackend::NamedVariable selfNV;
            selfNV.Storage = alloc;
            selfNV.TypeAndValue.TypeName = typeName;
            return selfNV;
        };

        // Parse one element expression into a NamedVariable, coercing string literals to
        // `string` when the target element type is string. Returns false on a parse error.
        auto parseElement = [&](CFlatParser::AssignmentExpressionContext* ax,
                                const std::string& elemType,
                                LLVMBackend::NamedVariable& outNV) -> bool {
            // The element is an add()/set() argument: a copied tuple literal follows the call rules.
            const auto* savedElement = std::exchange(containerBraceElement_,
                compiler->IsCopyableType(elemType) ? ax : nullptr);
            outNV = ParseAssignmentExpressionNamed(ax);
            containerBraceElement_ = savedElement;
            llvm::Value* val = LoadNamedVariable(outNV);
            if (!val)
                return false;
            if (elemType == "string")
                CoerceElementToString(compiler, outNV, val, ax);
            // Overload resolution falls back to BaseType when TypeName is empty (e.g. a bare
            // literal expression); make sure one of them is populated or it dereferences null.
            else if (outNV.TypeAndValue.TypeName.empty() && outNV.BaseType == nullptr)
                outNV.BaseType = val->getType();
            // Elements are forwarded positionally into add()/set(). A bare-identifier element
            // (e.g. `list<int> a = { x }`) parses with VariableName set to the identifier, which
            // MatchFunction would treat as a NAMED argument ("named argument 'x' does not match
            // any parameter"). Clear it so every element is passed positionally. (Same idiom as
            // the forwarding-wrapper path above.)
            outNV.TypeAndValue.VariableName = "";
            return true;
        };

        if (isDict)
        {
            // dictionary<K,V>: every element must be `key: value`.
            // Extract K and V from the mangled name `dictionary$K$V` when it splits cleanly
            // into exactly two parts (covers primitives and string); otherwise skip coercion.
            std::string keyType, valType;
            {
                TypeSpelling dictionary;
                if (DemangleType(*compiler, typeName, dictionary)
                    && dictionary.base == "dictionary" && dictionary.args.size() == 2)
                {
                    keyType = MangleType(*compiler, dictionary.args[0]);
                    valType = MangleType(*compiler, dictionary.args[1]);
                }
            }
            for (auto* fi : elements)
            {
                if (fi->Identifier() != nullptr || fi->assignmentExpression().size() != 2)
                {
                    LogErrorContext(fi, std::format(
                        "dictionary initializer requires 'key: value' pairs for type '{}'",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName })));
                    continue;
                }
                LLVMBackend::NamedVariable keyNV, valNV;
                if (!parseElement(fi->assignmentExpression(0), keyType, keyNV)) continue;
                if (!parseElement(fi->assignmentExpression(1), valType, valNV)) continue;
                initializerPostfix.Flush();
                compiler->CreateOverloadedFunctionCall("set", { makeSelf(), keyNV, valNV });
            }
            return true;
        }

        // list<T> / array<T>: every element must be positional.
        TypeSpelling containerSpelling;
        if (!DemangleType(*compiler, typeName, containerSpelling)
            || containerSpelling.args.size() != 1)
            return true;
        const std::string elemType = MangleType(*compiler, containerSpelling.args[0]);

        for (auto* fi : elements)
        {
            if (fi->Identifier() != nullptr || fi->assignmentExpression().size() != 1)
            {
                LogErrorContext(fi, std::format(
                    "'{}' uses a positional initializer list; named or 'key: value' elements are not allowed",
                    displayTypeName));
                return true;
            }
        }

        if (isArray)
        {
            // array<T> needs an explicit allocation before set(): x.init(N).
            LLVMBackend::NamedVariable countNV;
            countNV.Primary = compiler->builder->getInt32((uint32_t)elements.size());
            countNV.TypeAndValue.TypeName = "int";
            compiler->CreateOverloadedFunctionCall("init", { makeSelf(), countNV });

            for (size_t i = 0; i < elements.size(); i++)
            {
                LLVMBackend::NamedVariable elemNV;
                if (!parseElement(elements[i]->assignmentExpression(0), elemType, elemNV)) continue;
                LLVMBackend::NamedVariable idxNV;
                idxNV.Primary = compiler->builder->getInt32((uint32_t)i);
                idxNV.TypeAndValue.TypeName = "int";
                initializerPostfix.Flush();
                compiler->CreateOverloadedFunctionCall("set", { makeSelf(), idxNV, elemNV });
            }
            return true;
        }

        // list<T>: append each element in order.
        for (auto* fi : elements)
        {
            LLVMBackend::NamedVariable elemNV;
            if (!parseElement(fi->assignmentExpression(0), elemType, elemNV)) continue;
            initializerPostfix.Flush();
            compiler->CreateOverloadedFunctionCall("add", { makeSelf(), elemNV });
        }
        return true;
    }

void MainListener::ArmArrayNewDesugar(antlr4::tree::ParseTree* rhs, const LLVMBackend::TypeAndValue& target) {
        arrayNewDesugarCtx = nullptr;
        if (rhs == nullptr || target.Pointer || target.IsArrayView) return;
        auto* ne = AsDirectNew(rhs);
        if (ne == nullptr || ne->assignmentExpression() == nullptr) return;
        auto* compiler = Compiler();
        // `auto p = new T[n];` deduces the owning `array<T>`, not a raw `T*`: a raw pointer with
        // a hidden count is the escape hatch and has to be spelled `T* p = new T[n];`.
        if (target.TypeName == "auto")
        {
            std::string elem = NewExpressionElementTypeName(ne);
            std::string mangled = MangledGenericName("array", { elem });
            QueueGenericInstantiation("array", { elem }, mangled);
            arrayNewDesugarCtx = ne;
            arrayNewDesugarTarget = {};
            arrayNewDesugarTarget.TypeName = mangled;
            return;
        }
        if (!compiler->IsCoreArrayType(target.TypeName)) return;
        arrayNewDesugarCtx = ne;
        arrayNewDesugarTarget = target;
        arrayNewDesugarTarget.VariableName.clear();
    }

