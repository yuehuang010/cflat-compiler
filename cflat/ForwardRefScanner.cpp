#include "MainListener.h"
#include <llvm/Support/SaveAndRestore.h>

static void RequireRecursiveWalkHeadroom(LLVMBackend* compiler,
                                         antlr4::ParserRuleContext* context)
{
    if (StackBytesRemaining() < kMinStackHeadroomBytes)
        MainListener::LogErrorContext(compiler, context,
            "expression or statement is nested too deeply; split it into named temporaries",
            compiler->GetSourceFilePath());
}

LLVMBackend* ForwardRefScanner::Compiler(antlr4::ParserRuleContext* ctx) {
        compilerLLVM->SetSourceLocation(ctx->getStart()->getLine(), ctx->getStart()->getCharPositionInLine());
        return compilerLLVM;
    }

std::string ForwardRefScanner::ResolveTupleTypeSpecifier(
    CFlatParser::TupleTypeSpecifierContext* tupleSpec)
{
        if (tupleSpec == nullptr) return {};
        auto* compiler = Compiler(tupleSpec);
        auto elementContext = TupleTypeElementContext(tupleSpec);
        std::vector<std::string> typeArgs;
        if (auto* packEntry = tupleSpec->tupleTypePackEntry())
        {
            PrimitiveTypeError packError;
            std::string packName = CanonicalTypeSpecifierText(
                packEntry->typeSpecifier(), packEntry->multiWordTypeSuffix(), false, &packError);
            if (HasPrimitiveTypeError(packError))
                compiler->LogError(LocalizePrimitiveTypeError(compiler, packError));
            if (auto it = scanTypeSubstitutions_.find(packName); it != scanTypeSubstitutions_.end())
                packName = it->second;
            typeArgs.push_back(compiler->ResolveTypeArgBaseName(packName));
        }
        else
        {
            for (auto* entry : tupleSpec->tupleTypeEntry())
            {
                PrimitiveTypeError argError;
                typeArgs.push_back(ResolveTupleTypeElementArgName(elementContext, entry, &argError));
                if (HasPrimitiveTypeError(argError))
                    compiler->LogError(LocalizePrimitiveTypeError(compiler, argError));
            }
        }
        std::string tupleName = MangleGenericInstance(*compiler, "tuple", typeArgs);
        auto* parentType = RuleAs<CFlatParser::TypeSpecifierContext>(tupleSpec->parent);
        for (auto* parent = tupleSpec->parent; parent != nullptr; parent = parent->parent)
            if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(parent))
            {
                const auto& localEnumNames = FunctionLocalEnumNames(function);
                if (parentType != nullptr
                    && TypeSpecifierNamesFunctionLocalEnum(parentType, localEnumNames))
                    return tupleName;
                break;
            }
        // An element naming no known type (a nested tuple's included): the main pass reports it at
        // its own token. A shell made here would stay incomplete when an expect_error catches that.
        bool namesUnknownElement = false;
        if (tupleSpec->tupleTypePackEntry() == nullptr)
            for (size_t i = 0; i < typeArgs.size() && i < tupleSpec->tupleTypeEntry().size(); ++i)
            {
                auto* entry = tupleSpec->tupleTypeEntry()[i];
                auto* typeSpec = entry->typeSpecifier();
                if (typeSpec == nullptr) continue;
                const bool plainName = typeSpec->genericIdentifier() != nullptr
                    && typeSpec->genericIdentifier()->genericTypeParameters() == nullptr;
                if ((plainName || typeSpec->tupleTypeSpecifier() != nullptr)
                    && !TupleElementEntryNamesType(compiler, entry, typeArgs[i]))
                    namesUnknownElement = true;
            }
        // A signature keeps its shell: GetType on the bare tuple name fails before the main pass
        // reaches the element. Only a body local skips it.
        bool inSignature = false;
        for (antlr4::tree::ParseTree* p = tupleSpec->parent; p != nullptr; p = p->parent)
        {
            if (RuleAs<CFlatParser::ParameterDeclarationContext>(p) != nullptr
                || RuleAs<CFlatParser::FunctionDefinitionContext>(p) != nullptr)
            {
                inSignature = true;
                break;
            }
            if (RuleAs<CFlatParser::CompoundStatementContext>(p) != nullptr) break;
        }
        if (namesUnknownElement && !inSignature)
            return tupleName;
        compiler->CreateStructType(tupleName, {});
        // The tuple's own declaration is provisional while the shell is opaque, and it would be left
        // pending when an element error is caught: an unknown-element shell declares nothing.
        LLVMBackend::TypeAndValue rt{ .TypeName = tupleName };
        if (!namesUnknownElement)
            compiler->CreateFunctionDeclaration(tupleName, rt, {});
        compiler->gts.tupleTypeArgs[tupleName] = typeArgs;
        return tupleName;
    }

TupleTypeElementResolveContext ForwardRefScanner::TupleTypeElementContext(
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
            .Substitutions = &scanTypeSubstitutions_,
            .Namespace = namespaceName,
            .LocalTypes = std::move(localTypes),
            .ResolveType = [this, namespaceName](auto* typeSpec, auto* suffix) {
                return ResolveTupleTypeElementSpecifier(
                    typeSpec, suffix, &scanTypeSubstitutions_, namespaceName);
            }
        };
}

std::string ForwardRefScanner::ResolveTupleTypeElementSpecifier(
    CFlatParser::TypeSpecifierContext* typeSpec,
    CFlatParser::MultiWordTypeSuffixContext* suffix,
    const std::unordered_map<std::string, std::string>* substitutions,
    const std::string& namespaceName)
{
        if (typeSpec == nullptr) return {};
        auto* compiler = Compiler(typeSpec);
        LLVMBackend::NamespaceScope scope(compiler, namespaceName);
        if (typeSpec->tupleTypeSpecifier() != nullptr)
            return ResolveTupleTypeSpecifier(typeSpec->tupleTypeSpecifier());
        if (typeSpec->functionPointerSpecifier() != nullptr)
            return EncodeClosureScanner(typeSpec->functionPointerSpecifier());
        if (typeSpec->typeName() != nullptr)
        {
            ConstTypeSyntax shape;
            if (ResolveConstTypeSpecifierSyntax(compiler, typeSpec, shape, substitutions,
                    [this](auto* entry) { return ResolveForwardTypeArg(entry); },
                    [this](auto* member) { return ResolveMemberTypeSpecifier(member); },
                    [this](auto* tuple) { return ResolveTupleTypeSpecifier(tuple); }))
                return compiler->ResolveTypeAlias(shape.TypeName)
                    + std::string(shape.PointerDepth, '*');
        }
        std::string base;
        if (auto* generic = GenericSpecOf(typeSpec, base))
        {
            std::vector<std::string> args;
            for (auto* entry : generic->typeParameterList()->typeParameterEntry())
                args.push_back(ResolveForwardTypeArg(entry));
            const std::string spelledBase = base;
            base = ResolveGenericTemplateSpellingAtUse(
                compiler, spelledBase, args, typeSpec, spelledBase, false);
            compiler->CompleteCxxTemplateTypeArgs(base, args);
            return MangleGenericInstance(*compiler, base, args);
        }
        if (auto* member = typeSpec->memberTypeSpecifier())
            return ResolveMemberTypeSpecifier(member);

        PrimitiveTypeError error;
        base = CanonicalTypeSpecifierText(typeSpec, suffix, false, &error);
        if (HasPrimitiveTypeError(error))
            compiler->LogError(LocalizePrimitiveTypeError(compiler, error));
        bool substituted = false;
        if (substitutions != nullptr)
            if (auto it = substitutions->find(base); it != substitutions->end())
            {
                base = it->second;
                substituted = true;
            }
        if (!substituted)
        {
            if (std::string enumName = compiler->ResolveEnumTypeName(base); !enumName.empty())
                return enumName;
            for (antlr4::tree::ParseTree* parent = typeSpec; parent != nullptr; parent = parent->parent)
                if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(parent))
                {
                    if (FunctionLocalEnumNames(function).count(base) != 0) return base;
                    break;
                }
            if (std::string scannedEnum = compiler->ResolveScannedEnumTypeName(base);
                !scannedEnum.empty())
                return scannedEnum;
            return compiler->ResolveTypeAlias(compiler->ResolveTypeArgBaseName(base));
        }
        return base;
    }

std::string ForwardRefScanner::ResolveGenericTemplateBaseAtUse(
    LLVMBackend* compiler, const std::string& spelledBase, antlr4::tree::ParseTree* useSite,
    const std::string& lookupName, NonGenericRefusal* refusal)
{
        if (compiler == nullptr || spelledBase.empty()) return spelledBase;
        auto definitionFor = [&](const std::string& key) -> antlr4::ParserRuleContext*
        {
            if (auto it = scannedGenericAggregates_.find(key); it != scannedGenericAggregates_.end())
                return it->second;
            return compiler->GetGenericTemplateDefinitionContext(key);
        };
        auto isLater = [&](const std::string& key)
        {
            auto* use = TreeAs<antlr4::ParserRuleContext>(useSite);
            auto* definition = definitionFor(key);
            return use != nullptr && use->getStart() != nullptr && definition != nullptr
                && definition->getStart() != nullptr
                && definition->getStart()->getTokenIndex() >= use->getStart()->getTokenIndex();
        };
        const auto scopes = EnclosingAggregateScopesFromContext(compiler, useSite);
        const std::string& lexicalName = lookupName.empty() ? spelledBase : lookupName;
        const bool lexicalBareName = lexicalName.find('.') == std::string::npos;
        const bool hasExactKey = compiler->IsGenericTemplateKey(spelledBase);
        if (lexicalBareName)
        {
            for (const auto& scope : scopes)
            {
                std::string nested = scope.Name + "." + lexicalName;
                if (compiler->IsGenericTemplateKey(nested))
                {
                    if (!IsAggregateMemberDeclarationTypeUse(useSite) || !isLater(nested)) return nested;
                    std::string fallback = hasExactKey ? spelledBase
                        : compiler->ResolveGenericBaseAlias(spelledBase);
                    if (!compiler->IsGenericTemplateKey(fallback)
                        || GenericTemplateKeyNestedInAnyScope(fallback, scopes)) return {};
                    return fallback;
                }
                if (HasVisibleNonGenericAggregateName(scope, lexicalName, useSite))
                {
                    if (refusal != nullptr) *refusal = NonGenericRefusal::EnclosingAggregate;
                    return {};
                }
                // Namespace entry: checked inside the loop so an outer namespace's template cannot
                // be returned first (see ResolveGenericTemplateBaseAtScope).
                if (scope.Definition == nullptr && lexicalBareName
                    && NonGenericNamespaceTypeHides(compiler, useSite, lexicalName))
                {
                    if (refusal != nullptr) *refusal = NonGenericRefusal::EnclosingNamespace;
                    return {};
                }
            }
        }
        if (lexicalBareName && NonGenericNamespaceTypeHides(compiler, useSite, lexicalName))
        {
            if (refusal != nullptr) *refusal = NonGenericRefusal::EnclosingNamespace;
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
                && GenericTemplateKeyNestedInAnyScope(spelledBase, scopes) && isLater(spelledBase)) return {};
            return spelledBase;
        }
        std::string base = compiler->ResolveGenericBaseAlias(spelledBase);
        if (compiler->IsGenericTemplateKey(base))
        {
            if (IsAggregateMemberDeclarationTypeUse(useSite)
                && GenericTemplateKeyNestedInAnyScope(base, scopes) && isLater(base)) return {};
            return base;
        }
        std::string resolved = ResolveGenericTemplateBaseAtScope(
            compiler, spelledBase, scopes, useSite, lexicalName);
        if (IsAggregateMemberDeclarationTypeUse(useSite)
            && GenericTemplateKeyNestedInAnyScope(resolved, scopes) && isLater(resolved))
        {
            if (!lexicalBareName) return {};
            std::string fallback = compiler->IsGenericTemplateKey(base)
                ? base : compiler->ResolveGenericTemplateBase(lexicalName);
            if (!compiler->IsGenericTemplateKey(fallback) || fallback == resolved
                || GenericTemplateKeyNestedInAnyScope(fallback, scopes)) return {};
            return fallback;
        }
        return resolved;
    }

std::string ForwardRefScanner::ResolveGenericTemplateSpellingAtUse(
    LLVMBackend* compiler, const std::string& spelledBase, std::vector<std::string>& args,
    antlr4::tree::ParseTree* useSite, const std::string& lookupName, bool report,
    NonGenericRefusal* refusal)
{
        if (compiler == nullptr || spelledBase.empty()) return spelledBase;
        if (report)
            if (std::string msg = compiler->UnusableUniqueSpellingError(spelledBase, args); !msg.empty())
                // The declaration's own rule context (a use site is always inside one).
                for (auto* node = useSite; node != nullptr; node = node->parent)
                    if (auto* site = TreeAs<antlr4::ParserRuleContext>(node))
                    { MainListener::LogErrorContext(compiler, site, msg); break; }
        std::string base = ResolveGenericTemplateBaseAtUse(compiler, spelledBase, useSite, lookupName, refusal);
        if (base.empty() || base == spelledBase)
        {
            base = spelledBase;
            compiler->ResolveGenericAliasSpelling(base, args, report);
            base = ResolveGenericTemplateBaseAtUse(compiler, base, useSite, lookupName, refusal);
        }
        else if (compiler->HasCxxAliasTemplate(base))
            compiler->ResolveGenericAliasSpelling(base, args, report);
        else if (base == "unique" && compiler->IsGenericBaseAlias(spelledBase))
            compiler->ResolveGenericAliasSpelling(base, args, report);
        return base;
    }

std::vector<CFlatParser::InterfaceMemberContext*> ForwardRefScanner::ResolveInterfaceMembers(CFlatParser::InterfaceDefinitionContext* ctx) {
        std::vector<CFlatParser::InterfaceMemberContext*> out;
        for (auto* m : ctx->interfaceMember())
            if (!m->ifConstInterfaceMember()) out.push_back(m);
        return out;
    }

bool ForwardRefScanner::IsLocalDeclarationSpecifiers(
    CFlatParser::DeclarationSpecifiersContext* declSpecs) const
{
        for (auto* parent = declSpecs->parent; parent != nullptr; parent = parent->parent)
        {
            if (RuleAs<CFlatParser::FunctionDefinitionContext>(parent) != nullptr)
                return declSpecs->parent != parent;
            if (RuleAs<CFlatParser::AggregateMemberContext>(parent) != nullptr)
                return false;
            if (RuleAs<CFlatParser::ParameterDeclarationContext>(parent) != nullptr)
                return false;
        }
        return false;
    }

LLVMBackend::DeclTypeAndValue ForwardRefScanner::ParseDeclarationSpecifiers(CFlatParser::DeclarationSpecifiersContext* declSpecs) {
        // A null context here means a caller tried to scan a declaration with no return-type
        // specifier as an ordinary member function. Diagnose rather than dereference it.
        if (declSpecs == nullptr)
        {
            compilerLLVM->LogError("expected a return type here");
            return {};
        }
        auto* compiler = Compiler(declSpecs);
        LLVMBackend::DeclTypeAndValue declType;
        bool hasUniqueSpecifier = false;
        uint64_t allocAlignSpecifierValue = 0;
        for (auto declSpec : declSpecs->declarationSpecifier())
        {
            auto* alignSpec = declSpec->alignmentSpecifier();
            if (alignSpec == nullptr) continue;
            auto cexprs = alignSpec->constantExpression();
            size_t idx = (alignSpec->typeName() != nullptr) ? 0 : 1;
            if (cexprs.size() <= idx) continue;
            auto folded = FoldCompileTimeInt(compiler, cexprs[idx]->conditionalExpression());
            if (folded && *folded > 0 && *folded <= 4096 && ((*folded & (*folded - 1)) == 0))
                allocAlignSpecifierValue = static_cast<uint64_t>(*folded);
        }
        // Reject `T[][]` / `T[][M]` / `T[N][]` before any branch consumes the brackets - every
        // branch below drops the empty pairs and would silently parse a narrower type.
        for (auto declSpec : declSpecs->declarationSpecifier())
            if (HasUnsizedMultiDim(declSpec))
                compiler->LogError(UnsizedMultiDimMessage(
                    declSpec->typeSpecifier() != nullptr ? declSpec->typeSpecifier()->getText() : "T"));
        std::vector<std::string> typeWords = CollectDeclarationTypeSpecifierWords(
            declSpecs->declarationSpecifier());
        std::string canonicalTypeName;
        PrimitiveTypeError canonicalTypeError;
        CanonicalizePrimitiveTypeWords(typeWords, canonicalTypeName, canonicalTypeError);
        if (canonicalTypeName == "longdouble" && !HasPrimitiveTypeError(canonicalTypeError)
            && !compiler->IsCInteropLongDoubleSupported())
            compiler->LogError(compiler->CInteropLongDoubleRefusal());
        if (HasPrimitiveTypeError(canonicalTypeError))
        {
            // Point at the written type words, not at the declaration's first column.
            auto* errorSpec = LastDeclarationTypeSpecifier(declSpecs->declarationSpecifier());
            auto* errorCompiler = errorSpec != nullptr ? Compiler(errorSpec) : Compiler(declSpecs);
            errorCompiler->LogError(LocalizePrimitiveTypeError(errorCompiler, canonicalTypeError));
            // Recover as the CFlat spelling so an invalid type cannot cascade.
        }
        else if (typeWords.size() > 1)
        {
            std::string suffixText;
            if (auto* misplaced = MisplacedMultiWordTypeSuffix(declSpecs->declarationSpecifier(), suffixText))
                Compiler(misplaced)->LogError(compiler->LocalizeMessage(
                    "'{}' must follow the complete type '{}'",
                    { suffixText, JoinTypeSpecifierWords(typeWords) }));
        }
        for (auto declSpec : declSpecs->declarationSpecifier())
        {
            auto typeSpec = declSpec->typeSpecifier();
            auto storageSpec = declSpec->storageClassSpecifier();
                if (typeSpec != nullptr)
                {
                    if (typeSpec->rootQualifiedTypeName() != nullptr
                        && !IsGlobalScopeQualifiedType(typeSpec))
                        compiler->LogError("'::' is not a CFlat name separator; spell a namespace "
                            "or C++ name with '.', e.g. 'std.vector<int>'");
                    auto* declSpecWithSuffix = LastDeclarationTypeSpecifier(
                        declSpecs->declarationSpecifier());
                    if (declSpecWithSuffix == nullptr) declSpecWithSuffix = declSpec;
                    const bool forceRootType = IsGlobalScopeQualifiedType(typeSpec);
                    const std::string writtenTypeName = forceRootType
                        ? RootQualifiedTypeSpelling(typeSpec) : typeSpec->getText();
                    const bool typeNameIsGenericDerivedAlias =
                        compiler->IsGenericDerivedTypeAlias(writtenTypeName)
                        || compiler->IsGenericDerivedTypeAlias(
                            ResolveQualifiedTypeSpecifierName(
                                compiler, typeSpec, writtenTypeName));
                    // One spelling per specifier: each getText() walks the subtree and builds a new string.
                    const std::string specSpelling = typeSpec->getText();
                    // Soft keywords are parsed as Identifiers in typeSpecifier context.
                    // in typeSpecifier context
                    if (specSpelling == "move")
                    {
                        declType.IsMove = true;
                        continue;  // not a type; look for the actual type in next specifier
                    }
                    if (specSpelling == "virtual" || specSpelling == "override")
                        continue;  // validated by the main pass at the member function site
                    if (specSpelling == "adopt")
                    {
                        declType.IsAdopt = true;
                        continue;  // not a type; look for the actual type in next specifier
                    }
                    if (specSpelling == "alias")
                    {
                        declType.IsAlias = true;
                        continue;  // not a type; look for the actual type in next specifier
                    }
                    if (specSpelling == "bond")
                    {
                        declType.IsBond = true;
                        continue;  // not a type; look for the actual type in next specifier
                    }
                    // Position validity is checked in the MainListener copy, which is the pass
                    // whose diagnostics expect_error observes.
                    if (specSpelling == "unique")
                    {
                        hasUniqueSpecifier = true;
                        continue;  // not a type; look for the actual type in next specifier
                    }
                    if (specSpelling == "manifest")
                        continue;  // collected by the main pass; not a runtime type
                    if (specSpelling == "application")
                        continue;  // collected by the main pass; not a runtime type
                    // tuple type sugar: (T1, T2) -> tuple<T1, T2>
                    if (typeSpec->tupleTypeSpecifier() != nullptr)
                    {
                        auto* tts = typeSpec->tupleTypeSpecifier();
                        // Pack-only form (T...) resolved during instantiation - skip forward-declare here
                        if (tts->tupleTypePackEntry() != nullptr)
                            break;
                        declType.TypeName = ResolveTupleTypeSpecifier(tts);
                        const int pointerDepth = PointerDepthOf(declSpecWithSuffix->pointer());
                        declType.Pointer = pointerDepth > 0;
                        declType.ElemPointer = pointerDepth >= 2;
                        declType.PointerDepth = pointerDepth;
                        if (auto* dims = ArrayDimsOf(declSpecWithSuffix))
                        {
                            auto values = dims->assignmentExpression();
                            declType.ArraySize = values.empty() ? nullptr : values[0];
                            for (size_t di = 1; di < values.size(); di++)
                                declType.ExtraArrayDims.push_back(values[di]);
                            if (values.empty())
                            {
                                const bool elementPointer = declType.Pointer;
                                declType.IsArrayView = true;
                                declType.Pointer = true;
                                declType.ElemPointer = elementPointer || declType.ElemPointer;
                            }
                        }
                        break;
                    }
                    // function pointer type: `function<...>` (thin C ptr) or `Lambda<...>` (fat closure)
                    if (typeSpec->functionPointerSpecifier() != nullptr)
                    {
                        auto* fpSpec = typeSpec->functionPointerSpecifier();
                        declType.IsFunctionPointer = true;
                        // `function` = thin C ptr ("__c_fn_ptr"); `Lambda` = fat ("__closure_fat_ptr").
                        declType.TypeName = (fpSpec->Function() != nullptr) ? "__c_fn_ptr" : "__closure_fat_ptr";
                        if (fpSpec->typeSpecifier() != nullptr)
                        {
                            // Resolve generic signature types (gap b) to match the main pass.
                            bool retPtr = fpSpec->pointer() != nullptr;
                            int retStars = PointerDepthOf(fpSpec->pointer());
                            auto* returnQualifier = fpSpec->functionReturnQualifier();
                            const std::string returnQualifierText = returnQualifier != nullptr
                                ? returnQualifier->getText() : "";
                            const bool aliasReturn = returnQualifierText == "alias";
                            const std::string returnTypeSpelling = CanonicalTypeSpecifierText(
                                fpSpec->typeSpecifier(), fpSpec->multiWordTypeSuffix(), false);
                            const bool returnTypeWasSubstituted =
                                scanTypeSubstitutions_.find(returnTypeSpelling) != scanTypeSubstitutions_.end();
                            const bool returnTypeIsGenericDerivedAlias =
                                compiler->IsGenericDerivedTypeAlias(returnTypeSpelling);
                            uint32_t retConst = 0;
                            std::string retAliasSpelling;
                            std::string retName = ResolveSigComponentConstScanner(
                                fpSpec->typeSpecifier(), retPtr, retStars, retConst,
                                fpSpec->multiWordTypeSuffix(), aliasReturn, &retAliasSpelling);
                            if (!retName.empty() || declType.Rare.engaged())
                                declType.Rare.mut().FuncPtrReturnTypeName = retName;
                            if (!retAliasSpelling.empty() || declType.Rare.engaged())
                                declType.Rare.mut().FuncPtrReturnAliasSpelling = retAliasSpelling;
                            if (!retPtr)
                                if (const auto* nested = compiler->GetEncodedClosureType(
                                        declType.Rare.get().FuncPtrReturnTypeName))
                                    declType.Rare.mut().FuncPtrReturnFunctionType =
                                        std::make_shared<LLVMBackend::TypeAndValue>(*nested);
                            if (aliasReturn && !returnTypeWasSubstituted && !returnTypeIsGenericDerivedAlias
                                && retStars == 0
                                && compiler->ResolveTypeAlias(declType.Rare.get().FuncPtrReturnTypeName) == "string")
                                compiler->LogError(
                                    "'alias' applies to pointer types only; 'string' is a primitive");
                            declType.FuncPtrReturnConstMask = retConst;
                            declType.FuncPtrReturnOwned = returnQualifierText == "move";
                            declType.FuncPtrReturnAlias = aliasReturn;
                            declType.FuncPtrReturnPointer = retPtr;
                            declType.FuncPtrReturnPointerDepth = ReconcilePointerDepth(retPtr, retStars);
                            std::string resolvedKey = SigComponentResolvedKeyScanner(declType.Rare.get().FuncPtrReturnTypeName);
                            if (!resolvedKey.empty() || declType.Rare.engaged())
                                declType.Rare.mut().FuncPtrReturnResolvedKey = std::move(resolvedKey);
                            if (fpSpec->functionPointerParamList() != nullptr)
                            {
                                for (auto* param : fpSpec->functionPointerParamList()->functionPointerParam())
                                {
                                    LLVMBackend::TypeAndValue::FuncPtrParam p;
                                    if (auto suffixError = FunctionTypeArraySuffixError(param);
                                        !suffixError.empty())
                                        Compiler(param)->LogError(suffixError);
                                    const bool pIsArrayView = param->arrayTypeSuffix() != nullptr;
                                    bool pPtr = param->pointer() != nullptr || pIsArrayView;
                                    int pStars = PointerDepthOf(param->pointer()) + (pIsArrayView ? 1 : 0);
                                    uint32_t pConst = 0;
                                    p.TypeName = ResolveSigComponentConstScanner(
                                        param->typeSpecifier(), pPtr, pStars, pConst, param->multiWordTypeSuffix(),
                                            false, &p.AliasSpelling);
                                    if (!pPtr)
                                        if (const auto* nested = compiler->GetEncodedClosureType(p.TypeName))
                                            p.FunctionTypeSignature =
                                                std::make_shared<LLVMBackend::TypeAndValue>(*nested);
                                    p.ConstMask = pConst;
                                    p.IsPointeeConst = (pConst & 1) != 0;
                                    p.Pointer = pPtr;
                                    p.IsArrayView = pIsArrayView;
                                    p.IsMove = param->Move() != nullptr;
                                    p.PointerDepth = ReconcilePointerDepth(pPtr, pStars);
                                    std::string cxxUniqueError;
                                    CanonicalizeUniqueSigComponent(compilerLLVM, p.TypeName,
                                        p.Pointer, p.PointerDepth, &cxxUniqueError);
                                    p.ResolvedTypeKey = SigComponentResolvedKeyScanner(p.TypeName);
                                    declType.Rare.mut().FuncPtrParams.push_back(p);
                                }
                            }
                        }
                        // For bare 'function', signature inferred from initializer at declaration site
                        // This branch breaks out of the specifier loop, so nothing else consumes a
                        // trailing '[N]' or '*'; capture both here (as the alias branch below does).
                        const int functionPtrDepth = PointerDepthOf(declSpecWithSuffix->pointer());
                        declType.Pointer = functionPtrDepth > 0;
                        declType.ElemPointer = functionPtrDepth >= 2;
                        declType.PointerDepth = functionPtrDepth;
                        if (auto* fpDimSpec = ArrayDimsOf(declSpecWithSuffix))
                        {
                            auto fpDims = fpDimSpec->assignmentExpression();
                            if (ArrayPtrOf(declSpecWithSuffix) != nullptr && !fpDims.empty())
                                compiler->LogError(FixedArrayPointerTypeMessage(typeSpec->getText()));
                            declType.ArraySize = fpDims.empty() ? nullptr : fpDims[0];
                            for (size_t di = 1; di < fpDims.size(); di++)
                                declType.ExtraArrayDims.push_back(fpDims[di]);
                            // '[]' array-view is a thin 'ptr' repr, so only a thin function
                            // pointer can take it; the main pass reports the fat-closure case.
                            if (fpDims.empty() && declType.IsThinFnPtr())
                            {
                                SetFunctionPointerArrayViewShape(declType);
                            }
                        }
                        break;
                    }
                    // simd<T,N> builtin vector type. Record fields best-effort; the main pass reports
                    // any malformed lane count (avoid double-logging from the pre-scan).
                    if (typeSpec->simdTypeSpecifier() != nullptr)
                    {
                        auto* sd = typeSpec->simdTypeSpecifier();
                        uint64_t lanes = 0;
                        std::string err;
                        TryParseSimdLaneCount(compiler, sd->assignmentExpression(), lanes, err);
                        PrimitiveTypeError elemError;
                        declType.TypeName = CanonicalTypeSpecifierText(
                            sd->typeSpecifier(), sd->multiWordTypeSuffix(), false, &elemError);
                        if (HasPrimitiveTypeError(elemError))
                            compiler->LogError(LocalizePrimitiveTypeError(compiler, elemError));
                        declType.IsSimd = true;
                        declType.SimdLanes = lanes;
                        RecordSimdPointerAndDims(declType, declSpec);
                        break;
                    }
                    // Pointer depth contributed by a pointer alias (using Handle = void*); peeled
                    // from the resolved alias string below and combined with the declarator's stars.
                    int aliasPtrDepth = 0;
                    // Set when the spec names a generic interface instantiation, whose interfaceTable
                    // entry does not exist yet during this pre-pass.
                    bool genericSpecIsInterface = false;
                    // grammar: some Identifier occurrences were refactored into a genericIdentifier rule
                    std::string baseName;
                    auto* genParams = GenericSpecOf(typeSpec, baseName);
                    if (genParams != nullptr)
                    {
                        // Generic type instantiation: Box<MyType> -> Box$MyType
                        // The authoritative resolution runs on the SPELLED name below, once the
                        // argument list exists; this hop is the scanner's copy of the old shape.
                        baseName = ResolveAliasedNestedGenericBase(compiler, typeSpec, baseName);
                        const std::string spelledBase = baseName;
                        std::vector<std::string> typeArgs;
                        // `T<>` follows the bare-name path: an empty list carries no explicit args.
                        auto* parameterList = genParams->typeParameterList();
                        for (auto* entry : parameterList->typeParameterEntry())
                            {
                                // Keep scanner and codegen argument spellings in sync.
                                typeArgs.push_back(ResolveForwardTypeArg(entry));
                            }
                    NonGenericRefusal refusal = NonGenericRefusal::None;
                    baseName = ResolveGenericTemplateSpellingAtUse(
                        compiler, spelledBase, typeArgs, genParams, spelledBase, false, &refusal);
                    // Named here, not left to the main pass: a generic spelling that a namespace
                    // non-template hides would otherwise leak as a mangled '$int' in a signature.
                    if (baseName.empty() && refusal == NonGenericRefusal::EnclosingNamespace)
                        Compiler(genParams)->LogError(std::format("'{}' is not a generic type", spelledBase));
                    compiler->CompleteCxxTemplateTypeArgs(baseName, typeArgs);
                    std::string mangledName = MangleGenericInstance(*compiler, baseName, typeArgs);
                    // A generic INTERFACE instantiation is a fat pointer, not a struct: no shell,
                    // no default ctor. Mark it now - interfaceTable only fills in the main pass.
                    // The genericInterfaceInstances insert is deferred to the common tail below,
                    // past the LogErrors that can throw out of this function.
                    if (compiler->IsGenericInterfaceTemplateName(baseName))
                    {
                        genericSpecIsInterface = true;
                        // Re-mangle through ResolveForwardTypeArg so a nested generic argument
                        // (Container<Box<int>>) matches the main pass's Container$Box$int.
                        std::vector<std::string> interfaceArgs;
                        auto* parameterList = genParams->typeParameterList();
                        for (auto* entry : parameterList->typeParameterEntry())
                            interfaceArgs.push_back(ResolveForwardTypeArg(entry));
                        std::string interfaceBase = ResolveGenericTemplateSpellingAtUse(
                            compiler, spelledBase, interfaceArgs, genParams, spelledBase, false);
                        mangledName = MangleGenericInstance(*compiler, interfaceBase, interfaceArgs);
                    }
                    // No template anywhere by this name: skip the shell, which would suppress the
                    // `unknown type` this declaration is owed. Main pass gates alike (isKnownTemplate).
                    else if (compiler->AnyGenericTypeTemplateNamed(baseName))
                    {
                        // Pre-declare opaque struct type and default constructor so that
                        // uses inside function bodies are resolvable before the full
                        // definition is emitted by ProcessPendingInstantiations().
                        compiler->CreateStructType(mangledName, {});
                        LLVMBackend::TypeAndValue returnType{ .TypeName = mangledName };
                        compiler->CreateFunctionDeclaration(mangledName, returnType, {});
                    }
                    else
                    {
                        if (typeArgs.empty())
                        {
                            const std::string resolvedType = compiler->ResolveTypeAlias(
                                compiler->ResolveQualifiedName(baseName));
                            if (!compiler->AnyGenericTypeTemplateNamed(baseName)
                                && compiler->IsDataStructure(resolvedType)
                                && !compiler->IsCxxRecord(resolvedType)
                                && !compiler->IsCxxForeignTypeRegistered(resolvedType))
                                Compiler(genParams)->LogError(
                                    std::format("'{}' is not a generic type", spelledBase));
                        }
                        // Pre-pass copy: request a foreign C++ specialization so a field or
                        // parameter of that type has a real layout. Other failures stay silent:
                        // only the second pass can distinguish a miss from a later CFlat template.
                        std::string cxxError;
                        compiler->TryRequestCxxType(baseName, typeArgs, mangledName, cxxError);
                        // A define-group ODR mismatch is final even during the pre-pass; preserve
                        // its diagnostic instead of falling through to the unknown-type error.
                        if (cxxError.find("violates the C++ ODR") != std::string::npos)
                            Compiler(genParams)->LogError(cxxError);
                    }
                    declType.TypeName = mangledName;
                }
                else if (auto* fit = compiler->NativeTypeShadowsFunctionAlias(typeSpec->getText())
                                         ? nullptr : compiler->FindOrRequestFunctionTypeAlias(typeSpec->getText());
                         fit != nullptr)
                {
                    // Function-type alias (using Cb = function<R(Args)> | Lambda<R(Args)>): expand
                    // into the stored signature, mirroring the functionPointerSpecifier branch above.
                    declType.IsFunctionPointer     = true;
                    declType.TypeName              = fit->IsThinFnPtr() ? "__c_fn_ptr" : "__closure_fat_ptr";
                    if (fit->Rare.engaged() || declType.Rare.engaged())
                        declType.Rare.mut().FuncPtrReturnTypeName = fit->Rare.get().FuncPtrReturnTypeName;
                    declType.FuncPtrReturnPointer  = fit->FuncPtrReturnPointer;
                    declType.FuncPtrReturnOwned = fit->FuncPtrReturnOwned;
                    declType.FuncPtrReturnAlias = fit->FuncPtrReturnAlias;
                    if (fit->Rare.engaged() || declType.Rare.engaged())
                        declType.Rare.mut().FuncPtrReturnAliasSpelling = fit->Rare.get().FuncPtrReturnAliasSpelling;
                    declType.FuncPtrReturnHasStrippedInnerDimensions =
                        fit->FuncPtrReturnHasStrippedInnerDimensions;
                    declType.FuncPtrVariadic    = fit->FuncPtrVariadic;
                    declType.FuncPtrNoPrototype = fit->FuncPtrNoPrototype;
                    declType.FuncPtrReturnPointerDepth = fit->FuncPtrReturnPointerDepth;
                    declType.FuncPtrReturnConstMask = fit->FuncPtrReturnConstMask;
                    if (fit->Rare.engaged() || declType.Rare.engaged())
                        declType.Rare.mut().FuncPtrParams = fit->Rare.get().FuncPtrParams;
                    const int functionPtrDepth = PointerDepthOf(declSpecWithSuffix->pointer());
                    declType.Pointer               = functionPtrDepth > 0;
                    declType.ElemPointer            = functionPtrDepth >= 2;
                    declType.PointerDepth           = functionPtrDepth;
                    // Like the functionPointerSpecifier branch, this one breaks out of the
                    // specifier loop, so a trailing '[N]' has to be captured right here.
                    if (auto* fpDimSpec = ArrayDimsOf(declSpecWithSuffix))
                    {
                        auto fpDims = fpDimSpec->assignmentExpression();
                        declType.ArraySize = fpDims.empty() ? nullptr : fpDims[0];
                        for (size_t di = 1; di < fpDims.size(); di++)
                            declType.ExtraArrayDims.push_back(fpDims[di]);
                        if (fpDims.empty() && declType.IsThinFnPtr())
                        {
                            SetFunctionPointerArrayViewShape(declType);
                        }
                    }
                    break;
                }
                else if (auto* nestedType = typeSpec->typeName())
                {
                    ConstTypeSyntax shape;
                    if (ResolveConstTypeSyntax(compiler, nestedType, shape, &scanTypeSubstitutions_,
                            [this](auto* entry) { return ResolveForwardTypeArg(entry); },
                            [this](auto* member) { return ResolveMemberTypeSpecifier(member); },
                            [this](auto* tuple) {
                                return ResolveTupleTypeSpecifier(tuple);
                            }))
                    {
                        ApplyConstMaskThroughDepth(shape.ConstMask, shape.PointerDepth);
                        declType.TypeName = shape.TypeName;
                        declType.ConstMask |= shape.ConstMask;
                        declType.IsArrayView = shape.IsArrayView;
                        declType.Pointer = shape.IsArrayView;
                        aliasPtrDepth = shape.PointerDepth;
                    }
                }
                else
                {
                    std::string specText = canonicalTypeName.empty()
                        ? typeSpec->getText() : canonicalTypeName;
                    uint32_t memberMask = 0;
                    if (auto* memberType = typeSpec->memberTypeSpecifier())
                        specText = ResolveMemberTypeSpecifier(memberType, &memberMask);
                    else if (IsGlobalScopeQualifiedType(typeSpec))
                        specText = RootQualifiedTypeSpelling(typeSpec);
                    // Resolve namespace-scope C++ using-directives before a lazy foreign-type
                    // request so `using namespace inner; outer.Type` requests the real type.
                    std::string defaultedAliasType;
                    std::string defaultedAliasError;
                    const bool resolvedDefaultedAlias =
                        compiler->TryResolveDefaultedCxxGenericBaseAlias(
                            specText, defaultedAliasType, defaultedAliasError);
                    if (resolvedDefaultedAlias)
                        specText = defaultedAliasType;
                    else if (!defaultedAliasError.empty())
                        compiler->LogError(defaultedAliasError);
                    else
                        specText = compiler->ResolveQualifiedName(specText,
                            IsGlobalScopeQualifiedType(typeSpec));
                    if (!resolvedDefaultedAlias && defaultedAliasError.empty())
                    {
                        std::string cxxError;
                        compiler->TryRequestCxxType(specText, {}, specText, cxxError);
                    }
                    // A std::nullptr_t alias keeps its identity; alias expansion spells it void*.
                    if (compiler->IsCxxNullptrTAlias(specText)) declType.IsCxxNullptrT = true;
                    declType.TypeName = compiler->ResolveQualifiedName(specText,
                        IsGlobalScopeQualifiedType(typeSpec));
                    if (!IsGlobalScopeQualifiedType(typeSpec)
                        && IsUnparameterizedNamedTypeSpecifier(typeSpec)
                        && scanTypeSubstitutions_.find(
                            typeSpec->getText()) == scanTypeSubstitutions_.end())
                    {
                        const auto aggregateScopes = EnclosingAggregateNamesFromContext(compiler, typeSpec);
                        const std::string contextual = ResolveContextualTypeName(compiler,
                            typeSpec->getText(), declType.TypeName, typeSpec, aggregateScopes,
                            NamespaceNameFromContext(compiler, typeSpec));
                        if (!contextual.empty()) declType.TypeName = contextual;
                    }
                    // Resolve type aliases (e.g. user-defined aliases)
                    declType.ConstMask |= compiler->ResolveTypeAliasConstMask(declType.TypeName);
                    if (typeSpec->memberTypeSpecifier() != nullptr) declType.ConstMask |= memberMask;
                    declType.TypeName = compiler->ResolveTypeAlias(declType.TypeName);
                    // An enum names a real type here: bind it to its registered (scoped) key and
                    // record the backing spelling that carries its width and signedness.
                    if (std::string enumKey = compiler->ResolveEnumTypeName(declType.TypeName);
                        !enumKey.empty())
                    {
                        declType.TypeName = enumKey;
                        std::string backing = compiler->GetEnumBackingType(enumKey);
                        if (!backing.empty() || declType.Rare.engaged())
                            declType.Rare.mut().EnumBacking = std::move(backing);
                        declType.IsScopedEnum = compiler->IsScopedEnumTypeName(enumKey);
                    }
                    // Peel an array alias's brackets (using Vec3 = float[3]) BEFORE the stars so
                    // "int*[3]" yields dims {3} over base "int*".
                    std::vector<uint64_t> aliasDims;
                    if (PeelAliasArrayDims(declType.TypeName, aliasDims))
                    {
                        declType.AliasArraySize = aliasDims[0];
                        if (aliasDims.size() > 1 || declType.Rare.engaged())
                            declType.Rare.mut().AliasInnerDims.assign(aliasDims.begin() + 1, aliasDims.end());
                    }
                    aliasPtrDepth = PeelAliasPointerStars(declType.TypeName);
                }
                // Combine alias pointer depth with the declarator's written stars.
                {
                    int declStars = declSpecWithSuffix->pointer() != nullptr ?
                        (int)declSpecWithSuffix->pointer()->Star().size() : 0;
                    int totalPtr = aliasPtrDepth + declStars;
                    if (totalPtr >= 1) declType.Pointer = true;
                    if (totalPtr >= 2) declType.ElemPointer = true;
                    declType.PointerDepth = totalPtr;
                }
                if (auto* dimSpec = ArrayDimsOf(declSpecWithSuffix))
                {
                    auto dims = dimSpec->assignmentExpression();
                    declType.ArraySize = dims.empty() ? nullptr : dims[0];
                    for (size_t di = 1; di < dims.size(); di++)
                        declType.ExtraArrayDims.push_back(dims[di]);
                    if (dims.empty())
                    {
                        // Preserve a declarator '*' as element pointer-ness for `T*[]`.
                        bool elementPointer = declType.Pointer;
                        declType.IsArrayView = true;
                        declType.Pointer = true;
                        declType.ElemPointer = elementPointer || declType.ElemPointer;
                    }
                }
                if (ArrayPtrOf(declSpecWithSuffix))
                {
                    LLVMBackend::TypeAndValue baseType = declType;
                    baseType.Pointer = false;
                    baseType.ElemPointer = false;
                    baseType.PointerDepth = 0;
                    baseType.IsArrayView = false;
                    const std::string baseSpelling = SpellType(*compiler, baseType);
                    if (declType.IsArrayView)
                        compiler->LogError(std::format("pointer to array-view '{}[]*' is not a valid type. "
                            "To return several results, return one 'T[]' and pass the rest as out-parameters: "
                            "a 'T[]' for arrays (each keeps its noalias contract) and a 'T*' for scalars.",
                            baseSpelling));
                    else
                        compiler->LogError(std::format("pointer to fixed array '{}[N]*' is not a valid type; "
                            "pass '{}*' (a fixed array decays to a pointer to its first element).",
                            baseSpelling, baseSpelling));
                }
                declType.IsInterface = genericSpecIsInterface || compiler->IsInterfaceType(declType.TypeName);
                if (declType.IsInterface && declSpecWithSuffix->pointer() != nullptr)
                {
                    LLVMBackend::TypeAndValue interfaceBase = declType;
                    interfaceBase.Pointer = false;
                    interfaceBase.ElemPointer = false;
                    interfaceBase.PointerDepth = 0;
                    interfaceBase.IsArrayView = false;
                    compiler->LogError(std::format("pointer '*' is not allowed on interface type '{}'",
                        SpellType(*compiler, interfaceBase)));
                }
                // Past the throwing checks: this spec really does name a generic interface.
                if (genericSpecIsInterface)
                    compiler->gts.genericInterfaceInstances.insert(declType.TypeName);
                if (declType.IsInterface)
                {
                    declType.IsInterfacePointer = declSpecWithSuffix->pointer() != nullptr;
                    if (declType.IsInterfacePointer)
                        declType.Pointer = true;
                }
                // Keep this mirror of the MainListener rewrite for parameters and return types.
                // Struct fields are parsed in the main pass.
                bool isParameterDecl = RuleAs<CFlatParser::ParameterDeclarationContext>(
                    declSpecs->parent) != nullptr;
                const bool isReturnDecl =
                    RuleAs<CFlatParser::FunctionDefinitionContext>(declSpecs->parent) != nullptr
                    || RuleAs<CFlatParser::InterfaceMethodContext>(declSpecs->parent) != nullptr;
                bool hasExternSpecifier = false;
                for (auto candidate : declSpecs->declarationSpecifier())
                    if (candidate->storageClassSpecifier() != nullptr
                        && candidate->storageClassSpecifier()->Extern() != nullptr)
                        hasExternSpecifier = true;
                const bool uniqueArrayOk = IsLocalDeclarationSpecifiers(declSpecs);
                if (hasUniqueSpecifier
                    && !UniqueDeclPointeeIsUnbound(compiler, declSpecs, declType.TypeName)
                    && (isParameterDecl
                        || IsLocalDeclarationSpecifiers(declSpecs)
                        || isReturnDecl)
                    && (!isReturnDecl || !hasExternSpecifier)
                    && declType.TypeName != "void"
                    && (declType.IsFatInterfaceValue()
                        || (!declType.IsInterface && declType.Pointer && !declType.ElemPointer))
                    && !declType.IsArrayView
                    && (declType.ArraySize == nullptr || uniqueArrayOk)
                    && declType.AliasArraySize == 0 && (declType.ExtraArrayDims.empty() || uniqueArrayOk)
                    && (declSpecs->parent == nullptr
                        || (uniqueArrayOk || !HasParameterArrayDeclarator(declSpecs))))
                {
                    // Mirror of the codegen copy: the declared allocation alignment travels in
                    // the type, so `alignas(0, N) unique T*` names `unique<T, N>`.
                    std::vector<std::string> uniqueArgs{ declType.TypeName };
                    if (allocAlignSpecifierValue != 0)
                        uniqueArgs.push_back(std::to_string(allocAlignSpecifierValue));
                    // R5 mirror: a C++ class pointee is std::unique_ptr<T>. Silent on a failed
                    // request - the main pass owns the diagnostic.
                    std::string cxxUniqueError;
                    const std::string cxxUniqueType =
                        declType.IsFatInterfaceValue() || allocAlignSpecifierValue != 0
                        ? std::string()
                        : compiler->CxxUniquePtrForUniqueKeyword(declType.TypeName, cxxUniqueError);
                    if (!cxxUniqueType.empty())
                        declType.Rare.mut().DiagnosticTypeName = "unique " + SpellType(*compiler, declType);
                    declType.TypeName = !cxxUniqueType.empty() ? cxxUniqueType
                        : MangleGenericInstance(*compiler, "unique", uniqueArgs);
                    if ((isParameterDecl || isReturnDecl) && cxxUniqueType.empty()
                        && compiler->AnyGenericTypeTemplateNamed("unique"))
                    {
                        compiler->CreateStructType(declType.TypeName, {});
                        LLVMBackend::TypeAndValue returnType{ .TypeName = declType.TypeName };
                        compiler->CreateFunctionDeclaration(declType.TypeName, returnType, {});
                    }
                    declType.Pointer = false;
                    declType.ElemPointer = false;
                    declType.PointerDepth = 0;
                    hasUniqueSpecifier = false;
                    // The declared type is now the wrapper STRUCT, not the interface it stores.
                    declType.IsInterface = false;
                    declType.IsInterfacePointer = false;
                    if (isParameterDecl && cxxUniqueType.empty())
                        declType.IsMove = true;
                }
                if (declSpecWithSuffix->Question())
                {
                    if (declType.IsPrimitive())
                        compiler->LogError(std::format("nullable '?' is not allowed on primitive type '{}'",
                            SpellType(*compiler, declType)));
                    else
                    {
                        declType.IsNullable = true;
                        declType.Pointer = true;
                    }
                }
                // Mirror the main pass: aliases of scalar string, views, and nullable string are
                // refused after using aliases have resolved; real pointer aliases remain legal.
                if (declType.IsAlias && !typeNameIsGenericDerivedAlias
                    && declType.TypeName == "string" && declType.PointerDepth == 0)
                    compiler->LogError("'alias' applies to pointer types only; 'string' is a primitive");
                break;
            }
            else if (storageSpec)
            {
                declType.external = storageSpec->Extern() != nullptr;
                declType.threadLocal = storageSpec->ThreadLocal() != nullptr;
                // `static` on a LOCAL selects module-global storage + a run-once initializer.
                if (storageSpec->Static() != nullptr) declType.staticStorage = true;
            }
            else if (auto funcSpec = declSpec->functionSpecifier())
            {
                if (funcSpec->getText() == "stdcall")
                    declType.CallConv = LLVMBackend::CallingConv::Stdcall;
                else if (funcSpec->getText() == "cdecl")
                    declType.CallConv = LLVMBackend::CallingConv::Cdecl;
            }
            else if (auto* alignSpec = declSpec->alignmentSpecifier())
            {
                // ForwardRefScanner: the SLOT alignment (arg1) doesn't affect forward declarations,
                // but arg2 (allocation alignment) must be recorded onto the registered signature so
                // a return-type/param clause survives into the call-site checks. The shared folder
                // keeps this pass consistent with the codegen pass for constant expressions.
                auto cexprs = alignSpec->constantExpression();
                size_t idx = (alignSpec->typeName() != nullptr) ? 0 : 1;
                if (cexprs.size() > idx)
                {
                    auto folded = FoldCompileTimeInt(compiler, cexprs[idx]->conditionalExpression());
                    if (folded && *folded > 0 && *folded <= 4096
                        && ((*folded & (*folded - 1)) == 0))
                        declType.AllocAlignValue = static_cast<uint64_t>(*folded);
                }
            }
        }
        // Mirror of the codegen copy: an explicitly spelled `unique<T, N>` folds its ALIGN
        // generic argument back onto AllocAlignValue so both spellings register the same type.
        if (declType.AllocAlignValue == 0)
            declType.AllocAlignValue = CoreUniqueDeclaredAllocAlign(compiler, declType.TypeName);
        bool hasConstQualifier = false;
        for (auto* spec : declSpecs->declarationSpecifier())
            if (spec->typeQualifier() != nullptr)
                hasConstQualifier = true;
        if (hasConstQualifier)
            declType.ApplyWholeWordConst();
        if (declType.PointerDepth > MaxDeclaratorPointerDepth)
        {
            auto* depthSite = LastDeclarationTypeSpecifier(declSpecs->declarationSpecifier());
            const std::string message = std::format("pointer depth {} exceeds the supported {} levels",
                declType.PointerDepth, MaxDeclaratorPointerDepth);
            if (depthSite != nullptr) Compiler(depthSite)->LogError(message);
            else Compiler(declSpecs)->LogError(message);
        }
        return declType;
    }

std::vector<LLVMBackend::DeclTypeAndValue> ForwardRefScanner::ParseParameterTypeList(CFlatParser::ParameterTypeListContext* paramTypeList) {
        std::vector<LLVMBackend::DeclTypeAndValue> params;
        if (paramTypeList == nullptr)
            return params;

        auto paramList = paramTypeList->parameterList();
        for (auto paramDecl : paramList->parameterDeclaration())
        {
            LLVMBackend::DeclTypeAndValue paramType = ParseDeclarationSpecifiers(paramDecl->declarationSpecifiers());
            if (auto declarer = paramDecl->declarator())
                if (auto directDeclarer = declarer->directDeclarator())
                    paramType.VariableName = getDirectDeclName(directDeclarer);
            // A parameter's `alignas(_, N)` allocation alignment now rides in declarationSpecifiers
            // (prefix), so ParseDeclarationSpecifiers above already recorded paramType.AllocAlignValue.
            if (paramType.IsMove && paramType.IsBond)
                Compiler(paramDecl)->LogError(std::format("parameter '{}': 'bond' and 'move' are mutually exclusive", paramType.VariableName));
            if (auto* lc = paramDecl->lockClause())
            {
                auto args = lc->lockArgList()->expression();
                std::string lockText = args.size() == 1 ? args[0]->getText() : std::string();
                if (args.size() == 1 && NormalizeLockText(lockText) == "this")
                {
                    paramType.LockThis = true;
                    paramType.LockThisMode = LockModeFromSuffix(LockTextMode(lockText));
                }
                else
                    Compiler(paramDecl)->LogError("lock(this) is the only supported form on function parameters");
            }
            paramType.DefaultValue = paramDecl->initializer();
            // A non-pointer void parameter is refused by the main pass; keep it out of the signature so LLVM never sees it.
            if (!paramType.Pointer && Compiler(paramDecl)->ResolveTypeAlias(paramType.TypeName) == "void")
                continue;
            params.push_back(paramType);
        }
        return params;
    }

// True when a tuple inside a signature names an unknown element. Such a function is not declared
// here: the main pass reports the element, and a declaration left behind is a by-value aggregate
// that never completes, which an expect_error catch then leaves for module end.
static bool TupleTypeSpecifierNamesUnknownElement(LLVMBackend* compiler, antlr4::tree::ParseTree* node)
{
        if (node == nullptr) return false;
        if (auto* tts = RuleAs<CFlatParser::TupleTypeSpecifierContext>(node); tts != nullptr)
        {
            if (tts->tupleTypePackEntry() != nullptr) return false;
            for (auto* entry : tts->tupleTypeEntry())
            {
                auto* elem = entry->typeSpecifier();
                if (elem == nullptr) continue;
                if (elem->tupleTypeSpecifier() != nullptr)
                {
                    if (TupleTypeSpecifierNamesUnknownElement(compiler, elem->tupleTypeSpecifier()))
                        return true;
                    continue;
                }
                if (elem->genericIdentifier() == nullptr
                    || elem->genericIdentifier()->genericTypeParameters() != nullptr)
                    continue;
                PrimitiveTypeError spellError;
                const std::string name = CanonicalTypeSpecifierText(
                    elem, entry->multiWordTypeSuffix(), false, &spellError);
                if (!TupleElementEntryNamesType(compiler, entry, name)) return true;
            }
            return false;
        }
        for (auto* child : node->children)
            if (TupleTypeSpecifierNamesUnknownElement(compiler, child)) return true;
        return false;
}

/*
 * The index of the parameter that a free function's whole body returns, when the body is one
 * `return <name>;` and both the parameter and the return are raw pointers (`T* f(T* p) { return p; }`).
 * The same shape AliasOriginIdentityParam finds in an emitted body; -1 otherwise.
 */
static int IdentityReturnParamIndex(CFlatParser::FunctionDefinitionContext* func,
                                    const std::vector<LLVMBackend::DeclTypeAndValue>& params,
                                    const LLVMBackend::TypeAndValue& returnType)
{
        if (!returnType.Pointer || returnType.PointerDepth != 1 || returnType.IsMove) return -1;
        auto* items = func->compoundStatement() != nullptr ? func->compoundStatement()->blockItemList() : nullptr;
        if (items == nullptr || items->blockItem().size() != 1) return -1;
        auto* statement = items->blockItem()[0]->statement();
        auto* jump = statement != nullptr ? statement->jumpStatement() : nullptr;
        if (jump == nullptr || jump->expression() == nullptr) return -1;
        // Descend the single-child chain to the bare identifier; `( e )` stands for e.
        antlr4::tree::ParseTree* node = jump->expression();
        CFlatParser::PrimaryExpressionContext* primary = nullptr;
        while (primary == nullptr)
        {
            auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            if (rule == nullptr) return -1;
            if (auto* paren = RuleAs<CFlatParser::PrimaryExpressionContext>(rule); paren != nullptr)
            {
                if (paren->children.size() != 3 || RuleAs<CFlatParser::ExpressionContext>(paren->children[1]) == nullptr)
                    primary = paren;
                else
                    node = paren->children[1];
                continue;
            }
            if (rule->children.size() != 1) return -1;
            node = rule->children[0];
        }
        auto* identifier = primary->genericIdentifier();
        if (primary->children.size() != 1 || identifier == nullptr || identifier->children.size() != 1
            || identifier->Identifier() == nullptr)
            return -1;
        // The name resolves to the function's own parameter: the only binding a one-statement body sees.
        const std::string name = identifier->Identifier()->getText();
        for (size_t i = 0; i < params.size(); ++i)
            if (params[i].VariableName == name)
                return params[i].Pointer && params[i].PointerDepth == 1 && !params[i].IsMove
                    && !params[i].IsAdopt && !params[i].IsUniqueAdoptedParam ? static_cast<int>(i) : -1;
        return -1;
}

void ForwardRefScanner::ScanFunctionDefinition(CFlatParser::FunctionDefinitionContext* func, const std::string& structName, const std::string& namespaceName, const std::vector<std::string>& extraRequiredLocks) {
        auto* compiler = Compiler(func);
        // Return-block functions are inlined at call sites - no LLVM proto needed.
        if (IsReturnBlockFunction(func))
            return;

        // Generic function templates are instantiated on demand - skip pre-declaration.
        if (func->genericTypeParameters() != nullptr)
            return;

        if (!namespaceName.empty() && structName.empty() && func->compoundStatement() != nullptr)
        {
            std::vector<antlr4::tree::ParseTree*> pending{ func->compoundStatement() };
            while (!pending.empty())
            {
                auto* node = pending.back();
                pending.pop_back();
                if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
                    if (auto* identifier = primary->genericIdentifier(); identifier != nullptr
                        && identifier->Identifier() != nullptr)
                        namespaceFunctionValueNames_.insert(identifier->Identifier()->getText());
                for (auto it = node->children.rbegin(); it != node->children.rend(); ++it)
                    pending.push_back(*it);
            }
        }

        const std::string rawFuncName = getFunctionName(func, compiler);
        std::string name = namespaceName.empty() ? rawFuncName : namespaceName + "." + rawFuncName;

        // Defaulted comparisons have no body or prototype, so record their metadata before
        // function bodies are scanned; codegen will synthesize each use.
        if (func->Default() != nullptr)
        {
            auto structure = compiler->dataStructures.find(structName);
            if (rawFuncName == "operator==" && structure != compiler->dataStructures.end())
                structure->second.HasDefaultedEquality = true;
            if (rawFuncName == "operator<=>" && structure != compiler->dataStructures.end())
            {
                structure->second.HasDefaultedSpaceship = true;
                const std::string result = compiler->ResolveTypeAlias(
                    ParseDeclarationSpecifiers(func->declarationSpecifiers()).TypeName);
                structure->second.DefaultedSpaceshipCategory = StdOrderingCategoryOf(result);
            }
            return;
        }

        auto returnType = ParseDeclarationSpecifiers(func->declarationSpecifiers());
        // 'auto' return type is only supported on generic function templates (already
        // skipped above) and return-block functions. Reaching this point with auto
        // means the user wrote a non-generic, non-return-block 'auto fn(...)' which
        // we cannot infer in v1. Diagnose here so GetType does not fire its less
        // helpful "unknown type 'auto'" later in this scan.
        if (returnType.TypeName == "auto")
        {
            Compiler(func)->LogErrorMessage("'{}' return type is only supported on generic functions (e.g. {})",
                { "auto", "auto f<T>(T x)" });
            return;
        }
        auto* paramTypeList = func->parameterTypeList();
        auto params = ParseParameterTypeList(paramTypeList);
        auto incompleteAggregate = [&](const LLVMBackend::TypeAndValue& type, bool pointerLike) {
            if (pointerLike) return false;
            std::string name = compiler->ResolveTypeAlias(type.TypeName);
            if (PeelAliasPointerStars(name) > 0) return false;
            auto definitionOrder = forwardDeclaredStructTypeSourceOrder_.find(name);
            if (definitionOrder == forwardDeclaredStructTypeSourceOrder_.end()
                || definitionOrder->second <= func->getStart()->getStartIndex())
                return false;
            auto found = compiler->dataStructures.find(name);
            return found != compiler->dataStructures.end() && found->second.StructType != nullptr
                && found->second.StructType->isOpaque();
        };
        const bool incompleteReturn = incompleteAggregate(returnType, returnType.Pointer
            || returnType.PointerDepth > 0 || returnType.IsArrayView);
        const bool incompleteParameter = std::any_of(params.begin(), params.end(), [&](const auto& param) {
            return incompleteAggregate(param, param.Pointer || param.PointerDepth > 0
                || param.IsArrayView || param.IsAlias || param.IsRvalueRef || param.CxxConstRef());
        });
        if (incompleteReturn || incompleteParameter)
        {
            deferredIncompleteFunctionDefinitions_.push_back({
                func, structName, namespaceName, compiler->GetCurrentNamespace(), extraRequiredLocks });
            return;
        }
        std::string cppBaseType;
        const bool borrowedCppOverride = !structName.empty()
            && compiler->IsCppStructName(structName)
            && compiler->GetCppStructBase(structName, cppBaseType)
            && HasSoftDeclarationSpecifier(func->declarationSpecifiers(), "override");
        if (borrowedCppOverride)
            for (auto& param : params)
                if (!param.Pointer && !param.IsAlias && !param.IsRvalueRef
                    && !param.CxxConstRef()
                    && compiler->CxxClassOverrideParamIsBorrowed(param.TypeName))
                    param.IsAlias = true;
        bool varargs = paramTypeList && paramTypeList->Ellipsis() != nullptr;

        // Operator new/delete/string and static methods are scoped to struct but have no 'this' param
        bool isOperatorFunc = (rawFuncName == "operator new"
                            || rawFuncName == "operator delete"
                            || rawFuncName == "operator string"
                            || rawFuncName == "operator bool");
        bool isStaticFunc = isFunctionStatic(func);
        const bool isMethod = !structName.empty() && !isOperatorFunc && !isStaticFunc;
        if (!structName.empty() && (isOperatorFunc || isStaticFunc))
        {
            name = structName + "." + rawFuncName;
        }
        else if (!structName.empty())
        {
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = structName;
            thisParam.VariableName = structName + "__";
            thisParam.Pointer = true;
            if (func->trailingConst() != nullptr) thisParam.ConstMask = 1;  // `this` is (const S)*
            params.insert(params.begin(), thisParam);
        }

        {
            LLVMBackend::NamespaceScope signatureScope(compiler, namespaceName);
            if (TupleTypeSpecifierNamesUnknownElement(compiler, func->declarationSpecifiers())
                || TupleTypeSpecifierNamesUnknownElement(compiler, paramTypeList))
                return;
        }
        std::vector<LLVMBackend::TypeAndValue> allParams(params.begin(), params.end());
        LLVMBackend::AliasScopeGuard functionAliasScope(compiler);
        const IfConstEvaluator scannerIfConst = [this](CFlatParser::ExpressionContext* expr) {
            return ScannerDecideIfConst(expr);
        };
        ApplyOwningSinkInference(compiler, func, allParams, scannerIfConst, returnType.IsAlias);

        bool returnsOwned = ComputeReturnsOwned(returnType, func, allParams);
        if (isMethod)
            RecordReceiverScan(compiler, func, name, returnType, allParams, varargs);

        const std::string linkageName = returnType.external && !namespaceName.empty()
            ? rawFuncName : std::string();
        const std::string uniqueName = compiler->ComputeMangledName(name, returnType, allParams, varargs);
        if (!returnType.Pointer && !returnType.IsAlias && !returnType.IsMove
            && compiler->IsForeignNontrivialCxxClass(returnType.TypeName)
            && compiler->IsDataStructure(returnType.TypeName)
            && compiler->HasForeignNontrivialCxxField(returnType.TypeName)
            && compiler->ReturnsViaCxxSret(returnType.TypeName)
            && !ClassifyNamedLocalReturnCandidates(func).empty())
                foreignCxxNrvoReturnFunctionNames_.insert(uniqueName);
        functionSourceOrder_[uniqueName] = func->getStart()->getStartIndex();
        auto& defaultContexts = compiler->cflatDefaultArgumentContexts[uniqueName];
        defaultContexts.clear();
        defaultContexts.resize(params.size());
        std::vector<LLVMBackend::TypeAndValue> contextParams(params.begin(), params.end());
        for (size_t i = 0; i < params.size(); ++i)
            if (params[i].DefaultValue != nullptr)
                defaultContexts[i] = { params[i].DefaultValue, namespaceName, contextParams, {}, {} };
        compiler->CreateFunctionDeclaration(name, returnType, allParams, returnType.external, varargs,
                                            returnsOwned, isMethod, returnType.CallConv, linkageName);
        // A closure argument asks this body whether the parameter is only called: keep it. Not a core
        // body: the compiler cache has none, and the answer must not depend on the cache.
        const bool takesClosure = func->compoundStatement() != nullptr
            && !compiler->CurrentSourceIsCoreLibrary() && std::ranges::any_of(params,
            [&](const auto& param) { return param.TypeName == "__closure_fat_ptr"
                || compiler->GetEncodedClosureType(param.TypeName) != nullptr; });
        const auto recordClosureBody = [&](const std::string& symbolName) {
            if (auto functions = compiler->functionTable.find(name); functions != compiler->functionTable.end())
                for (auto& symbol : functions->second)
                    if (symbol.UniqueName == symbolName && symbol.Function != nullptr && !symbol.IsCxx)
                        compiler->closureTakingBodies[symbol.Function] = func; };
        if (takesClosure)
        {
            compiler->HoldBodyOf(func->compoundStatement());
            recordClosureBody(uniqueName);
        }
        if (!returnType.external && structName.empty() && namespaceName.empty())
            if (const int identity = IdentityReturnParamIndex(func, params, returnType); identity >= 0)
                if (auto functions = compiler->functionTable.find(name); functions != compiler->functionTable.end())
                    for (auto& symbol : functions->second)
                        if (symbol.UniqueName == uniqueName && symbol.Function != nullptr)
                            compiler->aliasIdentityParams[symbol.Function] = identity;
        if (!returnType.external)
        {
            auto functions = compiler->functionTable.find(name);
            if (functions != compiler->functionTable.end())
                for (auto& symbol : functions->second)
                    if (symbol.UniqueName == uniqueName)
                    {
                        for (size_t i = 0; i < params.size(); ++i)
                        {
                            auto* initializer = params[i].DefaultValue;
                            if (initializer == nullptr) continue;
                            const auto& param = params[i];
                            const bool nativeDefault =
                                compiler->IsNativeCallSiteDefaultParam(param);
                            if (isMethod && !nativeDefault) continue;
                            const bool cxxClassExpression = initializer->assignmentExpression() != nullptr
                                && !param.Pointer && !param.IsAlias && !param.IsRvalueRef
                                && !isMethod
                                && compiler->HasCxxClassMember(param.TypeName)
                                && compiler->IsCxxRecord(param.TypeName);
                            if (!cxxClassExpression && !nativeDefault)
                                continue;
                            if (symbol.DefaultArguments.size() < params.size())
                                symbol.DefaultArguments.resize(params.size());
                            // Earlier free callers can inline this default in their full expression.
                            // Main codegen later supplies the factory name for calls below the definition.
                            symbol.DefaultArguments[i].kind = "cflat_callsite";
                        }
                        break;
                    }
        }
        if (!returnType.external && func->compoundStatement() != nullptr)
        {
            std::unordered_map<std::string, size_t> viewParams;
            for (size_t i = 0; i < allParams.size(); ++i)
                if (allParams[i].IsArrayView && !allParams[i].VariableName.empty())
                    viewParams.emplace(allParams[i].VariableName, i);

            auto directIdentifier = [](CFlatParser::ExpressionContext* expression) -> std::string {
                antlr4::tree::ParseTree* node = expression;
                while (node != nullptr
                    && RuleAs<CFlatParser::UnaryExpressionContext>(node) == nullptr)
                {
                    if (node->children.size() != 1) return {};
                    node = node->children.front();
                }
                auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
                if (unary == nullptr || unary->unaryOperator() != nullptr
                    || unary->postfixExpression() == nullptr
                    || unary->postfixExpression()->children.size() != 1)
                    return {};
                auto* primary = unary->postfixExpression()->primaryExpression();
                if (primary == nullptr || primary->children.size() != 1
                    || primary->genericIdentifier() == nullptr
                    || primary->genericIdentifier()->Identifier() == nullptr
                    || primary->genericIdentifier()->genericTypeParameters() != nullptr)
                    return {};
                return primary->genericIdentifier()->Identifier()->getText();
            };
            auto isWithin = [](antlr4::tree::ParseTree* node, antlr4::tree::ParseTree* ancestor) {
                for (auto* current = node; current != nullptr; current = current->parent)
                    if (current == ancestor) return true;
                return false;
            };
            auto visibleParameter = [&](CFlatParser::IterationStatementContext* loop,
                                        const std::string& parameterName) {
                for (antlr4::tree::ParseTree* ancestor = loop->parent;
                     ancestor != nullptr && ancestor != func; ancestor = ancestor->parent)
                {
                    if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(ancestor))
                        if (lambda->lambdaParamList() != nullptr)
                            for (auto* param : lambda->lambdaParamList()->lambdaParam())
                                if (param->Identifier() != nullptr
                                    && param->Identifier()->getText() == parameterName)
                                    return false;
                    if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(ancestor))
                    {
                        auto* items = compound->blockItemList();
                        const auto blockItems = items != nullptr ? items->blockItem()
                            : std::vector<CFlatParser::BlockItemContext*>{};
                        const size_t itemCount = blockItems.size();
                        size_t currentIndex = itemCount;
                        for (size_t i = 0; i < itemCount; ++i)
                            if (isWithin(loop, blockItems[i]))
                            {
                                currentIndex = i;
                                break;
                            }
                        for (size_t i = 0; i < currentIndex; ++i)
                        {
                            auto* declaration = blockItems[i]->declaration();
                            if (declaration == nullptr || declaration->initDeclaratorList() == nullptr)
                                continue;
                            for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                                if (init->declarator() != nullptr
                                    && init->declarator()->directDeclarator() != nullptr
                                    && getDirectDeclName(init->declarator()->directDeclarator())
                                        == parameterName)
                                    return false;
                        }
                    }
                    if (auto* parentLoop = RuleAs<CFlatParser::IterationStatementContext>(ancestor))
                    {
                        if (parentLoop->In() != nullptr && parentLoop->Identifier() != nullptr
                            && parentLoop->Identifier()->getText() == parameterName
                            && parentLoop->statement() != nullptr
                            && isWithin(loop, parentLoop->statement()))
                            return false;
                        if (parentLoop->forCondition() != nullptr
                            && parentLoop->forCondition()->forDeclaration() != nullptr)
                        {
                            auto* declaration = parentLoop->forCondition()->forDeclaration();
                            if (declaration->initDeclaratorList() != nullptr)
                                for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                                    if (init->declarator() != nullptr
                                        && init->declarator()->directDeclarator() != nullptr
                                        && getDirectDeclName(init->declarator()->directDeclarator())
                                            == parameterName)
                                        return false;
                        }
                    }
                }
                return true;
            };
            auto scanLoops = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
                if (node == nullptr) return;
                if (auto* loop = RuleAs<CFlatParser::IterationStatementContext>(node);
                    loop != nullptr && loop->In() != nullptr && loop->expression() != nullptr)
                {
                    const std::string collection = directIdentifier(loop->expression());
                    if (auto it = viewParams.find(collection); it != viewParams.end()
                        && visibleParameter(loop, collection))
                        compiler->RequireArrayViewCountParameter(uniqueName, it->second);
                }
                for (antlr4::tree::ParseTree* child : node->children) self(self, child);
            };
            // Its one effect needs a view parameter named by a loop.
            if (!viewParams.empty()) scanLoops(scanLoops, func->compoundStatement());
        }
        if (!returnType.external
            && std::any_of(allParams.begin(), allParams.end(), [](const auto& param) {
                return param.Pointer && !param.VariableName.empty();
            }))
            viewFieldMoveInferenceEntries_.push_back({
                .Definition = func,
                .SourceName = name,
                .UniqueName = compiler->ComputeMangledName(name, returnType, allParams, varargs),
                .Parameters = allParams,
            });
        if (returnType.external)
            compiler->NoteCFlatExternBody(name, linkageName.empty() ? name : linkageName);

        // An unannotated by-value struct return whose every path hands back a borrowed
        // parameter is an 'alias' (borrow) return - queue the inference so callers do not
        // free the result. The unique-ownership gate is applied when the queue is resolved.
        {
            std::string borrowedParam;
            auto directReturnProbe = returnType;
            directReturnProbe.IsAlias = false;
            const bool returnsDirectByValueParam = ClassifyValueStructReturns(
                compiler, func, directReturnProbe, allParams, nullptr, returnType.IsAlias)
                == ValueStructReturnKind::AllBorrowedParam;
            const bool returnsMovedByValueParam = ReturnsOnlyMovedByValueParam(
                compiler, func, directReturnProbe, allParams);
            const bool lambdaNamesParam = LambdaNamesReturnTypeParam(func, directReturnProbe, allParams);
            if (returnsDirectByValueParam || returnsMovedByValueParam || lambdaNamesParam)
                if (auto it = compiler->functionTable.find(name); it != compiler->functionTable.end())
                    for (auto& sym : it->second)
                        if (sym.Parameters.size() == allParams.size()
                            && std::equal(allParams.begin(), allParams.end(), sym.Parameters.begin(),
                                [](const auto& a, const auto& b) {
                                    return a.TypeName == b.TypeName && a.Pointer == b.Pointer;
                                }))
                        {
                            sym.ReturnsDirectByValueParam = returnsDirectByValueParam;
                            sym.ReturnsMovedByValueParam = returnsMovedByValueParam;
                            sym.LambdaNamesReturnTypeParam = lambdaNamesParam;
                        }
            if (!returnType.external
                && ClassifyValueStructReturns(compiler, func, returnType, allParams, &borrowedParam)
                == ValueStructReturnKind::AllBorrowedParam)
                compiler->QueueAliasReturnInference(name, returnType.TypeName, allParams);
            // A spelled `alias T f(T w) { return w; }`: mark it now so calls emitted before the
            // body still hand a temporary argument over (ReturnsAliasOfByValueParam).
            auto probe = returnType;
            probe.IsAlias = false;
            if (!returnType.external && returnType.IsAlias
                && ClassifyValueStructReturns(compiler, func, probe, allParams, &borrowedParam, true)
                    == ValueStructReturnKind::AllBorrowedParam)
                if (auto it = compiler->functionTable.find(name); it != compiler->functionTable.end())
                    for (auto& sym : it->second)
                        if (sym.ReturnType.IsAlias && sym.Parameters.size() == allParams.size()
                            && std::equal(allParams.begin(), allParams.end(), sym.Parameters.begin(),
                                [](const auto& a, const auto& b) { return a.TypeName == b.TypeName
                                    && a.Pointer == b.Pointer; }))
                            sym.ReturnsAliasOfByValueParam = true;
        }
        if (!returnType.external && returnType.Pointer)
            if (auto it = compiler->functionTable.find(name); it != compiler->functionTable.end())
            {
                SetPointerBorrowReturnSummaries(it->second, allParams,
                    ReturnsOnlyModuleGlobals(func, allParams, scannerIfConst),
                    ReturnsParameterBorrow(func, allParams, scannerIfConst),
                    ReturnsSingleParameterIndex(func, allParams, scannerIfConst),
                    ReturnsInferredOwned(func, allParams, scannerIfConst,
                        [&](const std::string& callee) { return FunctionNameIsExternC(compiler->functionTable, callee); }),
                    ReturnsInferredOwned(func, allParams, scannerIfConst));
            }

        // Populate RequiredLocks from the function's lock clause and any extra locks
        // inherited from a positional lock group (extraRequiredLocks).
        {
            std::vector<std::string> locks;
            if (auto* lockClauseCtx = func->lockClause())
            {
                // Arrow-normalized but suffix-BEARING: the mode is what tells the body seeding
                // whether the clause grants a write. Every consumer strips it (StripLockModeSuffix).
                for (auto* exprCtx : lockClauseCtx->lockArgList()->expression())
                    locks.push_back(ArrowNormalizeLockText(exprCtx->getText()));
            }
            for (const auto& extra : extraRequiredLocks)
                locks.push_back(extra);
            if (!locks.empty())
                compiler->SetFunctionRequiredLocks(name, std::move(locks));
        }

        if (auto* s = compiler->GetSymbolSink())
        {
            // Qualify member methods with their owning type ("double vec3.dot(...)"),
            // mirroring how namespace functions already carry their namespace in `name`.
            std::string displayTypeName = SpellTypeForSymbolDump(*compiler, returnType);
            std::string displayOwnerName;
            if (!structName.empty())
            {
                LLVMBackend::TypeAndValue ownerType;
                ownerType.TypeName = structName;
                displayOwnerName = SpellType(*compiler, ownerType);
            }
            std::string displayName = structName.empty() ? name : displayOwnerName + "." + rawFuncName;
            std::string sig = displayTypeName + " " + displayName + "(";
            bool first = true;
            for (const auto& p : params)
            {
                // Skip implicit 'this' pointer (name convention: TypeName__)
                if (p.VariableName.ends_with("__"))
                    continue;
                if (!first) sig += ", ";
                first = false;
                sig += SpellTypeForSymbolDump(*compiler, p);
                if (!p.VariableName.empty()) sig += " " + p.VariableName;
            }
            sig += ")";
            if (func->trailingConst() != nullptr) sig += " const";
            std::string doc = ExtractLeadingDoc(tokens_, func->getStart());
            s->Register(SymbolKind::Function, name, compiler->GetSourceFilePath(),
                        (int)func->getStart()->getLine(), (int)func->getStart()->getCharPositionInLine(),
                        sig, {}, doc, displayName);
            s->RegisterFunctionRange(name, compiler->GetSourceFilePath(),
                                     (int)func->getStart()->getLine(),
                                     (int)func->getStop()->getLine());

            // Namespace free functions also register under the unqualified name so a bare
            // hover/completion on "square" resolves to "Math.square" (mirrors the struct alias
            // below). Without this the doc comment and signature are unreachable from hover.
            if (structName.empty() && !namespaceName.empty())
                s->Register(SymbolKind::Function, rawFuncName, compiler->GetSourceFilePath(),
                            (int)func->getStart()->getLine(), (int)func->getStart()->getCharPositionInLine(),
                            sig, {}, doc, displayName);

            // Record an unused-function candidate. Only free functions: struct methods
            // can be re-emitted (and called) in another TU under monomorphization, so a
            // method unused in this file is not provably dead. Operators are dispatched
            // by symbol, not name token, so they never appear "used" - skip them too.
            if (structName.empty() && !isOperatorFunc && func->directDeclarator())
            {
                auto* nameDecl = func->directDeclarator();
                UnusedCandidate cand;
                cand.name = name;
                cand.kind = SymbolKind::Function;
                cand.file = compiler->GetSourceFilePath();
                cand.line = (int)nameDecl->getStart()->getLine();
                cand.col  = (int)nameDecl->getStart()->getCharPositionInLine();
                cand.isExported = returnType.external;  // extern -> visible to other TUs
                s->RegisterCandidate(cand);
            }

            // Also register under "TypeName.method" for dot-completion prefix lookup.
            // Operators and statics already have the qualified name; only instance methods need this.
            if (!structName.empty() && !isOperatorFunc && !isStaticFunc)
            {
                std::string qualName = structName + "." + rawFuncName;
                s->Register(SymbolKind::Function, qualName, compiler->GetSourceFilePath(),
                            (int)func->getStart()->getLine(), (int)func->getStart()->getCharPositionInLine(),
                            sig, {}, doc, displayName);
            }
        }

        // Pre-declare overloads for default parameters
        int firstDefault = -1;
        for (int i = 0; i < (int)params.size(); i++)
        {
            if (params[i].DefaultValue != nullptr) { firstDefault = i; break; }
        }
        // A defaulted wrapper passes its leading parameters on, so it is an identity helper too when
        // the identity parameter is one of them.
        const int identity = !returnType.external && structName.empty() && namespaceName.empty()
            ? IdentityReturnParamIndex(func, params, returnType) : -1;
        for (int cutoff = firstDefault; firstDefault >= 0 && cutoff < (int)params.size(); cutoff++)
        {
            std::vector<LLVMBackend::TypeAndValue> wrapperParams(params.begin(), params.begin() + cutoff);
            compiler->CreateFunctionDeclaration(name, returnType, wrapperParams, false, false);
            const std::string wrapperUniqueName = compiler->ComputeMangledName(
                name, returnType, wrapperParams, false);
            if (takesClosure) recordClosureBody(wrapperUniqueName);
            if (auto table = compiler->functionTable.find(name); table != compiler->functionTable.end())
                for (auto& symbol : table->second)
                    if (symbol.UniqueName == wrapperUniqueName && !symbol.IsCxx)
                    {
                        if (identity >= 0 && identity < cutoff && symbol.Function != nullptr)
                            compiler->aliasIdentityParams[symbol.Function] = identity;
                        if (symbol.DefaultArguments.size() <= symbol.Parameters.size())
                            symbol.DefaultArguments.resize(symbol.Parameters.size() + 1);
                        symbol.DefaultArguments[symbol.Parameters.size()].kind =
                            "cflat_default_param_wrapper";
                        break;
                    }
        }
    }

void ForwardRefScanner::FinalizeDeferredFunctionDefinitions()
{
        auto pending = std::move(deferredIncompleteFunctionDefinitions_);
        deferredIncompleteFunctionDefinitions_.clear();
        for (auto& deferred : pending)
        {
            LLVMBackend::NamespaceScope scope(compilerLLVM, deferred.CurrentNamespace);
            ScanFunctionDefinition(deferred.Function, deferred.StructName, deferred.NamespaceName,
                deferred.RequiredLocks);
        }
        for (auto& [name, overloads] : compilerLLVM->functionTable)
        {
            (void)name;
            if (overloads.size() < 2 || std::any_of(overloads.begin(), overloads.end(), [&](const auto& symbol) {
                    return functionSourceOrder_.count(symbol.UniqueName) == 0;
                }))
                continue;
            std::stable_sort(overloads.begin(), overloads.end(), [&](const auto& left, const auto& right) {
                return functionSourceOrder_.at(left.UniqueName) < functionSourceOrder_.at(right.UniqueName);
            });
        }
}

std::vector<CFlatParser::FunctionDefinitionContext*>
ForwardRefScanner::DeferredFunctionDefinitionContexts() const
{
        std::vector<CFlatParser::FunctionDefinitionContext*> functions;
        functions.reserve(deferredIncompleteFunctionDefinitions_.size());
        for (const auto& deferred : deferredIncompleteFunctionDefinitions_)
            functions.push_back(deferred.Function);
        return functions;
}

void ForwardRefScanner::ScanInterfaceDefinition(CFlatParser::InterfaceDefinitionContext* ctx,
                                 const std::string& namespaceName) {
        // Generic interface templates are not pre-declared; they are instantiated on demand.
        auto* nameGid = ctx->genericIdentifier();
        if (nameGid && nameGid->genericTypeParameters() != nullptr)
            return;

        if (!nameGid || !nameGid->Identifier()) return;
        // Registered under the enclosing namespace like a struct or class, so two namespaces may
        // each declare their own "IV" without one silently overwriting the other.
        std::string name = nameGid->Identifier()->getText();
        if (!namespaceName.empty())
            name = namespaceName + "." + name;

        // Record the interface's type-level annotations now (raw, unvalidated) so [uuid] is
        // available before a [winrt] class implementing it is emitted. The main pass validates.
        Compiler(ctx)->SetTypeAnnotations(name, ExtractAnnotations(ctx->annotationList()));

        std::vector<std::string> parentNames;
        for (auto* spec : ctx->baseSpecifier())
        {
            if (spec->genericTypeParameters() != nullptr)
                Compiler(spec)->LogError(
                    "generic arguments are not supported on a non-generic interface parent");
            parentNames.push_back(Compiler(ctx)->ResolveInterfaceName(BaseSpecifierName(spec)));
        }

        std::vector<LLVMBackend::InterfaceMethod> methods;
        for (auto method : InterfaceMethods(ctx))
        {
            LLVMBackend::InterfaceMethod m;
            m.ReturnType = ParseDeclarationSpecifiers(method->declarationSpecifiers());
            m.IsConst = method->trailingConst() != nullptr;
            m.Name = getInterfaceMethodName(method);
            auto declParams = ParseParameterTypeList(method->parameterTypeList());
            for (const auto& p : declParams)
                m.Parameters.push_back(p);
            methods.push_back(std::move(m));
        }

        std::vector<LLVMBackend::TypeAndValue> fields;
        for (auto* f : InterfaceFields(ctx))
        {
            LLVMBackend::TypeAndValue tv = ParseDeclarationSpecifiers(f->declarationSpecifiers());
            tv.VariableName = f->directDeclarator()->getText();
            fields.push_back(std::move(tv));
        }

        Compiler(ctx)->CreateInterfaceDefinition(name, parentNames, methods, fields,
                                                 DefinitionSiteText(Compiler(ctx), ctx));

        if (auto* s = Compiler(ctx)->GetSymbolSink())
        {
            LLVMBackend::TypeAndValue interfaceType;
            interfaceType.TypeName = name;
            const std::string displayName = SpellType(*Compiler(ctx), interfaceType);
            std::string sig = "interface " + displayName;
            if (!parentNames.empty())
            {
                sig += " : ";
                for (size_t i = 0; i < parentNames.size(); ++i)
                {
                    if (i > 0) sig += ", ";
                    LLVMBackend::TypeAndValue parentType;
                    parentType.TypeName = parentNames[i];
                    sig += SpellType(*Compiler(ctx), parentType);
                }
            }
            std::vector<std::string> memberNames;
            memberNames.reserve(memberNames.size() + methods.size());
            for (const auto& m : methods)
                memberNames.push_back(m.Name);
            for (const auto& f : fields)
                memberNames.push_back(f.VariableName);
            s->Register(SymbolKind::Interface, name, Compiler(ctx)->GetSourceFilePath(),
                        (int)ctx->getStart()->getLine(), (int)ctx->getStart()->getCharPositionInLine(),
                        sig, memberNames, ExtractLeadingDoc(tokens_, ctx->getStart()), displayName);

            // Interface FIELDS are reached like struct fields (`b.title`), so they need the same
            // "Type.field" symbols that dot-completion, hover and go-to-definition resolve
            // against. The interface's field list is already flattened over its parents, so an
            // inherited field is registered under this name too - pointing at the parent's
            // declaration site, which is where it is actually written.
            std::unordered_map<std::string, CFlatParser::InterfaceFieldContext*> ownFields;
            for (auto* f : InterfaceFields(ctx))
                ownFields[f->directDeclarator()->getText()] = f;

            const auto* allFields = Compiler(ctx)->GetInterfaceFields(name);
            static const std::vector<LLVMBackend::TypeAndValue> kNoFields;
            for (const auto& f : allFields != nullptr ? *allFields : kNoFields)
            {
                if (f.VariableName.empty()) continue;
                std::string typeSig = SpellTypeForSymbolDump(*Compiler(ctx), f);
                std::string key = name + "." + f.VariableName;
                LLVMBackend::TypeAndValue ownerType;
                ownerType.TypeName = name;
                std::string displayKey = SpellType(*Compiler(ctx), ownerType) + "." + f.VariableName;

                if (auto it = ownFields.find(f.VariableName); it != ownFields.end())
                {
                    auto* fc = it->second;
                    s->Register(SymbolKind::Field, key, Compiler(ctx)->GetSourceFilePath(),
                                (int)fc->getStart()->getLine(), (int)fc->getStart()->getCharPositionInLine(),
                                typeSig + " " + displayKey, {}, ExtractLeadingDoc(tokens_, fc->getStart()), displayKey);
                    continue;
                }
                // Inherited: reuse the parent's recorded location and doc. Copy them out before
                // registering - Register rehashes the symbol map and would invalidate the pointer.
                for (const auto& parent : parentNames)
                {
                    const SymbolDef* pd = s->Lookup(parent + "." + f.VariableName);
                    if (pd == nullptr) continue;
                    std::string pFile = pd->file, pDoc = pd->docComment;
                    int pLine = pd->line, pCol = pd->column;
                    s->Register(SymbolKind::Field, key, pFile, pLine, pCol,
                                typeSig + " " + displayKey, {}, pDoc, displayKey);
                    break;
                }
            }
        }
    }

void ForwardRefScanner::ScanStructDefinition(CFlatParser::StructDefinitionContext* ctx, const std::string& namespaceName) {
        ScanStructOrClassDefinition(ctx, namespaceName);
        // Record struct type-level annotations now (raw, like the class scan) so [Capability]
        // is visible before any body is walked. The main pass overwrites with the validated set.
        std::string typeName = ctx->directDeclarator()->getText();
        if (!namespaceName.empty()) typeName = namespaceName + "." + typeName;
        auto anns = ExtractAnnotations(ctx->annotationList());
        auto* compiler = Compiler(ctx);
        compiler->SetTypeAnnotations(typeName, anns);

        // Pre-register [Capability(...)] on the struct shell so a lock() lowered in a body
        // written ABOVE the lock type still classifies it. The main pass validates the names.
        if (ctx->genericTypeParameters() == nullptr)
        {
            std::vector<std::string> capIfaces;
            for (const auto& ann : anns)
                if (ann.Name == "Capability")
                    for (const auto& ifaceName : ann.Values)
                        capIfaces.push_back(ifaceName);
            if (!capIfaces.empty())
                compiler->RegisterStructStaticInterfaces(typeName, capIfaces);
        }
    }

void ForwardRefScanner::ScanClassDefinition(CFlatParser::ClassDefinitionContext* ctx, const std::string& namespaceName) {
        ScanStructOrClassDefinition(ctx, namespaceName);
        // Record class type-level annotations now (raw, like the interface scan) so
        // annotationof(Class,...) is available regardless of source order. The main pass
        // overwrites this with the validated set.
        std::string typeName = ctx->directDeclarator()->getText();
        if (!namespaceName.empty()) typeName = namespaceName + "." + typeName;
        Compiler(ctx)->SetTypeAnnotations(typeName, ExtractAnnotations(ctx->annotationList()));
    }

void ForwardRefScanner::ScanGlobalLockGroup(CFlatParser::LockFieldGroupContext* ctx, const std::string& namespaceName) {
        auto groupArgs = ctx->lockClause()->lockArgList()->expression();
        if (groupArgs.empty()) return;
        // Same canonicalization as GetLockArgCanonical in MainListener (both passes must agree).
        std::vector<std::string> groupLocks = { NormalizeLockText(groupArgs[0]->getText()) };
        for (auto* func : ctx->functionDefinition())
            ScanFunctionDefinition(func, {}, namespaceName, groupLocks);
    }

void ForwardRefScanner::RegisterRenameAlias(CFlatParser::UsingDeclarationContext* ctx) {
        RegisterPureRenameAlias(compilerLLVM, ctx);
        if (ctx == nullptr || ctx->Identifier() == nullptr
            || ctx->arrayTypeSuffix() != nullptr || ctx->typeSpecifier() == nullptr)
            return;
        if (ctx->pointer() == nullptr)
        {
            std::string genericBase;
            if (auto* genParams = GenericSpecOf(ctx->typeSpecifier(), genericBase))
            {
                std::vector<std::string> args;
                for (auto* entry : genParams->typeParameterList()->typeParameterEntry())
                    args.push_back(ResolveForwardTypeArg(entry));
                std::string resolvedBase = ResolveGenericTemplateSpellingAtUse(
                    compilerLLVM, genericBase, args, genParams, genericBase, false);
                compilerLLVM->CompleteCxxTemplateTypeArgs(resolvedBase, args);
                if (!compilerLLVM->AnyGenericTypeTemplateNamed(resolvedBase)
                    && !compilerLLVM->IsGenericInterfaceTemplateName(resolvedBase))
                {
                    std::string mangledName = MangleGenericInstance(*compilerLLVM, resolvedBase, args);
                    std::string cxxError;
                    compilerLLVM->TryRequestCxxType(resolvedBase, args, mangledName, cxxError);
                    // Keep the spelling visible to signatures regardless of whether the best-effort
                    // request found a foreign type; the main alias pass owns the eventual diagnostic.
                    compilerLLVM->RegisterTypeAlias(ctx->Identifier()->getText(), mangledName);
                }
            }
            return;
        }
        PrimitiveTypeError targetError;
        std::string targetSpelling = CanonicalTypeSpecifierText(
            ctx->typeSpecifier(), ctx->multiWordTypeSuffix(), false, &targetError);
        if (HasPrimitiveTypeError(targetError))
            compilerLLVM->LogError(LocalizePrimitiveTypeError(compilerLLVM, targetError));
        std::string target = compilerLLVM->ResolveQualifiedName(targetSpelling);
        target = compilerLLVM->ResolveManglingAlias(target);
        // An alias-of-alias (`using PP = IP*;`) inherits the earlier alias's stars.
        std::string chained = compilerLLVM->ResolveManglingPointerAlias(target);
        target = chained.empty() ? compilerLLVM->ResolveTypeAlias(target) : chained;
        int inheritedStars = PeelAliasPointerStars(target);
        if (!IsBareTypeName(target)
            || (!compilerLLVM->IsKnownTypeName(target)
                && compilerLLVM->gts.scannedTypeNames.count(target) == 0
                && compilerLLVM->gts.scannedEnumNames.count(target) == 0))
            return;
        std::string alias = ctx->Identifier()->getText();
        int stars = inheritedStars + (int)ctx->pointer()->Star().size();
        compilerLLVM->RegisterManglingPointerAlias(alias, target + std::string(stars, '*'));
}

ForwardRefScanner::ForwardRefScanner(LLVMBackend* compiler) : compilerLLVM(compiler) {}

void ForwardRefScanner::SetTokens(antlr4::BufferedTokenStream* t) { tokens_ = t; }

void ForwardRefScanner::FinalizeViewFieldMoveInference()
{
    if (compilerLLVM == nullptr || viewFieldMoveInferenceEntries_.empty()) return;

    auto publishSummary = [&](const ViewFieldMoveInferenceEntry& entry) {
        auto functions = compilerLLVM->functionTable.find(entry.SourceName);
        if (functions == compilerLLVM->functionTable.end()) return;
        for (auto& function : functions->second)
        {
            if (function.UniqueName != entry.UniqueName
                || function.Parameters.size() != entry.Parameters.size())
                continue;
            for (size_t i = 0; i < function.Parameters.size(); ++i)
                if (entry.Parameters[i].Rare.engaged() || function.Parameters[i].Rare.engaged())
                    function.Parameters[i].Rare.mut().ViewFieldMovePaths = entry.Parameters[i].Rare.get().ViewFieldMovePaths;
            compilerLLVM->NoteViewFieldMoves(functions->first, function.Parameters);
            return;
        }
    };

    for (const auto& entry : viewFieldMoveInferenceEntries_) publishSummary(entry);
    const IfConstEvaluator evalIfConst = [this](CFlatParser::ExpressionContext* expr) {
        return ScannerDecideIfConst(expr);
    };
    for (size_t pass = 0; pass < viewFieldMoveInferenceEntries_.size(); ++pass)
    {
        bool changed = false;
        for (auto& entry : viewFieldMoveInferenceEntries_)
        {
            size_t before = 0;
            for (const auto& param : entry.Parameters) before += param.Rare.get().ViewFieldMovePaths.size();
            auto* body = entry.Definition != nullptr
                ? entry.Definition->compoundStatement() : nullptr;
            if (BodyMayMoveViewField(body, compilerLLVM))
                InferViewFieldMovePaths(body, body, compilerLLVM, entry.Parameters, evalIfConst);
            size_t after = 0;
            for (const auto& param : entry.Parameters) after += param.Rare.get().ViewFieldMovePaths.size();
            changed = changed || after != before;
            publishSummary(entry);
        }
        if (!changed) break;
    }
}

LLVM_ATTRIBUTE_NOINLINE void ForwardRefScanner::CollectGlobalArrayViewNonInitializerStores(
        CFlatParser::TranslationUnitContext* tu, bool allowUnresolvedGlobals)
{
    if (tu == nullptr || compilerLLVM == nullptr) return;
    if (compilerLLVM->HasGlobalArrayViewStoreScan(tu))
        return;
    compilerLLVM->MarkGlobalArrayViewStoreScan(tu);
    std::unordered_set<std::string> names;
    std::unordered_set<std::string> unknownLengthNames;
    std::unordered_set<std::string> staticUnknownLengthStores;
    std::unordered_map<std::string, std::unordered_set<std::string>>
        staticUnknownLengthFieldStores;
    std::unordered_map<std::string, std::unordered_set<std::string>> globalUnknownLengthFieldStores;
    std::unordered_map<std::string, std::unordered_set<std::string>> unknownPersistentFieldTypes;
    std::vector<std::pair<std::string, std::string>> globalStoreEdges;
    std::vector<std::pair<std::string, std::string>> staticGlobalStoreEdges;
    struct StaticAggregateRoot
    {
        std::string Declarator;
        std::string Name;
        std::string TypeName;
    };
    std::vector<StaticAggregateRoot> staticAggregateRoots;
    std::vector<std::pair<std::string, std::string>> globalAggregateRoots;
    std::unordered_set<std::string> globalNames;
    for (const auto& [globalName, _] : compilerLLVM->globalNamedVariable)
    {
        globalNames.insert(globalName);
        const size_t separator = globalName.rfind('.');
        if (separator != std::string::npos)
            globalNames.insert(globalName.substr(separator + 1));
    }
    for (const std::string& globalName : compilerLLVM->GlobalArrayViewKnownGlobalNames())
    {
        globalNames.insert(globalName);
        const size_t separator = globalName.rfind('.');
        if (separator != std::string::npos)
            globalNames.insert(globalName.substr(separator + 1));
    }
    auto declaredTypeName = [&](CFlatParser::DeclarationSpecifiersContext* specs) {
        if (specs == nullptr) return std::string();
        std::string typeName = ParseDeclarationSpecifiers(specs).TypeName;
        if (!typeName.empty()) return compilerLLVM->ResolveTypeAlias(
            compilerLLVM->ResolveQualifiedName(typeName));
        for (auto* spec : specs->declarationSpecifier())
            if (spec->typeSpecifier() != nullptr)
            {
                PrimitiveTypeError error;
                typeName = CanonicalTypeSpecifierText(spec->typeSpecifier(), nullptr, false,
                    &error);
                if (!HasPrimitiveTypeError(error) && !typeName.empty())
                    return compilerLLVM->ResolveTypeAlias(
                        compilerLLVM->ResolveQualifiedName(typeName));
            }
        return std::string();
    };
    auto collectGlobalNames = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr
            || RuleAs<CFlatParser::ExpectErrorDeclarationContext>(node) != nullptr
            || RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr
            || RuleAs<CFlatParser::AggregateMemberContext>(node) != nullptr)
            return;
        if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
        {
            auto* list = declaration->initDeclaratorList();
            if (list != nullptr)
            {
                std::string aggregateType;
                if (declaration->declarationSpecifiers() != nullptr)
                    aggregateType = declaredTypeName(declaration->declarationSpecifiers());
                for (auto* init : list->initDeclarator())
                    if (init->declarator() != nullptr
                        && init->declarator()->directDeclarator() != nullptr)
                        if (std::string name = getDirectDeclName(
                                init->declarator()->directDeclarator());
                            !name.empty())
                        {
                            globalNames.insert(name);
                            if (!aggregateType.empty())
                                globalAggregateRoots.emplace_back(name, aggregateType);
                        }
            }
            return;
        }
        for (antlr4::tree::ParseTree* child : node->children) self(self, child);
    };
    collectGlobalNames(collectGlobalNames, tu);

    auto isWithin = [](antlr4::tree::ParseTree* node, antlr4::tree::ParseTree* ancestor) {
        for (auto* current = node; current != nullptr; current = current->parent)
            if (current == ancestor) return true;
        return false;
    };
    auto directIdentifier = [](CFlatParser::UnaryExpressionContext* lhs) -> std::string {
        if (lhs == nullptr || lhs->postfixExpression() == nullptr) return {};
        auto* postfix = lhs->postfixExpression();
        if (postfix->children.size() != 1 || postfix->primaryExpression() == nullptr) return {};
        auto* primary = postfix->primaryExpression();
        if (primary->children.size() != 1 || primary->genericIdentifier() == nullptr
            || primary->genericIdentifier()->Identifier() == nullptr
            || primary->genericIdentifier()->genericTypeParameters() != nullptr)
            return {};
        return primary->genericIdentifier()->Identifier()->getText();
    };
    auto directPathTarget = [](CFlatParser::UnaryExpressionContext* lhs) -> std::string {
        if (lhs == nullptr || lhs->unaryOperator() != nullptr || lhs->postfixExpression() == nullptr)
            return {};
        auto* postfix = lhs->postfixExpression();
        if (postfix->primaryExpression() == nullptr) return {};
        auto* identifier = postfix->primaryExpression()->genericIdentifier();
        if (identifier == nullptr || identifier->genericTypeParameters() != nullptr
            || identifier->Identifier() == nullptr)
            return {};

        std::string path = identifier->Identifier()->getText();
        bool wantMember = false;
        for (size_t i = 1; i < postfix->children.size(); ++i)
        {
            auto* terminal = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
            if (terminal != nullptr)
            {
                const std::string token = terminal->getText();
                if (token == "." || token == "->")
                {
                    if (wantMember) return {};
                    wantMember = true;
                }
                else return {};
                continue;
            }
            if (auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i]))
            {
                if (!wantMember) return {};
                path += "." + member->getText();
                wantMember = false;
                continue;
            }
            return {};
        }
        return wantMember ? std::string() : path;
    };
    auto containsArrayViewCast = [](antlr4::tree::ParseTree* expression) {
        bool found = false;
        auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr || found) return;
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
                cast != nullptr && cast->castTypeName() != nullptr
                && cast->castTypeName()->abstractDeclarator() != nullptr)
            {
                auto* abstract = cast->castTypeName()->abstractDeclarator();
                auto* suffix = abstract->arrayTypeSuffix();
                if (suffix != nullptr && suffix->arrayPtrSuffix() == nullptr
                    && suffix->arrayDimSpec() != nullptr
                    && std::ranges::all_of(suffix->arrayDimSpec()->assignmentExpression(),
                        [](auto* dimension) { return dimension == nullptr; }))
                    found = true;
            }
            for (antlr4::tree::ParseTree* child : node->children) self(self, child);
        };
        visit(visit, expression);
        return found;
    };
    auto containsCallExpression = [](antlr4::tree::ParseTree* expression) {
        bool found = false;
        auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr || found) return;
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
                postfix != nullptr && !postfix->LeftParen().empty())
                found = true;
            for (antlr4::tree::ParseTree* child : node->children) self(self, child);
        };
        visit(visit, expression);
        return found;
    };
    auto containsNewArrayExpression = [](antlr4::tree::ParseTree* expression) {
        bool found = false;
        auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr || found) return;
            if (auto* allocation = RuleAs<CFlatParser::NewExpressionContext>(node);
                allocation != nullptr && allocation->LeftBracket() != nullptr)
                found = true;
            for (antlr4::tree::ParseTree* child : node->children) self(self, child);
        };
        visit(visit, expression);
        return found;
    };
    auto simplePrimaryExpression = [](antlr4::tree::ParseTree* expression)
        -> CFlatParser::PrimaryExpressionContext* {
        auto* node = expression;
        while (node != nullptr
            && RuleAs<CFlatParser::PrimaryExpressionContext>(node) == nullptr)
        {
            if (node->children.size() != 1) return nullptr;
            node = node->children.front();
        }
        return RuleAs<CFlatParser::PrimaryExpressionContext>(node);
    };
    auto simpleIdentifierExpression = [&](antlr4::tree::ParseTree* expression) -> std::string {
        auto* primary = simplePrimaryExpression(expression);
        if (primary == nullptr || primary->children.size() != 1
            || primary->genericIdentifier() == nullptr
            || primary->genericIdentifier()->Identifier() == nullptr
            || primary->genericIdentifier()->genericTypeParameters() != nullptr)
            return {};
        return primary->genericIdentifier()->Identifier()->getText();
    };
    auto simpleMemberPathExpression = [&](antlr4::tree::ParseTree* expression) -> std::string {
        auto* node = expression;
        while (node != nullptr
            && RuleAs<CFlatParser::PostfixExpressionContext>(node) == nullptr)
        {
            if (node->children.size() != 1) return {};
            node = node->children.front();
        }
        auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
        if (postfix == nullptr || postfix->primaryExpression() == nullptr
            || postfix->primaryExpression()->children.size() != 1
            || postfix->primaryExpression()->genericIdentifier() == nullptr
            || postfix->primaryExpression()->genericIdentifier()->Identifier() == nullptr
            || postfix->primaryExpression()->genericIdentifier()->genericTypeParameters() != nullptr)
            return {};
        std::string path = postfix->primaryExpression()->genericIdentifier()->Identifier()->getText();
        bool wantMember = false;
        for (size_t i = 1; i < postfix->children.size(); ++i)
        {
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]))
            {
                if (wantMember || (terminal->getText() != "." && terminal->getText() != "->"))
                    return {};
                wantMember = true;
                continue;
            }
            if (auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i]))
            {
                if (!wantMember) return {};
                path += "." + member->getText();
                wantMember = false;
                continue;
            }
            return {};
        }
        return wantMember || path.find('.') == std::string::npos ? std::string() : path;
    };
    auto isDefaultOrNullExpression = [&](antlr4::tree::ParseTree* expression) {
        auto* primary = simplePrimaryExpression(expression);
        return primary != nullptr
            && (primary->Default() != nullptr || primary->NullPtrConstant() != nullptr);
    };
    auto enclosingNamespaceName = [](antlr4::tree::ParseTree* node) {
        std::vector<std::vector<std::string>> parts;
        for (auto* parent = node != nullptr ? node->parent : nullptr;
             parent != nullptr; parent = parent->parent)
            if (auto* scope = RuleAs<CFlatParser::NamespaceDefinitionContext>(parent))
            {
                std::vector<std::string> names;
                for (auto* identifier : scope->Identifier())
                    names.push_back(identifier->getText());
                if (!names.empty()) parts.push_back(std::move(names));
            }
        std::string qualified;
        for (auto group = parts.rbegin(); group != parts.rend(); ++group)
            for (const std::string& part : *group)
            {
                if (!qualified.empty()) qualified += ".";
                qualified += part;
            }
        return qualified;
    };
    std::unordered_map<std::string, bool> knownArrayViewReturnFunctions;
    auto collectKnownViewReturns = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
        {
            if (function->compoundStatement() == nullptr) return;
            const std::string rawName = getFunctionName(function, compilerLLVM);
            if (rawName.empty()) return;
            const std::string namespaceName = enclosingNamespaceName(function);
            const std::string functionName = namespaceName.empty()
                ? rawName : namespaceName + "." + rawName;
            const size_t parameterCount = function->parameterTypeList() != nullptr
                && function->parameterTypeList()->parameterList() != nullptr
                ? function->parameterTypeList()->parameterList()->parameterDeclaration().size() : 0;
            std::unordered_set<std::string> parameterNames;
            if (function->parameterTypeList() != nullptr
                && function->parameterTypeList()->parameterList() != nullptr)
                for (auto* parameter : function->parameterTypeList()->parameterList()
                        ->parameterDeclaration())
                    if (parameter != nullptr && parameter->declarator() != nullptr
                        && parameter->declarator()->directDeclarator() != nullptr)
                        if (std::string name = getDirectDeclName(
                                parameter->declarator()->directDeclarator());
                            !name.empty()) parameterNames.insert(std::move(name));
            bool sawReturn = false;
            // Most bodies hold a call, found early; the return scan only serves one still `known`.
            bool known = !containsCallExpression(function->compoundStatement())
                && !containsArrayViewCast(function->compoundStatement());
            auto inspectReturns = [&](auto&& inspect, antlr4::tree::ParseTree* body) -> void {
                if (body == nullptr) return;
                if (auto* jump = RuleAs<CFlatParser::JumpStatementContext>(body);
                    jump != nullptr && jump->Return() != nullptr)
                {
                    sawReturn = true;
                    if (jump->expression() != nullptr)
                    {
                        auto* expression = jump->expression();
                        const std::string returnedIdentifier =
                            simpleIdentifierExpression(expression);
                        known = known && (!returnedIdentifier.empty()
                                && !parameterNames.contains(returnedIdentifier)
                            || containsNewArrayExpression(expression)
                            || isDefaultOrNullExpression(expression));
                    }
                    else if (jump->returnBraceInitializer() == nullptr
                        && jump->Default() == nullptr)
                        known = false;
                }
                for (antlr4::tree::ParseTree* child : body->children) inspect(inspect, child);
            };
            if (known) inspectReturns(inspectReturns, function->compoundStatement());
            if (!sawReturn) known = false;
            const std::string key = std::format("{}#{}", functionName, parameterCount);
            auto [entry, inserted] = knownArrayViewReturnFunctions.try_emplace(key, known);
            if (!inserted) entry->second = entry->second && known;
            return;
        }
        for (antlr4::tree::ParseTree* child : node->children) self(self, child);
    };
    collectKnownViewReturns(collectKnownViewReturns, tu);
    auto declaredNames = [&](CFlatParser::DeclarationContext* declaration,
                             std::unordered_set<std::string>& out) {
        if (declaration == nullptr || declaration->declarationSpecifiers() == nullptr
            || !IsLocalDeclarationSpecifiers(declaration->declarationSpecifiers())
            || declaration->initDeclaratorList() == nullptr)
            return;
        for (auto* init : declaration->initDeclaratorList()->initDeclarator())
            if (init->declarator() != nullptr && init->declarator()->directDeclarator() != nullptr)
                if (std::string local = getDirectDeclName(init->declarator()->directDeclarator());
                    !local.empty()) out.insert(std::move(local));
    };
    struct CompoundScopeInfo
    {
        std::unordered_map<std::string, size_t> DeclarationItem;
        std::unordered_map<std::string, const void*> LocalDeclarator;
        std::unordered_map<std::string, std::string> StaticDeclarator;
        std::unordered_map<const antlr4::tree::ParseTree*, size_t> ItemIndex;
        std::vector<bool> ReturnBeforeItem;

        // Index of the block item that holds `site`, or SIZE_MAX.
        size_t ItemOf(const antlr4::tree::ParseTree* site) const
        {
            for (auto* node = site; node != nullptr; node = node->parent)
            {
                if (auto item = ItemIndex.find(node); item != ItemIndex.end()) return item->second;
                if (RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr) break;
            }
            return SIZE_MAX;
        }
    };
    using CompoundScopeTable = std::unordered_map<
        CFlatParser::CompoundStatementContext*, CompoundScopeInfo>;
    auto shadowsAt = [&](CFlatParser::FunctionDefinitionContext* function,
                         CFlatParser::AssignmentExpressionContext* assignment,
                         const std::string& name,
                         const std::unordered_set<std::string>& functionParameters,
                         const std::unordered_set<std::string>& implicitThisFields,
                         const CompoundScopeTable& compoundScopes) {
        if (functionParameters.contains(name) || implicitThisFields.contains(name)) return true;

        for (antlr4::tree::ParseTree* ancestor = assignment->parent;
             ancestor != nullptr && ancestor != function; ancestor = ancestor->parent)
        {
            if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(ancestor))
                if (lambda->lambdaParamList() != nullptr)
                    for (auto* parameter : lambda->lambdaParamList()->lambdaParam())
                        if (parameter->Identifier() != nullptr
                            && parameter->Identifier()->getText() == name)
                            return true;
            if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(ancestor))
            {
                auto scope = compoundScopes.find(compound);
                if (scope != compoundScopes.end())
                {
                    auto declaration = scope->second.DeclarationItem.find(name);
                    const size_t childItem = declaration != scope->second.DeclarationItem.end()
                        ? scope->second.ItemOf(assignment) : SIZE_MAX;
                    if (childItem != SIZE_MAX && declaration->second < childItem)
                        return true;
                }
            }
            if (auto* loop = RuleAs<CFlatParser::IterationStatementContext>(ancestor))
            {
                if (loop->In() != nullptr && loop->Identifier() != nullptr
                    && loop->Identifier()->getText() == name
                    && loop->statement() != nullptr && isWithin(assignment, loop->statement()))
                    return true;
                if (loop->forCondition() != nullptr
                    && loop->forCondition()->forDeclaration() != nullptr)
                {
                    auto* declaration = loop->forCondition()->forDeclaration();
                    if (declaration->initDeclaratorList() != nullptr)
                    {
                        std::unordered_set<std::string> locals;
                        for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                            if (init->declarator() != nullptr
                                && init->declarator()->directDeclarator() != nullptr)
                                if (std::string local = getDirectDeclName(
                                        init->declarator()->directDeclarator());
                                    !local.empty()) locals.insert(std::move(local));
                        if (locals.contains(name)) return true;
                    }
                }
            }
        }
        return false;
    };

    auto staticBindingAt = [&](CFlatParser::FunctionDefinitionContext* function,
                               CFlatParser::AssignmentExpressionContext* assignment,
                               const std::string& name,
                               const std::unordered_set<std::string>& functionParameters,
                               const CompoundScopeTable& compoundScopes) -> std::string {
        if (name.empty() || functionParameters.contains(name)) return {};

        for (antlr4::tree::ParseTree* ancestor = assignment->parent;
             ancestor != nullptr && ancestor != function; ancestor = ancestor->parent)
        {
            if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(ancestor))
                if (lambda->lambdaParamList() != nullptr)
                    for (auto* parameter : lambda->lambdaParamList()->lambdaParam())
                        if (parameter->Identifier() != nullptr
                            && parameter->Identifier()->getText() == name)
                            return {};
            if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(ancestor))
            {
                auto scope = compoundScopes.find(compound);
                if (scope != compoundScopes.end())
                {
                    auto declaration = scope->second.DeclarationItem.find(name);
                    const size_t childItem = declaration != scope->second.DeclarationItem.end()
                        ? scope->second.ItemOf(assignment) : SIZE_MAX;
                    if (childItem != SIZE_MAX && declaration->second < childItem)
                    {
                        auto declarator = scope->second.StaticDeclarator.find(name);
                        return declarator == scope->second.StaticDeclarator.end()
                            ? std::string() : declarator->second;
                    }
                }
            }
            if (auto* loop = RuleAs<CFlatParser::IterationStatementContext>(ancestor))
            {
                if (loop->In() != nullptr && loop->Identifier() != nullptr
                    && loop->Identifier()->getText() == name
                    && loop->statement() != nullptr && isWithin(assignment, loop->statement()))
                    return {};
                if (loop->forCondition() != nullptr
                    && loop->forCondition()->forDeclaration() != nullptr)
                {
                    auto* declaration = loop->forCondition()->forDeclaration();
                    if (declaration->initDeclaratorList() != nullptr)
                        for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                            if (init->declarator() != nullptr
                                && init->declarator()->directDeclarator() != nullptr
                                && getDirectDeclName(init->declarator()->directDeclarator()) == name)
                                return {};
                }
            }
        }
        return {};
    };

    struct LocalBinding
    {
        const void* Declarator = nullptr;
        bool IsParameter = false;
    };
    auto localBindingAt = [&](CFlatParser::FunctionDefinitionContext* function,
                              antlr4::tree::ParseTree* site, const std::string& name,
                              const std::unordered_set<std::string>& functionParameters,
                              const CompoundScopeTable& compoundScopes) -> LocalBinding {
        if (name.empty()) return {};
        for (antlr4::tree::ParseTree* ancestor = site; ancestor != nullptr && ancestor != function;
             ancestor = ancestor->parent)
        {
            if (auto* lambda = RuleAs<CFlatParser::LambdaExpressionContext>(ancestor))
                if (lambda->lambdaParamList() != nullptr)
                    for (auto* parameter : lambda->lambdaParamList()->lambdaParam())
                        if (parameter->Identifier() != nullptr
                            && parameter->Identifier()->getText() == name)
                            return LocalBinding{ nullptr, true };
            if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(ancestor))
            {
                auto scope = compoundScopes.find(compound);
                if (scope != compoundScopes.end())
                {
                    auto declaration = scope->second.DeclarationItem.find(name);
                    const size_t childItem = declaration != scope->second.DeclarationItem.end()
                        ? scope->second.ItemOf(site) : SIZE_MAX;
                    if (childItem != SIZE_MAX && declaration->second < childItem)
                    {
                        auto local = scope->second.LocalDeclarator.find(name);
                        return LocalBinding{ local == scope->second.LocalDeclarator.end()
                            ? nullptr : local->second, false };
                    }
                }
            }
            if (auto* loop = RuleAs<CFlatParser::IterationStatementContext>(ancestor))
                if (loop->In() != nullptr && loop->Identifier() != nullptr
                    && loop->Identifier()->getText() == name && loop->statement() != nullptr
                    && isWithin(site, loop->statement()))
                    return LocalBinding{ nullptr, true };
        }
        return functionParameters.contains(name) ? LocalBinding{ nullptr, true } : LocalBinding{};
    };

    auto scanFunction = [&](CFlatParser::FunctionDefinitionContext* function) {
        if (function == nullptr || function->compoundStatement() == nullptr) return;
        auto* parameterList = function->parameterTypeList() != nullptr
            ? function->parameterTypeList()->parameterList() : nullptr;
        std::unordered_set<std::string> candidateLocals;
        std::unordered_set<std::string> candidateStatics;
        std::vector<CFlatParser::AssignmentExpressionContext*> candidateAssignments;
        auto collectCandidates = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            // A declaration and an assignment both span two or more tokens.
            if (node == nullptr || !antlr4::RuleContext::is(*node) || SpansOneToken(node)) return;
            if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
            {
                bool isStatic = false;
                if (auto* specs = declaration->declarationSpecifiers())
                    for (auto* spec : specs->declarationSpecifier())
                        if (auto* storage = spec->storageClassSpecifier();
                            storage != nullptr && storage->Static() != nullptr)
                            isStatic = true;
                if (auto* list = declaration->initDeclaratorList())
                    for (auto* init : list->initDeclarator())
                        if (init->declarator() != nullptr
                            && init->declarator()->directDeclarator() != nullptr)
                            if (std::string name = getDirectDeclName(
                                    init->declarator()->directDeclarator());
                                !name.empty())
                            {
                                candidateLocals.insert(name);
                                if (isStatic) candidateStatics.insert(std::move(name));
                            }
            }
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
                assignment != nullptr && assignment->assignmentOperator() != nullptr)
                candidateAssignments.push_back(assignment);
            for (antlr4::tree::ParseTree* child : node->children) self(self, child);
        };
        collectCandidates(collectCandidates, function->compoundStatement());
        // No assignment, no persistent store: skip naming the parameters and receiver fields.
        if (candidateAssignments.empty()) return;
        std::unordered_set<std::string> functionParameters;
        if (parameterList != nullptr)
            for (auto* parameter : parameterList->parameterDeclaration())
                if (parameter != nullptr && parameter->declarator() != nullptr
                    && parameter->declarator()->directDeclarator() != nullptr)
                    if (std::string name = getDirectDeclName(
                            parameter->declarator()->directDeclarator());
                        !name.empty()) functionParameters.insert(std::move(name));

        std::unordered_set<std::string> implicitThisFields;
        std::string implicitThisType;
        if (!isFunctionStatic(function))
            for (antlr4::tree::ParseTree* owner = function->parent;
                 owner != nullptr; owner = owner->parent)
            {
                if (auto* definition = RuleAs<CFlatParser::StructDefinitionContext>(owner))
                {
                    CollectFieldNames(definition, implicitThisFields);
                    implicitThisType = getDirectDeclName(definition->directDeclarator());
                    break;
                }
                if (auto* definition = RuleAs<CFlatParser::ClassDefinitionContext>(owner))
                {
                    CollectFieldNames(definition, implicitThisFields);
                    implicitThisType = getDirectDeclName(definition->directDeclarator());
                    break;
                }
            }

        bool hasPersistentStore = false;
        for (auto* assignment : candidateAssignments)
        {
            const std::string path = directPathTarget(assignment->unaryExpression());
            if (const size_t separator = path.find('.'); separator != std::string::npos)
            {
                const std::string root = path.substr(0, separator);
                if (candidateStatics.contains(root) || globalNames.contains(root)
                    || functionParameters.contains(root) || implicitThisFields.contains(root)
                    || (allowUnresolvedGlobals && !candidateLocals.contains(root)))
                {
                    hasPersistentStore = true;
                    break;
                }
                continue;
            }
            const std::string name = directIdentifier(assignment->unaryExpression());
            if (!name.empty() && (candidateStatics.contains(name) || globalNames.contains(name)
                    || implicitThisFields.contains(name)
                    || (allowUnresolvedGlobals && !candidateLocals.contains(name)
                        && !functionParameters.contains(name))))
            {
                hasPersistentStore = true;
                break;
            }
        }
        if (!hasPersistentStore) return;

        std::unordered_map<std::string, std::string> parameterTypes;
        if (parameterList != nullptr)
            for (auto* parameter : parameterList->parameterDeclaration())
                if (parameter != nullptr && parameter->declarationSpecifiers() != nullptr
                    && parameter->declarator() != nullptr
                    && parameter->declarator()->directDeclarator() != nullptr)
                {
                    const std::string name = getDirectDeclName(
                        parameter->declarator()->directDeclarator());
                    if (name.empty()) continue;
                    std::string aggregateType;
                    for (auto* spec : parameter->declarationSpecifiers()->declarationSpecifier())
                        if (spec->typeSpecifier() != nullptr)
                        {
                            PrimitiveTypeError error;
                            std::string typeName = CanonicalTypeSpecifierText(
                                spec->typeSpecifier(), nullptr, false, &error);
                            if (HasPrimitiveTypeError(error)) break;
                            typeName = compilerLLVM->ResolveQualifiedName(typeName);
                            typeName = compilerLLVM->ResolveTypeAlias(typeName);
                            if (!typeName.empty())
                                aggregateType = std::move(typeName);
                            break;
                        }
                    if (!aggregateType.empty()) parameterTypes[name] = std::move(aggregateType);
                }

        CompoundScopeTable compoundScopes;
        auto indexCompoundScopes = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr) return;
            if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(node))
            {
                CompoundScopeInfo info;
                auto* items = compound->blockItemList();
                if (items != nullptr)
                {
                    bool sawReturn = false;
                    const auto blockItems = items->blockItem();
                    for (size_t i = 0; i < blockItems.size(); ++i)
                    {
                        auto* item = blockItems[i];
                        info.ReturnBeforeItem.push_back(sawReturn);
                        info.ItemIndex.emplace(item, i);
                        auto* statement = item->statement();
                        if (statement != nullptr && statement->jumpStatement() != nullptr
                            && statement->jumpStatement()->Return() != nullptr)
                            sawReturn = true;
                        if (item->declaration() == nullptr) continue;
                        std::unordered_set<std::string> locals;
                        declaredNames(item->declaration(), locals);
                        for (const std::string& local : locals)
                            info.DeclarationItem.try_emplace(local, i);
                        auto* specs = item->declaration()->declarationSpecifiers();
                        bool isStatic = false;
                        if (specs != nullptr)
                            for (auto* spec : specs->declarationSpecifier())
                                if (auto* storage = spec->storageClassSpecifier();
                                    storage != nullptr && storage->Static() != nullptr)
                                    isStatic = true;
                        auto* list = item->declaration()->initDeclaratorList();
                        if (list != nullptr)
                            for (auto* init : list->initDeclarator())
                                if (init->declarator() != nullptr
                                    && init->declarator()->directDeclarator() != nullptr)
                                    if (std::string local = getDirectDeclName(
                                            init->declarator()->directDeclarator());
                                        !local.empty())
                                    {
                                        info.LocalDeclarator.try_emplace(local, init->getStart());
                                        if (isStatic)
                                        {
                                            info.StaticDeclarator.try_emplace(local,
                                                compilerLLVM->StaticArrayViewDeclaratorKey(
                                                    init->getStart()));
                                            if (specs != nullptr)
                                            {
                                                const std::string typeName = declaredTypeName(specs);
                                                if (!typeName.empty())
                                                    staticAggregateRoots.push_back({
                                                        compilerLLVM->StaticArrayViewDeclaratorKey(
                                                            init->getStart()),
                                                        local, typeName });
                                            }
                                        }
                                    }
                    }
                }
                compoundScopes.emplace(compound, std::move(info));
            }
            for (antlr4::tree::ParseTree* child : node->children)
                self(self, child);
        };
        indexCompoundScopes(indexCompoundScopes, function->compoundStatement());
        auto directCallHasKnownLength = [&](antlr4::tree::ParseTree* expression)
            -> std::optional<bool> {
            auto* node = expression;
            while (node != nullptr
                && RuleAs<CFlatParser::PostfixExpressionContext>(node) == nullptr)
            {
                if (node->children.size() != 1) return std::nullopt;
                node = node->children.front();
            }
            auto* call = RuleAs<CFlatParser::PostfixExpressionContext>(node);
            if (call == nullptr || call->LeftParen().size() != 1
                || call->primaryExpression() == nullptr)
                return std::nullopt;
            auto* primary = call->primaryExpression();
            std::string calleeName;
            bool methodCall = false;
            if (call->children.size() == 4 && primary->children.size() == 1
                && primary->genericIdentifier() != nullptr
                && primary->genericIdentifier()->Identifier() != nullptr
                && primary->genericIdentifier()->genericTypeParameters() == nullptr)
                calleeName = primary->genericIdentifier()->Identifier()->getText();
            else if (call->children.size() == 6 && primary->children.size() == 1
                && primary->genericIdentifier() != nullptr
                && primary->genericIdentifier()->Identifier() != nullptr
                && primary->genericIdentifier()->genericTypeParameters() == nullptr
                && TreeAs<antlr4::tree::TerminalNode>(call->children[1]) != nullptr
                && (call->children[1]->getText() == "."
                    || call->children[1]->getText() == "->")
                && RuleAs<CFlatParser::MemberNameTokenContext>(call->children[2]) != nullptr
                && call->children[3]->getText() == "(")
            {
                calleeName = call->children[2]->getText();
                methodCall = true;
            }
            else return false;

            if (calleeName.empty()) return false;
            if (!methodCall)
            {
                const LocalBinding calleeBinding = localBindingAt(function, call, calleeName,
                    functionParameters, compoundScopes);
                if (calleeBinding.Declarator != nullptr || calleeBinding.IsParameter
                    || implicitThisFields.contains(calleeName)
                    || globalNames.contains(calleeName))
                    return false;
            }
            const std::string qualifiedName = enclosingNamespaceName(function).empty()
                ? calleeName : enclosingNamespaceName(function) + "." + calleeName;
            if (!methodCall && globalNames.contains(qualifiedName))
                return false;

            const auto argumentLists = call->argumentExpressionList();
            const size_t argumentCount = argumentLists.empty() || argumentLists.front() == nullptr
                ? 0 : argumentLists.front()->argumentNamedExpression().size();
            const std::string qualifiedKey = std::format("{}#{}", qualifiedName, argumentCount);
            auto summary = knownArrayViewReturnFunctions.find(qualifiedKey);
            if (summary == knownArrayViewReturnFunctions.end())
            {
                const std::string unqualifiedKey = std::format("{}#{}", calleeName, argumentCount);
                summary = knownArrayViewReturnFunctions.find(unqualifiedKey);
            }
            return summary != knownArrayViewReturnFunctions.end() && summary->second;
        };
        std::unordered_map<antlr4::tree::ParseTree*, bool> unknownCallResults;
        auto containsUnknownLengthCall = [&](antlr4::tree::ParseTree* expression) {
            auto visitCalls = [&](auto&& self, antlr4::tree::ParseTree* node) -> bool {
                if (node == nullptr) return false;
                if (auto cached = unknownCallResults.find(node);
                    cached != unknownCallResults.end()) return cached->second;
                bool unknown = false;
                if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
                    postfix != nullptr && !postfix->LeftParen().empty())
                {
                    const auto known = directCallHasKnownLength(postfix);
                    unknown = !known.has_value() || !*known;
                }
                for (antlr4::tree::ParseTree* child : node->children)
                    unknown = self(self, child) || unknown;
                unknownCallResults.emplace(node, unknown);
                return unknown;
            };
            return visitCalls(visitCalls, expression);
        };
        auto assignmentAfterReturn = [&](CFlatParser::AssignmentExpressionContext* assignment) {
            for (antlr4::tree::ParseTree* ancestor = assignment->parent;
                 ancestor != nullptr && ancestor != function; ancestor = ancestor->parent)
                if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(ancestor))
                {
                    auto scope = compoundScopes.find(compound);
                    if (scope == compoundScopes.end()) continue;
                    const size_t item = scope->second.ItemOf(assignment);
                    if (item != SIZE_MAX && scope->second.ReturnBeforeItem[item]) return true;
                }
            return false;
        };
        std::unordered_set<const void*> unknownLocalViews;
        std::vector<std::pair<const void*, const void*>> localCopyEdges;
        auto collectLocalUnknowns = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr) return;
            if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node);
                declaration != nullptr && declaration->initDeclaratorList() != nullptr)
                for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                    if (init->initializer() != nullptr
                        && init->initializer()->assignmentExpression() != nullptr)
                    {
                        auto* expression = init->initializer()->assignmentExpression();
                        const auto knownCall = directCallHasKnownLength(expression);
                        if (containsArrayViewCast(expression)
                            || containsUnknownLengthCall(expression)
                            || (simpleIdentifierExpression(expression).empty()
                                && !containsNewArrayExpression(expression)
                                && !isDefaultOrNullExpression(expression)
                                && !knownCall.value_or(false)))
                            unknownLocalViews.insert(init->getStart());
                        const std::string sourceName =
                            simpleIdentifierExpression(expression);
                        if (!sourceName.empty())
                        {
                            const LocalBinding sourceBinding = localBindingAt(function, init,
                                sourceName, functionParameters, compoundScopes);
                            if (sourceBinding.Declarator != nullptr)
                                localCopyEdges.emplace_back(init->getStart(),
                                    sourceBinding.Declarator);
                            else if (!sourceBinding.IsParameter
                                && (globalNames.contains(sourceName)
                                    || globalNames.contains(
                                        compilerLLVM->ResolveQualifiedName(sourceName)))
                                && (unknownLengthNames.contains(sourceName)
                                    || unknownLengthNames.contains(
                                        compilerLLVM->ResolveQualifiedName(sourceName)))
                                && !isDefaultOrNullExpression(expression))
                                unknownLocalViews.insert(init->getStart());
                        }
                    }
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
                assignment != nullptr && assignment->assignmentOperator() != nullptr
                && !assignmentAfterReturn(assignment)
                && assignment->assignmentOperator()->getStart()->getType() == CFlatParser::Assign)
            {
                const std::string target = directIdentifier(assignment->unaryExpression());
                const LocalBinding targetBinding = localBindingAt(function, assignment, target,
                    functionParameters, compoundScopes);
                if (targetBinding.Declarator != nullptr)
                {
                    auto* expression = assignment->assignmentExpression();
                    const auto knownCall = directCallHasKnownLength(expression);
                    if (containsArrayViewCast(expression)
                        || containsUnknownLengthCall(expression))
                        unknownLocalViews.insert(targetBinding.Declarator);
                    else if (std::string source = simpleIdentifierExpression(expression);
                             !source.empty())
                    {
                        const LocalBinding sourceBinding = localBindingAt(function, assignment,
                            source, functionParameters, compoundScopes);
                        if (sourceBinding.Declarator != nullptr)
                            localCopyEdges.emplace_back(targetBinding.Declarator,
                                sourceBinding.Declarator);
                    }
                    else if (!containsNewArrayExpression(expression)
                        && !isDefaultOrNullExpression(expression)
                        && !knownCall.value_or(false))
                        unknownLocalViews.insert(targetBinding.Declarator);
                }
            }
            for (antlr4::tree::ParseTree* child : node->children) self(self, child);
        };
        collectLocalUnknowns(collectLocalUnknowns, function->compoundStatement());
        bool localChanged = true;
        while (localChanged)
        {
            localChanged = false;
            for (const auto& [target, source] : localCopyEdges)
                if (unknownLocalViews.contains(source))
                    localChanged = unknownLocalViews.insert(target).second || localChanged;
        }
        std::unordered_set<std::string> functionStaticNames;
        for (const auto& [_, scope] : compoundScopes)
            for (const auto& entry : scope.StaticDeclarator)
                functionStaticNames.insert(entry.first);
        std::unordered_map<const void*, std::unordered_set<std::string>> knownLocalFieldStores;
        std::unordered_map<const void*, std::unordered_set<std::string>> unknownLocalFieldStores;

        // collectCandidates gathered exactly these assignments, in the same preorder a body walk visits.
        for (auto* assignment : candidateAssignments)
        {
            {
                if (assignmentAfterReturn(assignment)) continue;
                const std::string name = directIdentifier(assignment->unaryExpression());
                const std::string path = directPathTarget(assignment->unaryExpression());
                const bool shadowed = !name.empty()
                    && shadowsAt(function, assignment, name, functionParameters,
                        implicitThisFields, compoundScopes);
                const size_t pathSeparator = path.find('.');
                const bool simpleAssign = assignment->assignmentOperator()->getStart()->getType()
                    == CFlatParser::Assign;
                const std::string fieldRoot = pathSeparator == std::string::npos
                    ? std::string() : path.substr(0, pathSeparator);
                const std::string staticDeclarator = !name.empty()
                    && functionStaticNames.contains(name)
                    ? staticBindingAt(function, assignment, name, functionParameters, compoundScopes)
                    : std::string();
                const std::string staticFieldDeclarator = !fieldRoot.empty()
                    && functionStaticNames.contains(fieldRoot)
                    ? staticBindingAt(function, assignment, fieldRoot, functionParameters,
                        compoundScopes) : std::string();
                const bool globalDirectTarget = !name.empty()
                    && (globalNames.contains(name) || allowUnresolvedGlobals)
                    && !shadowed;
                const LocalBinding fieldRootBinding = fieldRoot.empty()
                    ? LocalBinding{} : localBindingAt(function, assignment, fieldRoot,
                        functionParameters, compoundScopes);
                const bool unresolvedGlobalFieldTarget = allowUnresolvedGlobals
                    && !fieldRoot.empty() && fieldRootBinding.Declarator == nullptr
                    && !fieldRootBinding.IsParameter && implicitThisType.empty()
                    && !shadowsAt(function, assignment, fieldRoot, functionParameters,
                        implicitThisFields, compoundScopes);
                const bool globalFieldTarget = !fieldRoot.empty()
                    && (globalNames.contains(fieldRoot) || unresolvedGlobalFieldTarget)
                    && !shadowsAt(function, assignment, fieldRoot, functionParameters,
                        implicitThisFields, compoundScopes);
                const bool hasUnknownLengthCast = simpleAssign
                    && (!staticDeclarator.empty() || !staticFieldDeclarator.empty()
                        || globalDirectTarget || globalFieldTarget)
                    && containsArrayViewCast(assignment->assignmentExpression());
                const std::string sourceName = simpleIdentifierExpression(
                    assignment->assignmentExpression());
                const std::string sourcePath = simpleMemberPathExpression(
                    assignment->assignmentExpression());
                const LocalBinding sourceBinding = localBindingAt(function, assignment,
                    sourceName, functionParameters, compoundScopes);
                const bool hasUnknownLocalSource = sourceBinding.Declarator != nullptr
                    && unknownLocalViews.contains(sourceBinding.Declarator);
                const std::string qualifiedSource = sourceName.empty()
                    ? std::string() : compilerLLVM->ResolveQualifiedName(sourceName);
                const bool hasUnknownGlobalSource = !sourceBinding.IsParameter
                    && sourceBinding.Declarator == nullptr
                    && (globalNames.contains(sourceName)
                        || globalNames.contains(qualifiedSource))
                    && (unknownLengthNames.contains(sourceName)
                        || unknownLengthNames.contains(qualifiedSource));
                const bool unresolvedGlobalSource = allowUnresolvedGlobals
                    && !sourceName.empty() && sourceBinding.Declarator == nullptr
                    && !sourceBinding.IsParameter
                    && !shadowsAt(function, assignment, sourceName, functionParameters,
                        implicitThisFields, compoundScopes);
                const bool rhsNewArray = containsNewArrayExpression(
                    assignment->assignmentExpression());
                const auto knownCall = directCallHasKnownLength(
                    assignment->assignmentExpression());
                const bool sourceIsKnownIdentifier = !sourceName.empty()
                    && (sourceBinding.Declarator != nullptr || sourceBinding.IsParameter
                        || implicitThisFields.contains(sourceName)
                        || globalNames.contains(sourceName)
                        || globalNames.contains(qualifiedSource)
                        || unresolvedGlobalSource);
                bool knownLocalFieldSource = false;
                const size_t sourcePathSeparator = sourcePath.find('.');
                if (sourcePathSeparator != std::string::npos)
                {
                    const LocalBinding sourceRootBinding = localBindingAt(function, assignment,
                        sourcePath.substr(0, sourcePathSeparator), functionParameters,
                        compoundScopes);
                    if (sourceRootBinding.Declarator != nullptr)
                    {
                        const std::string sourceField = sourcePath.substr(sourcePathSeparator + 1);
                        const auto knownFields = knownLocalFieldStores.find(
                            sourceRootBinding.Declarator);
                        const auto unknownFields = unknownLocalFieldStores.find(
                            sourceRootBinding.Declarator);
                        knownLocalFieldSource = knownFields != knownLocalFieldStores.end()
                            && knownFields->second.contains(sourceField)
                            && (unknownFields == unknownLocalFieldStores.end()
                                || !unknownFields->second.contains(sourceField));
                    }
                }
                const bool hasUnknownLengthSource = simpleAssign
                    && (hasUnknownLengthCast
                        || containsUnknownLengthCall(assignment->assignmentExpression())
                        || hasUnknownLocalSource || hasUnknownGlobalSource
                        || (!sourceIsKnownIdentifier && !knownLocalFieldSource && !rhsNewArray
                            && !isDefaultOrNullExpression(
                                assignment->assignmentExpression())
                            && !knownCall.value_or(false)));
                if (simpleAssign && pathSeparator != std::string::npos
                    && staticFieldDeclarator.empty() && !globalFieldTarget)
                {
                    const LocalBinding targetRootBinding = localBindingAt(function, assignment,
                        fieldRoot, functionParameters, compoundScopes);
                    if (targetRootBinding.Declarator != nullptr)
                    {
                        const std::string targetField = path.substr(pathSeparator + 1);
                        if (hasUnknownLengthSource)
                            unknownLocalFieldStores[targetRootBinding.Declarator].insert(targetField);
                        else if (sourceIsKnownIdentifier || knownLocalFieldSource || rhsNewArray
                            || isDefaultOrNullExpression(assignment->assignmentExpression())
                            || knownCall.value_or(false))
                            knownLocalFieldStores[targetRootBinding.Declarator].insert(targetField);
                    }
                }
                if (hasUnknownLengthSource && !staticDeclarator.empty())
                    staticUnknownLengthStores.insert(staticDeclarator);
                if (hasUnknownLengthSource && !staticFieldDeclarator.empty())
                    staticUnknownLengthFieldStores[staticFieldDeclarator].insert(
                        path.substr(pathSeparator + 1));
                if (hasUnknownLengthSource && globalFieldTarget)
                    globalUnknownLengthFieldStores[fieldRoot].insert(
                        path.substr(pathSeparator + 1));
                if (hasUnknownLengthSource && pathSeparator != std::string::npos
                    && staticFieldDeclarator.empty() && !globalFieldTarget)
                {
                    const LocalBinding rootBinding = localBindingAt(function, assignment,
                        fieldRoot, functionParameters, compoundScopes);
                    std::string fieldOwnerType;
                    if (rootBinding.IsParameter)
                    {
                        if (auto parameterType = parameterTypes.find(fieldRoot);
                            parameterType != parameterTypes.end())
                            fieldOwnerType = parameterType->second;
                    }
                    else if (!implicitThisType.empty() && !globalNames.contains(fieldRoot)
                        && !shadowsAt(function, assignment, fieldRoot, functionParameters,
                            implicitThisFields, compoundScopes))
                        fieldOwnerType = implicitThisType;
                    if (!fieldOwnerType.empty())
                    {
                        unknownPersistentFieldTypes[fieldOwnerType].insert(
                            path.substr(pathSeparator + 1));
                    }
                }
                if (globalDirectTarget)
                {
                    names.insert(name);
                    const std::string qualified = compilerLLVM->ResolveQualifiedName(name);
                    names.insert(qualified);
                    if (hasUnknownLengthSource)
                    {
                        unknownLengthNames.insert(name);
                        unknownLengthNames.insert(qualified);
                    }
                    else if (!sourceName.empty()
                        && (globalNames.contains(sourceName)
                            || globalNames.contains(qualifiedSource)
                            || unresolvedGlobalSource))
                        globalStoreEdges.emplace_back(qualified, qualifiedSource);
                }
                else if (!staticDeclarator.empty()
                    && !hasUnknownLengthSource
                    && !sourceName.empty()
                    && (globalNames.contains(sourceName)
                        || globalNames.contains(qualifiedSource)
                        || unresolvedGlobalSource))
                    staticGlobalStoreEdges.emplace_back(staticDeclarator, qualifiedSource);
            }
        }
    };

    auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
        {
            scanFunction(function);
            return;
        }
        for (antlr4::tree::ParseTree* child : node->children) self(self, child);
    };
    visit(visit, tu);
    for (const auto& [globalName, type] : compilerLLVM->globalVariableTypes)
        if (auto fields = unknownPersistentFieldTypes.find(type.TypeName);
            fields != unknownPersistentFieldTypes.end())
            globalUnknownLengthFieldStores[globalName].insert(
                fields->second.begin(), fields->second.end());
    for (const auto& [globalName, typeName] : globalAggregateRoots)
        if (auto fields = unknownPersistentFieldTypes.find(typeName);
            fields != unknownPersistentFieldTypes.end())
            globalUnknownLengthFieldStores[globalName].insert(
                fields->second.begin(), fields->second.end());
    for (const StaticAggregateRoot& root : staticAggregateRoots)
        if (auto fields = unknownPersistentFieldTypes.find(root.TypeName);
            fields != unknownPersistentFieldTypes.end())
            staticUnknownLengthFieldStores[root.Declarator].insert(
                fields->second.begin(), fields->second.end());
    compilerLLVM->SetGlobalArrayViewNonInitializerStores(std::move(names));
    compilerLLVM->SetGlobalArrayViewUnknownLengthStores(std::move(unknownLengthNames));
    compilerLLVM->SetStaticArrayViewUnknownLengthStoreDeclarators(
        std::move(staticUnknownLengthStores));
    compilerLLVM->SetStaticArrayViewUnknownLengthFieldStorePaths(
        std::move(staticUnknownLengthFieldStores));
    compilerLLVM->SetGlobalArrayViewUnknownLengthFieldStorePaths(
        globalUnknownLengthFieldStores);
    compilerLLVM->AddGlobalArrayViewStoreEdges(std::move(globalStoreEdges),
        std::move(staticGlobalStoreEdges));
}

void ForwardRefScanner::SeedConstIntGlobals(CFlatParser::TranslationUnitContext* tu, bool typedefTypedOnly)
{
    if (tu == nullptr || compilerLLVM == nullptr) return;

    auto isConstIntDeclaration = [&](CFlatParser::DeclarationContext* decl,
                                      std::vector<CFlatParser::InitDeclaratorContext*>& out,
                                      std::string& declaredType) {
        out.clear();
        auto* specs = decl != nullptr ? decl->declarationSpecifiers() : nullptr;
        auto* list = decl != nullptr ? decl->initDeclaratorList() : nullptr;
        if (specs == nullptr || list == nullptr) return false;
        bool isConst = false;
        bool hasPointer = false;
        std::string typeName;
        for (auto* spec : specs->declarationSpecifier())
        {
            if (spec->typeQualifier() != nullptr && spec->typeQualifier()->getText() == "const")
                isConst = true;
            if (auto* type = spec->typeSpecifier())
            {
                if (typeName.empty())
                {
                    typeName = compilerLLVM->ResolveTypeAlias(type->getText());
                    if (typedefTypedOnly && typeName == type->getText()) return false;
                }
                hasPointer = hasPointer || spec->pointer() != nullptr || spec->arrayTypeSuffix() != nullptr;
            }
        }
        if (!isConst || hasPointer || typeName.empty()) return false;
        // An enum-typed const seeds too once its enum is registered (second seed pass).
        int constBits = 0;
        bool constUnsigned = false;
        if (!compilerLLVM->TryGetConstIntegerType(typeName, constBits, constUnsigned)
            && compilerLLVM->ResolveEnumTypeName(typeName).empty())
            return false;
        for (auto* init : list->initDeclarator()) out.push_back(init);
        declaredType = typeName;
        return true;
    };

    auto seedDeclaration = [&](CFlatParser::DeclarationContext* decl, bool& changed) {
        if (decl == nullptr) return;
        std::vector<CFlatParser::InitDeclaratorContext*> declarators;
        std::string declaredType;
        const bool constInt = isConstIntDeclaration(decl, declarators, declaredType);
        auto seedOne = [&](CFlatParser::InitDeclaratorContext* init) {
            auto* direct = init->declarator() != nullptr ? init->declarator()->directDeclarator() : nullptr;
            auto* initializer = init->initializer();
            if (direct == nullptr || direct->assignmentExpression() != nullptr || initializer == nullptr
                || initializer->assignmentExpression() == nullptr)
                return;
            const std::string bare = getDirectDeclName(direct);
            // Keyed by the qualified name ("N.K" inside namespace N), the same key the main pass
            // resolves the global under; a bare name inside N reaches it through FoldCompileTimeIdentifier.
            const std::string ns = compilerLLVM->GetCurrentNamespace();
            const std::string name = ns.empty() || bare.empty() ? bare : ns + "." + bare;
            int64_t already = 0;
            // A -D define and the platform builtins own the name; never shadow one, and never
            // re-seed a name already recorded (that is what makes the fixpoint monotone).
            if (bare.empty() || compilerLLVM->IsReservedMacroName(bare)
                || compilerLLVM->GetCompileTimeMacro(bare).value != nullptr
                || compilerLLVM->TryGetConstGlobalInt(name, already))
                return;
            // The C-typed fold converted to the declared type, exactly as the emitted initializer
            // stores it: codegen substitutes this value for every read of the global.
            auto folded = FoldCompileTimeIntWide(compilerLLVM, initializer->assignmentExpression());
            int64_t converted = 0;
            if (!folded || !compilerLLVM->TryGetScanTimeIntegerCast(declaredType, *folded, converted))
                return;
            compilerLLVM->SetConstGlobalInt(name, converted, declaredType);
            changed = true;
        };
        if (auto* list = decl->initDeclaratorList())
            for (auto* init : list->initDeclarator())
            {
                if (constInt) seedOne(init);
                // Recorded after its own fold: `const int k = k * 2;` still reads the outer k.
                auto* direct = init->declarator() != nullptr ? init->declarator()->directDeclarator() : nullptr;
                const std::string ns = compilerLLVM->GetCurrentNamespace();
                if (direct != nullptr && !ns.empty() && direct->LeftParen() == nullptr)
                    compilerLLVM->RecordNamespaceGlobalSite(ns + "." + getDirectDeclName(direct), init);
            }

        auto* specs = decl->declarationSpecifiers();
        auto* initList = decl->initDeclaratorList();
        auto* lastSpec = specs != nullptr
            ? LastDeclarationTypeSpecifier(specs->declarationSpecifier()) : nullptr;
        if (specs == nullptr || initList == nullptr || lastSpec == nullptr
            || lastSpec->typeSpecifier() == nullptr)
            return;

        auto* dimSpec = ArrayDimsOf(lastSpec);
        auto directDims = dimSpec != nullptr ? dimSpec->assignmentExpression()
            : std::vector<CFlatParser::AssignmentExpressionContext*>();
        std::string baseName = CanonicalTypeSpecifierText(lastSpec->typeSpecifier());
        baseName = compilerLLVM->ResolveQualifiedName(baseName);
        std::string aliasBase = compilerLLVM->ResolveTypeAlias(baseName);
        std::vector<uint64_t> aliasDims;
        PeelAliasArrayDims(aliasBase, aliasDims);

        LLVMBackend::TypeAndValue value{ .TypeName = aliasBase };
        value.IsUnique = HasSoftDeclarationSpecifier(specs, "unique");
        for (auto* spec : specs->declarationSpecifier())
        {
            if (spec->pointer() != nullptr) value.Pointer = true;
            if (spec->Question() != nullptr)
            {
                value.IsNullable = true;
                value.Pointer = true;
            }
        }
        bool fixedArray = !directDims.empty() || !aliasDims.empty();
        std::vector<uint64_t> extents;
        if (dimSpec != nullptr && directDims.empty())
        {
            value.IsArrayView = true;
            value.Pointer = true;
        }
        else if (!directDims.empty())
        {
            for (auto* dimension : directDims)
            {
                auto folded = FoldCompileTimeIntWide(compilerLLVM, dimension);
                if (!folded || *folded <= 0)
                {
                    fixedArray = false;
                    break;
                }
                extents.push_back(static_cast<uint64_t>(*folded));
            }
            if (fixedArray && !extents.empty())
            {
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
        if (!fixedArray && value.ConstArraySize == 0 && value.AliasArraySize == 0)
            value.TypeName = baseName;
        for (auto* init : initList->initDeclarator())
        {
            auto* declarator = init->declarator();
            auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
            if (direct == nullptr || direct->LeftParen() != nullptr) continue;
            const std::string name = getDirectDeclName(direct);
            if (name.empty()) continue;
            std::vector<std::string> inProgress;
            if (!value.Pointer && compilerLLVM->IsDataStructure(baseName)
                && !compilerLLVM->ScannedAggregateLayout(baseName, inProgress))
                continue;
            const std::string ns = compilerLLVM->GetCurrentNamespace();
            const std::string key = ns.empty() ? name : ns + "." + name;
            compilerLLVM->SetScanTimeGlobalVariableType(key, value);
        }
    };

    // Namespace bodies are walked with their scope active and seed under the qualified name, so two
    // namespaces declaring the same spelling never collide and the main pass's qualified global agrees.
    auto seedExternals = [&](auto&& self, const auto& externals, bool& changed) -> void {
        for (auto* ext : externals)
        {
            if (ext == nullptr) continue;
            if (auto* nsDef = ext->namespaceDefinition())
            {
                LLVMBackend::NamespaceScope nsScope(
                    compilerLLVM, NestedNamespaceName(compilerLLVM->GetCurrentNamespace(), nsDef));
                self(self, nsDef->externalDeclaration(), changed);
            }
            else
                seedDeclaration(ext->declaration(), changed);
        }
    };
    for (int round = 0; round < 4; round++)
    {
        bool changed = false;
        seedExternals(seedExternals, tu->externalDeclaration(), changed);
        if (!changed) break;
    }
}

void ForwardRefScanner::SeedConstFloatingGlobals(CFlatParser::TranslationUnitContext* tu)
{
    if (tu == nullptr || compilerLLVM == nullptr) return;

    for (auto* ext : tu->externalDeclaration())
    {
        auto* decl = ext != nullptr ? ext->declaration() : nullptr;
        auto* specs = decl != nullptr ? decl->declarationSpecifiers() : nullptr;
        auto* list = decl != nullptr ? decl->initDeclaratorList() : nullptr;
        if (specs == nullptr || list == nullptr) continue;
        bool isConst = false;
        bool hasPointer = false;
        std::string typeName;
        for (auto* spec : specs->declarationSpecifier())
        {
            if (spec->typeQualifier() != nullptr && spec->typeQualifier()->getText() == "const")
                isConst = true;
            if (auto* type = spec->typeSpecifier())
            {
                if (typeName.empty()) typeName = compilerLLVM->ResolveTypeAlias(type->getText());
                hasPointer = hasPointer || spec->pointer() != nullptr || spec->arrayTypeSuffix() != nullptr;
            }
        }
        LLVMBackend::TypeAndValue tv{ .TypeName = typeName };
        if (!isConst || hasPointer || typeName.empty() || tv.IsFloatingPoint() < 0) continue;
        for (auto* init : list->initDeclarator())
        {
            auto* direct = init->declarator() != nullptr ? init->declarator()->directDeclarator() : nullptr;
            if (direct == nullptr || direct->assignmentExpression() != nullptr) continue;
            std::string name = getDirectDeclName(direct);
            if (name.empty() || compilerLLVM->IsReservedMacroName(name)
                || compilerLLVM->GetCompileTimeMacro(name).value != nullptr)
                continue;
            compilerLLVM->SetConstGlobalFP(name);
        }
    }
}

void ForwardRefScanner::ValidateIsolatedIntegralPointerCasts(antlr4::tree::ParseTree* tree)
{
    if (!compilerLLVM->IsIsolated() || compilerLLVM->currentSourceIsCore_
        || compilerLLVM->IsIsolatedCoreSource() || tree == nullptr)
        return;
    std::unordered_set<std::string> integralNames;
    auto collectIntegralNames = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (auto* declaration = RuleAs<CFlatParser::DeclarationContext>(node))
        {
            auto* specs = declaration->declarationSpecifiers();
            std::string typeName;
            bool pointer = false;
            if (specs)
                for (auto* spec : specs->declarationSpecifier())
                {
                    if (auto* type = spec->typeSpecifier(); type && typeName.empty())
                        typeName = compilerLLVM->ResolveTypeAlias(type->getText());
                    pointer = pointer || spec->pointer() != nullptr || spec->arrayTypeSuffix() != nullptr;
                }
            LLVMBackend::TypeAndValue type{ .TypeName = typeName, .Pointer = pointer };
            if (!pointer && (type.IsInteger() != -1 || type.IsUnsignedInteger() != -1
                             || type.TypeName == "bool"))
                if (auto* list = declaration->initDeclaratorList())
                    for (auto* init : list->initDeclarator())
                        if (init->declarator())
                            integralNames.insert(getDirectDeclName(init->declarator()->directDeclarator()));
        }
        if (auto* parameter = RuleAs<CFlatParser::ParameterDeclarationContext>(node))
        {
            auto* specs = parameter->declarationSpecifiers();
            std::string typeName;
            bool pointer = false;
            if (specs)
                for (auto* spec : specs->declarationSpecifier())
                {
                    if (auto* type = spec->typeSpecifier(); type && typeName.empty())
                        typeName = compilerLLVM->ResolveTypeAlias(type->getText());
                    pointer = pointer || spec->pointer() != nullptr || spec->arrayTypeSuffix() != nullptr;
                }
            LLVMBackend::TypeAndValue type{ .TypeName = typeName, .Pointer = pointer };
            if (!pointer && (type.IsInteger() != -1 || type.IsUnsignedInteger() != -1
                             || type.TypeName == "bool") && parameter->declarator())
                integralNames.insert(getDirectDeclName(parameter->declarator()->directDeclarator()));
        }
        for (auto* child : node->children)
            self(self, child);
    };
    collectIntegralNames(collectIntegralNames, tree);
    auto validateCasts = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node))
        {
        auto* castTypeName = cast->castTypeName();
        auto* targetDecl = castTypeName ? castTypeName->abstractDeclarator() : nullptr;
        bool targetPointer = targetDecl != nullptr
            && (targetDecl->pointer() != nullptr || targetDecl->arrayTypeSuffix() != nullptr);
        bool sourceIntegral = cast->castExpression() != nullptr
            && ScannerFoldIfConst(cast->castExpression()).has_value();
        if (!sourceIntegral && cast->castExpression() != nullptr)
            if (auto* sourceCast = RuleAs<CFlatParser::CastExpressionContext>(cast->castExpression());
                sourceCast != nullptr && sourceCast->castTypeName() != nullptr)
            {
                LLVMBackend::TypeAndValue source;
                ConstTypeSyntax sourceShape;
                if (ResolveConstCastTypeSyntax(compilerLLVM, sourceCast->castTypeName(), sourceShape,
                        &scanTypeSubstitutions_,
                        [this](auto* entry) { return ResolveForwardTypeArg(entry); },
                        [this](auto* member) { return ResolveMemberTypeSpecifier(member); },
                        [this](auto* tuple) {
                            return ResolveTupleTypeSpecifier(tuple);
                        }))
                {
                    source.TypeName = sourceShape.TypeName;
                    source.Pointer = sourceShape.PointerDepth > 0;
                    source.ElemPointer = sourceShape.PointerDepth >= 2;
                    source.PointerDepth = sourceShape.PointerDepth;
                }
                sourceIntegral = source.IsInteger() != -1 || source.IsUnsignedInteger() != -1
                    || source.TypeName == "bool";
            }
        if (!sourceIntegral && cast->castExpression() != nullptr)
            sourceIntegral = integralNames.count(BareSourceText(cast->castExpression())) != 0;
        if (targetPointer && sourceIntegral)
        {
            compilerLLVM->SetSourceLocation(cast->getStart()->getLine(),
                                             cast->getStart()->getCharPositionInLine());
            compilerLLVM->LogError("policy-restricted-language: integer-to-pointer casts are not allowed "
                                   "in isolated mode (policy '" + compilerLLVM->GetIsolatedPolicy()->path + "')");
        }
        }
        for (auto* child : node->children)
            self(self, child);
    };
    validateCasts(validateCasts, tree);
}

// A value declared inside a generic (local, parameter, lambda parameter, case or loop variable, field,
// method) whose name is a VALUE parameter of an enclosing generic is refused, as C++ refuses it: generic
// values are compile-time macros that identifier lookup tries first, so the declaration would be ignored.
// A field or method is refused only where its aggregate also reads the bare name: `f.K` works. Type parameters and
// types of that name are found in type position and stay legal. Walks uninstantiated templates too.
void ForwardRefScanner::ValidateGenericParameterHiding(antlr4::tree::ParseTree* tree)
{
    if (tree == nullptr) return;
    std::vector<std::string> active;
    auto pushValueParams = [&](CFlatParser::GenericTypeParametersContext* params) {
        if (params == nullptr || params->typeParameterList() == nullptr) return;
        for (auto* entry : params->typeParameterList()->typeParameterEntry())
            if (auto* value = entry->valueParameterDeclaration(); value != nullptr && value->Identifier() != nullptr)
                active.push_back(value->Identifier()->getText());
    };
    // The aggregate a declaration is a member of; nullptr for a local. An unnamed aggregate member is
    // transparent: its fields belong to the aggregate around it.
    auto memberOwner = [](antlr4::tree::ParseTree* site) -> antlr4::ParserRuleContext* {
        for (auto* node = site->parent; node != nullptr; node = node->parent)
        {
            if (RuleAs<CFlatParser::CompoundStatementContext>(node)) return nullptr;
            if (auto* sd = RuleAs<CFlatParser::StructDefinitionContext>(node)) return sd;
            if (auto* cd = RuleAs<CFlatParser::ClassDefinitionContext>(node)) return cd;
            if (auto* nested = RuleAs<CFlatParser::NestedAggregateFieldContext>(node)) return nested;
            if (auto* inner = RuleAs<CFlatParser::AnonymousAggregateMemberContext>(node);
                inner != nullptr && inner->directDeclarator() != nullptr)
                return inner;
        }
        return nullptr;
    };
    auto rebinds = [](CFlatParser::GenericTypeParametersContext* params, const std::string& name) {
        if (params == nullptr || params->typeParameterList() == nullptr) return false;
        for (auto* entry : params->typeParameterList()->typeParameterEntry())
        {
            auto* value = entry->valueParameterDeclaration();
            if (value != nullptr ? value->Identifier() != nullptr && value->Identifier()->getText() == name
                                 : entry->typeSpecifier() != nullptr && entry->typeSpecifier()->getText() == name)
                return true;
        }
        return false;
    };
    // A bare read of `name` in a body or member initializer below node, outside `own` (the member itself),
    // nested types and generic methods that declare the name again.
    auto readBare = [&](auto&& self, antlr4::tree::ParseTree* node, antlr4::tree::ParseTree* own,
                        const std::string& name, bool inCode) -> bool {
        for (auto* child : node->children)
        {
            if (child == own || RuleAs<CFlatParser::StructDefinitionContext>(child) != nullptr
                || RuleAs<CFlatParser::ClassDefinitionContext>(child) != nullptr
                || RuleAs<CFlatParser::NestedAggregateFieldContext>(child) != nullptr)
                continue;
            if (auto* inner = RuleAs<CFlatParser::AnonymousAggregateMemberContext>(child);
                inner != nullptr && inner->directDeclarator() != nullptr)
                continue;
            if (auto* fn = RuleAs<CFlatParser::FunctionDefinitionContext>(child);
                fn != nullptr && rebinds(fn->genericTypeParameters(), name))
                continue;
            const bool code = inCode || RuleAs<CFlatParser::CompoundStatementContext>(child) != nullptr
                || RuleAs<CFlatParser::InitializerContext>(child) != nullptr
                || RuleAs<CFlatParser::ArgumentExpressionListContext>(child) != nullptr; // base constructor call
            if (code && RuleAs<CFlatParser::PrimaryExpressionContext>(child) != nullptr && child->getText() == name)
                return true;
            // `(K) + 1` parses as a cast to a type K; a value parameter there is a read.
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(child);
                code && cast != nullptr && cast->castTypeName() != nullptr && cast->castTypeName()->getText() == name)
                return true;
            if (self(self, child, own, name, code)) return true;
        }
        return false;
    };
    auto isActive = [&](const std::string& name) {
        return !name.empty() && std::find(active.begin(), active.end(), name) != active.end();
    };
    auto checkBinder = [&](antlr4::ParserRuleContext* site, const std::string& name) {
        if (!isActive(name)) return;
        MainListener::LogErrorContext(compilerLLVM, site, compilerLLVM->LocalizeMessage(
            "'{}' hides the generic parameter '{}'; use another name", { name, name }),
            compilerLLVM->GetSourceFilePath());
    };
    // A member is reachable as `obj.K`, so it is refused only where its aggregate also reads the bare name.
    // `own` is the subtree of the member's own declaration.
    auto checkMember = [&](antlr4::ParserRuleContext* site, antlr4::ParserRuleContext* own, const std::string& name) {
        if (!isActive(name)) return;
        auto* owner = memberOwner(own);
        if (owner == nullptr || readBare(readBare, owner, own, name, false)) checkBinder(site, name);
    };
    auto isConstructor = [&](CFlatParser::FunctionDefinitionContext* fn, const std::string& name) {
        auto* owner = memberOwner(fn);
        auto* sd = RuleAs<CFlatParser::StructDefinitionContext>(owner);
        auto* cd = RuleAs<CFlatParser::ClassDefinitionContext>(owner);
        auto* declared = sd != nullptr ? sd->directDeclarator() : cd != nullptr ? cd->directDeclarator() : nullptr;
        return declared != nullptr && getDirectDeclName(declared) == name;
    };
    auto checkDeclarators = [&](CFlatParser::InitDeclaratorListContext* list) {
        if (list == nullptr) return;
        for (auto* init : list->initDeclarator())
            if (init->declarator() != nullptr)
                checkMember(init->declarator(), init, getDirectDeclName(init->declarator()->directDeclarator()));
    };
    auto walk = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        const size_t mark = active.size();
        if (auto* fn = RuleAs<CFlatParser::FunctionDefinitionContext>(node))
        {
            const std::string name = fn->directDeclarator() != nullptr ? getDirectDeclName(fn->directDeclarator()) : "";
            if (isActive(name) && !isConstructor(fn, name)) checkMember(fn, fn, name);
            pushValueParams(fn->genericTypeParameters());
        }
        else if (auto* sd = RuleAs<CFlatParser::StructDefinitionContext>(node))
            pushValueParams(sd->genericTypeParameters());
        else if (auto* cd = RuleAs<CFlatParser::ClassDefinitionContext>(node))
            pushValueParams(cd->genericTypeParameters());
        else if (auto* nested = RuleAs<CFlatParser::NestedAggregateFieldContext>(node))
        {
            if (auto* field = nested->directDeclarator(1))
                checkMember(field, nested, getDirectDeclName(field));
        }
        else if (auto* inner = RuleAs<CFlatParser::AnonymousAggregateMemberContext>(node))
        {
            if (inner->directDeclarator() != nullptr)
                checkMember(inner->directDeclarator(), inner, getDirectDeclName(inner->directDeclarator()));
        }
        else if (auto* param = RuleAs<CFlatParser::ParameterDeclarationContext>(node))
        {
            if (param->declarator() != nullptr)
                checkBinder(param, getDirectDeclName(param->declarator()->directDeclarator()));
        }
        else if (auto* lambdaParam = RuleAs<CFlatParser::LambdaParamContext>(node))
        {
            if (lambdaParam->Identifier() != nullptr)
                checkBinder(lambdaParam, lambdaParam->Identifier()->getText());
        }
        else if (auto* arm = RuleAs<CFlatParser::LabeledStatementContext>(node))
        {
            if (arm->typeSpecifier() != nullptr && arm->Identifier() != nullptr)
                checkBinder(arm, arm->Identifier()->getText());
        }
        else if (auto* loop = RuleAs<CFlatParser::IterationStatementContext>(node))
        {
            if (loop->In() != nullptr && loop->Identifier() != nullptr)
                checkBinder(loop, loop->Identifier()->getText());
        }
        else if (auto* forDecl = RuleAs<CFlatParser::ForDeclarationContext>(node))
            checkDeclarators(forDecl->initDeclaratorList());
        else if (auto* decl = RuleAs<CFlatParser::DeclarationContext>(node))
            checkDeclarators(decl->initDeclaratorList());
        else if (auto* destr = RuleAs<CFlatParser::DestructuringDeclarationContext>(node))
        {
            for (auto* entry : destr->destructuringEntry())
                if ((entry->declarationSpecifiers() != nullptr || destr->Auto() != nullptr)
                    && entry->Identifier() != nullptr)
                    checkBinder(destr, entry->Identifier()->getText());
        }
        for (auto* child : node->children) self(self, child);
        active.resize(mark);
    };
    walk(walk, tree);
}

void ForwardRefScanner::PreRegisterRenameAliases(antlr4::RuleContext* ctx) {
        for (auto* child : ctx->children)
        {
            auto* ruleCtx = TreeAs<antlr4::RuleContext>(child);
            if (ruleCtx == nullptr) continue;
            switch (ruleCtx->getRuleIndex())
            {
            case CFlatParser::RuleUsingDeclaration:
            {
                auto* usingDecl = static_cast<CFlatParser::UsingDeclarationContext*>(ruleCtx);
                if (usingDecl->Identifier() != nullptr && usingDecl->typeSpecifier() != nullptr
                    && usingDecl->typeSpecifier()->functionPointerSpecifier() == nullptr
                    && usingDecl->pointer() == nullptr && usingDecl->arrayTypeSuffix() == nullptr)
                {
                    std::string targetBase;
                    if (GenericSpecOf(usingDecl->typeSpecifier(), targetBase) == nullptr)
                    {
                        PrimitiveTypeError targetError;
                        targetBase = CanonicalTypeSpecifierText(usingDecl->typeSpecifier(),
                            usingDecl->multiWordTypeSuffix(), false, &targetError);
                        if (!HasPrimitiveTypeError(targetError))
                        {
                            targetBase = compilerLLVM->ResolveGenericBaseAlias(
                                compilerLLVM->ResolveTypeAlias(
                                    compilerLLVM->ResolveQualifiedName(targetBase)));
                            const bool namesType = compilerLLVM->IsInterfaceType(targetBase)
                                || compilerLLVM->GetDataStructureType(targetBase) != nullptr
                                || LLVMBackend::IsPrimitiveTypeName(targetBase)
                                || compilerLLVM->IsWinrtFullName(targetBase);
                            if (!namesType)
                            {
                                compilerLLVM->RegisterNamespaceAlias(
                                    usingDecl->Identifier()->getText(), targetBase);
                                break;
                            }
                        }
                    }
                }
                RegisterRenameAlias(usingDecl);
                break;
            }
            case CFlatParser::RuleExternalDeclaration:
                PreRegisterRenameAliases(ruleCtx);
                break;
            case CFlatParser::RuleNamespaceDefinition:
            {
                auto* nsCtx = static_cast<CFlatParser::NamespaceDefinitionContext*>(ruleCtx);
                LLVMBackend::NamespaceScope nsScope(
                    compilerLLVM, NestedNamespaceName(compilerLLVM->GetCurrentNamespace(), nsCtx));
                PreRegisterRenameAliases(ruleCtx);
                break;
            }
            case CFlatParser::RuleIfConstDeclaration:
                PreRegisterConditionalAliases(static_cast<CFlatParser::IfConstDeclarationContext*>(ruleCtx));
                break;
            default:
                break;
            }
        }
    }

void ForwardRefScanner::PreRegisterConditionalAliases(CFlatParser::IfConstDeclarationContext* ctx)
{
        int decision = ScannerDecideIfConst(ctx->expression());
        if (auto recorded = compilerLLVM->GetSourceOrderedIfConstDecision(ctx)) decision = *recorded;
        auto blocks = ctx->ifConstBlock();
        if (blocks.empty() || decision < 0) return;
        if (decision == 0 && ctx->ifConstDeclaration() != nullptr)
        {
            PreRegisterConditionalAliases(ctx->ifConstDeclaration());
            return;
        }
        const size_t index = decision != 0 ? 0 : 1;
        if (index >= blocks.size()) return;
        for (auto* ext : blocks[index]->externalDeclaration())
        {
            if (auto* usingDecl = ext->usingDeclaration())
                ScanUsingDeclaration(usingDecl);
            else if (auto* nested = ext->ifConstDeclaration())
                PreRegisterConditionalAliases(nested);
            else if (auto* ns = ext->namespaceDefinition())
            {
                LLVMBackend::NamespaceScope scope(compilerLLVM,
                    NestedNamespaceName(compilerLLVM->GetCurrentNamespace(), ns));
                PreRegisterRenameAliases(ns);
            }
        }
}

LLVM_ATTRIBUTE_NOINLINE static void ResolveDefaultedCxxAliasTypeArgumentForScan(
    LLVMBackend* compiler, std::string& typeName)
{
    if (compiler == nullptr) return;
    std::string resolvedType;
    std::string error;
    if (compiler->TryResolveDefaultedCxxGenericBaseAlias(typeName, resolvedType, error))
        typeName = std::move(resolvedType);
}

std::string ForwardRefScanner::ResolveForwardTypeArg(CFlatParser::TypeParameterEntryContext* entry) {
        if (entry->shiftExpression() != nullptr && entry->typeSpecifier() == nullptr)
        {
            // The scan has no frames: a const local in the operand (`G<J + 0>`) resolves lexically.
            const LexicalConstTypeParser parseType =
                [this](CFlatParser::DeclarationSpecifiersContext* d) -> LLVMBackend::TypeAndValue {
                    return ParseDeclarationSpecifiers(d);
                };
            LexicalConstParserScope lexicalScope(&parseType);
            auto folded = FoldCompileTimeValueArgSpelling(Compiler(entry), entry->shiftExpression(), /*fromScanner*/ true);
            if (!folded)
                return "0";
            return *folded;
        }
        bool isUnique = TypeArgHasUnique(entry);
        bool isAlias = TypeArgHasAlias(entry);
        auto* typeSpec = entry->typeSpecifier();
        const bool forceRootType = IsGlobalScopeQualifiedType(typeSpec);
        if (typeSpec != nullptr && typeSpec->rootQualifiedTypeName() != nullptr
            && !forceRootType)
            Compiler(entry)->LogError("'::' is not a CFlat name separator; spell a namespace "
                "or C++ name with '.', e.g. 'std.vector<int>'");
        std::string resolved;
        std::string innerBase;
        // The scan mangles a nested generic base itself, so its name is not yet in any type
        // registry - but the main pass HAS registered it by the time it resolves the same arg.
        bool baseIsGenericInstantiation = false;
        // Mirror of the main pass: the pointee const an argument carries keys its instantiation.
        int argConstDepth = 0;
        if (typeSpec != nullptr && typeSpec->typeName() != nullptr)
        {
            ConstTypeSyntax shape;
            if (ResolveConstTypeSpecifierSyntax(Compiler(entry), typeSpec, shape,
                    &scanTypeSubstitutions_,
                    [this](auto* innerEntry) { return ResolveForwardTypeArg(innerEntry); },
                    [this](auto* member) { return ResolveMemberTypeSpecifier(member); },
                    [this](auto* tuple) {
                        return ResolveTupleTypeSpecifier(tuple);
                    }))
            {
                resolved = shape.TypeName + std::string(shape.PointerDepth, '*');
                argConstDepth = shape.PointerDepth + 1;
            }
        }
        else if (typeSpec != nullptr && typeSpec->tupleTypeSpecifier() != nullptr)
        {
            resolved = ResolveTupleTypeSpecifier(typeSpec->tupleTypeSpecifier());
        }
        else if (auto* innerParams = GenericSpecOf(typeSpec, innerBase))
        {
            baseIsGenericInstantiation = true;
            const std::string spelledInnerBase = innerBase;
            std::vector<std::string> innerArgs;
            for (auto* innerEntry : innerParams->typeParameterList()->typeParameterEntry())
                innerArgs.push_back(ResolveForwardTypeArg(innerEntry));
            NonGenericRefusal innerRefusal = NonGenericRefusal::None;
            innerBase = ResolveGenericTemplateSpellingAtUse(
                Compiler(entry), spelledInnerBase, innerArgs, entry, spelledInnerBase, false, &innerRefusal);
            if (innerBase.empty() && innerRefusal == NonGenericRefusal::EnclosingNamespace)
                Compiler(entry)->LogError(std::format("'{}' is not a generic type", spelledInnerBase));
            Compiler(entry)->CompleteCxxTemplateTypeArgs(innerBase, innerArgs);
            resolved = MangleGenericInstance(*Compiler(entry), innerBase, innerArgs);
            // Mirror of the main pass's ResolveTypeArgEntry: register a nested foreign C++
            // specialization BEFORE the outer name is requested around it, so the outer request
            // carries the inner's owning group (<memory> for std.shared_ptr) as a dependency.
            {
                std::string cxxError;
                Compiler(entry)->TryRequestCxxType(innerBase, innerArgs, resolved, cxxError);
            }
        }
        else if (typeSpec && typeSpec->functionPointerSpecifier())
        {
            // Closure type as a generic argument (gap a): encode to a symbol-safe name so the
            // shell name (e.g. list$fatfn$.1$int$int) matches the main pass.
            resolved = EncodeClosureScanner(typeSpec->functionPointerSpecifier());
        }
        else if (entry->functionTypeArgument())
        {
            resolved = EncodePlainFunctionTypeScanner(entry->functionTypeArgument());
        }
        else
        {
            // Same namespace walk as the main pass's ResolveTypeArgEntry (no active substitutions
            // during the scan), so a bare 'Item' inside 'namespace A' names A.Item in both passes.
            if (auto* staticSpelling = CxxStaticMemberArgSpelling(typeSpec))
            {
                const auto staticMember = ResolveCxxStaticMemberPath(Compiler(entry), staticSpelling);
                if (staticMember.Found)
                    return staticMember.Accessible && staticMember.IsIntegerConstant
                        ? std::to_string(staticMember.Value) : "0";
            }
            resolved = typeSpec != nullptr && typeSpec->memberTypeSpecifier() != nullptr
                ? ResolveMemberTypeSpecifier(typeSpec->memberTypeSpecifier())
                : forceRootType ? RootQualifiedTypeSpelling(typeSpec)
                    : Compiler(entry)->ResolveTypeArgBaseName(CanonicalTemplateTypeArgument(entry));
            if (!forceRootType && IsUnparameterizedNamedTypeSpecifier(typeSpec)
                && scanTypeSubstitutions_.find(resolved) == scanTypeSubstitutions_.end())
            {
                auto* compiler = Compiler(entry);
                const auto aggregateScopes = EnclosingAggregateNamesFromContext(compiler, typeSpec);
                const std::string contextual = ResolveContextualTypeName(compiler,
                    typeSpec->getText(), resolved, typeSpec, aggregateScopes,
                    NamespaceNameFromContext(compiler, typeSpec));
                if (!contextual.empty()) resolved = contextual;
            }
            bool substituted = false;
            auto subst = scanTypeSubstitutions_.find(resolved);
            if (subst == scanTypeSubstitutions_.end())
            {
                if (const uint32_t aliasMask = Compiler(entry)->ResolveTypeAliasConstMask(resolved);
                    aliasMask != 0)
                    argConstDepth = std::popcount(aliasMask);
                resolved = Compiler(entry)->ResolveQualifiedName(resolved, forceRootType);
                resolved = Compiler(entry)->ResolveTypeAlias(resolved);
                subst = scanTypeSubstitutions_.find(resolved);
            }
            if (subst != scanTypeSubstitutions_.end())
            {
                resolved = subst->second;
                substituted = true;
            }
            else
            {
                if (const uint32_t aliasMask = Compiler(entry)->ResolveTypeAliasConstMask(resolved);
                    aliasMask != 0)
                    argConstDepth = std::popcount(aliasMask);
                if (Compiler(entry)->IsGenericBaseAlias(resolved))
                    ResolveDefaultedCxxAliasTypeArgumentForScan(Compiler(entry), resolved);
            }
            // Namespace enums are collected before this scan but their backing types are not
            // registered until ScanExternalDeclaration. Local enum arguments are deferred.
            if (!substituted)
                ResolveEnumTypeArgumentBase(resolved, [this, entry](const std::string& base) {
                    if (std::string enumKey = Compiler(entry)->ResolveEnumTypeName(base);
                        !enumKey.empty())
                        return enumKey;
                    return Compiler(entry)->FirstVisibleScopedKey(
                        base, [compiler = Compiler(entry)](const std::string& candidate) {
                            return compiler->gts.scannedNonLocalEnumNames.count(candidate) != 0;
                        }, ScopedLookupOptions{ .ResolveFirstComponentAlias = false });
                });
            if (entry->pointer() == nullptr && entry->arrayTypeSuffix() == nullptr
                && entry->Identifier() == nullptr && typeSpec != nullptr
                && ((typeSpec->genericIdentifier() != nullptr
                     && typeSpec->genericIdentifier()->genericTypeParameters() == nullptr)
                    || (typeSpec->qualifiedGenericIdentifier() != nullptr
                        && typeSpec->qualifiedGenericIdentifier()->genericTypeParameters() == nullptr)
                    || forceRootType))
            {
                // A plain imported C++ class used directly as a generic argument (for example
                // std.string in list<std.string>) must be materialized during the scan too.
                if (resolved.find('.') != std::string::npos)
                {
                    std::string cxxError;
                    Compiler(entry)->TryRequestCxxType(resolved, {}, resolved, cxxError);
                }
                if (Compiler(entry)->IsTypeArgTypeKey(resolved)
                    || Compiler(entry)->IsKnownTypeName(resolved))
                    ;
                else
                {
                    // The scan has no frames: a name resolves lexically (a local const shadows a global).
                    const LexicalConstTypeParser parseType =
                        [this](CFlatParser::DeclarationSpecifiersContext* d) -> LLVMBackend::TypeAndValue {
                            return ParseDeclarationSpecifiers(d);
                        };
                    LexicalConstParserScope lexicalScope(&parseType);
                    if (auto folded = FoldCompileTimeValueArgSpelling(Compiler(entry), typeSpec->genericIdentifier(), /*fromScanner*/ true))
                        return *folded;
                    if (auto folded = FoldQualifiedValueArgSpelling(Compiler(entry),
                            typeSpec->qualifiedGenericIdentifier(), /*fromScanner*/ true))
                        return *folded;
                }
            }
            // A function-type alias resolves to the SAME encoded closure name as the direct
            // spelling, exactly as the main pass does. A unique-qualified closure is left in its
            // ordinary encoded form; the main pass owns the diagnostic and never sees a legacy
            // qualifier spelling.
            if (!IsArrayViewArg(entry))
                if (auto* fit = Compiler(entry)->FindFunctionTypeAlias(resolved); fit != nullptr)
                {
                    return entry->pointer() != nullptr
                        ? MainListener::EncodeClosureFromSig(Compiler(entry), *fit) + "*"
                        : MainListener::EncodeClosureFromSig(Compiler(entry), *fit);
                }
        }
        // `T[]` array-view arg encodes as a "[]" suffix (mirrors "*" for a pointer); the bad
        // bracket forms are rejected in the main pass, so the forward scan just names them.
        // Stars are COUNTED here, exactly as the main pass counts them: a shell named Box$.p$C
        // for a Box<C**> use would not match the instantiation the codegen pass builds.
        // A POINTER alias folds here exactly as it does in the main pass's ResolveTypeArgEntry,
        // or the shell name (V$IP) would not be the instantiated one (V$.p$int).
        int aliasStars = PointerDepthOf(entry->pointer());
        FoldPointerAliasArg(Compiler(entry), resolved, aliasStars);
        std::string uniqueArgBase = resolved;
        int uniqueArgStars = 0;
        bool uniqueArgView = false;
        // A view carries its ELEMENT's stars, exactly as the main pass encodes them: the shell
        // for `Box<int*[]>` must not be the `Box<int[]>` (or `Box<int*>`) one.
        if (IsArrayViewArg(entry))
        {
            uniqueArgView = true;
            resolved += std::string(aliasStars, '*') + "[]";
        }
        else if (aliasStars > 0)
        {
            uniqueArgStars = aliasStars;
            resolved += std::string(uniqueArgStars, '*');
        }
        // Carry the `alias` qualifier into the mangled/instantiation string. Valid `unique`
        // arguments become a real unique<X> instantiation; reject the remaining forms in the
        // main pass before any legacy marker is produced.
        if (isUnique)
        {
            // Mirror of the MainListener rewrite: a `unique` type ARGUMENT names core unique<X>.
            if (CanDesugarUniqueTypeArg(compilerLLVM, uniqueArgBase, uniqueArgStars > 0,
                                        uniqueArgStars, uniqueArgView, baseIsGenericInstantiation))
            {
                std::string cxxUniqueError;
                std::string cxxUniqueType = uniqueArgStars == 1 && !uniqueArgView
                    ? compilerLLVM->CxxUniquePtrForUniqueKeyword(uniqueArgBase, cxxUniqueError)
                    : std::string();
                if (!cxxUniqueType.empty()) return cxxUniqueType;
                return MangleGenericInstance(*compilerLLVM, "unique", { uniqueArgBase });
            }
            // The forward scan must not emit a diagnostic here: expect_error matching and
            // localization are owned by the codegen pass. Returning the ordinary resolved
            // spelling keeps this reject path out of the retired prefix/token scheme.
            return resolved;
        }
        else if (isAlias)
            resolved = std::string(kAliasQualifierPrefix) + resolved;
        // Mirror of the main pass: a view of const non-pointer elements keys as `(const E)[]`.
        if (argConstDepth > 0 && uniqueArgView)
        {
            if (resolved.ends_with("[]") && !resolved.ends_with("*[]"))
                resolved = JoinConstTypeArgument(resolved, 1);
        }
        else if (argConstDepth > 0)
        {
            int totalStars = 0;
            while (totalStars < static_cast<int>(resolved.size())
                   && resolved[resolved.size() - 1 - totalStars] == '*')
                ++totalStars;
            if (argConstDepth <= totalStars)
                resolved = JoinConstTypeArgument(resolved, argConstDepth);
        }
        return resolved;
    }

std::string ForwardRefScanner::ResolveSigComponentScanner(
    CFlatParser::TypeSpecifierContext* ts, bool& outPointer,
    CFlatParser::MultiWordTypeSuffixContext* suffix) {
        (void)outPointer;
        if (ts == nullptr) return "void";
        if (ts->functionPointerSpecifier() != nullptr)
            return EncodeClosureScanner(ts->functionPointerSpecifier());
        std::string genericBase;
        if (auto* genericParams = GenericSpecOf(ts, genericBase); genericParams != nullptr)
        {
            const std::string& baseName = genericBase;
            std::vector<std::string> args;
            for (auto* entry : genericParams->typeParameterList()->typeParameterEntry())
                args.push_back(ResolveForwardTypeArg(entry));
            compilerLLVM->CompleteCxxTemplateTypeArgs(baseName, args);
            std::string mangled = MangleGenericInstance(*compilerLLVM, baseName, args);
            if (!compilerLLVM->AnyGenericTypeTemplateNamed(baseName)
                && !compilerLLVM->IsKnownTypeName(mangled))
            {
                std::string cxxError;
                if (compilerLLVM->TryRequestCxxType(baseName, args, mangled, cxxError))
                    return compilerLLVM->ResolveTypeAlias(mangled);
            }
            return mangled;
        }
        if (auto* memberType = ts->memberTypeSpecifier(); memberType != nullptr)
            return compilerLLVM->ResolveTypeAlias(ResolveMemberTypeSpecifier(memberType));
        PrimitiveTypeError error;
        std::string result = CanonicalTypeSpecifierText(ts, suffix, false, &error);
        if (HasPrimitiveTypeError(error))
            compilerLLVM->LogError(LocalizePrimitiveTypeError(compilerLLVM, error));
        std::string defaultedAliasType;
        std::string defaultedAliasError;
        if (compilerLLVM->TryResolveDefaultedCxxGenericBaseAlias(
                result, defaultedAliasType, defaultedAliasError))
            return defaultedAliasType;
        if (!defaultedAliasError.empty()) compilerLLVM->LogError(defaultedAliasError);
        if (ts->qualifiedGenericIdentifier() != nullptr
            && ts->qualifiedGenericIdentifier()->genericTypeParameters() == nullptr
            && !compilerLLVM->IsKnownTypeName(result))
        {
            std::string cxxError;
            compilerLLVM->TryRequestCxxType(result, {}, result, cxxError);
        }
        result = compilerLLVM->ResolveTypeAlias(result);
        if (const auto* functionAlias = compilerLLVM->FindOrRequestFunctionTypeAlias(result))
            return MainListener::EncodeClosureFromSig(compilerLLVM, *functionAlias);
        return result;
    }

std::string ForwardRefScanner::ResolveSigComponentConstScanner(
    CFlatParser::TypeSpecifierContext* ts, bool& outPointer, int& stars, uint32_t& constMask,
    CFlatParser::MultiWordTypeSuffixContext* suffix, bool preserveAliasReferentConst,
    std::string* aliasSpelling) {
        constMask = 0;
        auto validatePointerDepth = [&](int depth) {
            if (depth > MaxDeclaratorPointerDepth)
                Compiler(ts)->LogError(std::format("pointer depth {} exceeds the supported {} levels",
                    depth, MaxDeclaratorPointerDepth));
        };
        if (ts != nullptr && ts->tupleTypeSpecifier() != nullptr)
        {
            outPointer = stars > 0;
            validatePointerDepth(ReconcilePointerDepth(outPointer, stars));
            return SignatureComponentAliasBase(compilerLLVM,
                ResolveTupleTypeSpecifier(ts->tupleTypeSpecifier()));
        }
        if (ts != nullptr && ts->typeName() != nullptr)
        {
            ConstTypeSyntax shape;
            if (!ResolveConstTypeSpecifierSyntax(compilerLLVM, ts, shape, &scanTypeSubstitutions_,
                    [this](auto* entry) { return ResolveForwardTypeArg(entry); },
                    [this](auto* member) { return ResolveMemberTypeSpecifier(member); },
                    [this](auto* tuple) { return ResolveTupleTypeSpecifier(tuple); }))
                return ts->getText();
            stars += shape.PointerDepth;
            outPointer = stars > 0;
            validatePointerDepth(ReconcilePointerDepth(outPointer, stars));
            constMask = PointeeConstOfComponent(shape.ConstMask, stars, preserveAliasReferentConst);
            std::string name = SignatureComponentAliasBase(compilerLLVM, shape.TypeName);
            if (const auto* functionAlias = compilerLLVM->FindOrRequestFunctionTypeAlias(name))
                return MainListener::EncodeClosureFromSig(compilerLLVM, *functionAlias);
            return name;
        }
        // A member alias (`A<int>.CP`) keeps its stars and its const mask: both come from the owner.
        uint32_t memberMask = 0;
        const bool memberSpelled = ts != nullptr && ts->memberTypeSpecifier() != nullptr;
        const std::string writtenName = memberSpelled
            ? ts->getText() : CanonicalTypeSpecifierText(ts, suffix);
        std::string name;
        int substitutedConstDepth = 0;
        if (memberSpelled)
            name = compilerLLVM->ResolveTypeAlias(ResolveMemberTypeSpecifier(ts->memberTypeSpecifier(), &memberMask));
        else if (ts != nullptr)
            if (auto subst = scanTypeSubstitutions_.find(
                    CanonicalTypeSpecifierText(ts, suffix)); subst != scanTypeSubstitutions_.end())
            {
                name = subst->second;
                std::string plain;
                if (SplitConstTypeArgument(name, plain, substitutedConstDepth)) name = std::move(plain);
            }
        if (name.empty()) name = ResolveSigComponentScanner(ts, outPointer, suffix);
        int depth = ReconcilePointerDepth(outPointer, stars);
        std::string aliased = compilerLLVM->ResolveTypeAlias(name);
        int aliasStars = PeelAliasPointerStars(aliased);
        validatePointerDepth(depth + aliasStars);
        uint32_t aliasMask = memberSpelled ? memberMask : compilerLLVM->ResolveTypeAliasConstMask(name);
        // `name` is already alias-resolved here; read the mask off the spelled alias, as codegen does.
        if (aliasMask == 0 && ts != nullptr && ts->functionPointerSpecifier() == nullptr
            && ts->memberTypeSpecifier() == nullptr
            && (ts->genericIdentifier() == nullptr || ts->genericIdentifier()->genericTypeParameters() == nullptr))
            aliasMask = compilerLLVM->ResolveTypeAliasConstMask(CanonicalTypeSpecifierText(ts, suffix));
        if (substitutedConstDepth > 0)
            aliasMask |= LLVMBackend::TypeAndValue::ConstBitsBelow(substitutedConstDepth);
        constMask = PointeeConstOfComponent(aliasMask, depth + aliasStars, preserveAliasReferentConst);
        const bool spellingDiffers = memberSpelled ? aliased != writtenName : aliased != name;
        const std::string& spellingName = memberSpelled ? writtenName : name;
        // Keep the source spelling for diagnostics; `aliased` remains the matching type.
        if (aliasSpelling != nullptr && (spellingDiffers || aliasStars > 0))
            *aliasSpelling = spellingName + std::string(depth, '*');
        if (aliasStars > 0)
        {
            stars = depth + aliasStars;
            outPointer = true;
            return aliased;
        }
        return aliased;
    }

std::string ForwardRefScanner::SigComponentResolvedKeyScanner(const std::string& name) {
        return compilerLLVM->FuncPtrComponentDeclaringKey(name);
    }

std::string ForwardRefScanner::EncodeClosureScanner(CFlatParser::FunctionPointerSpecifierContext* fpSpec) {
        bool isThin = fpSpec->Function() != nullptr;
        if (fpSpec->typeSpecifier() == nullptr)
            return isThin ? "__c_fn_ptr" : "__closure_fat_ptr";  // main pass reports the error
        LLVMBackend::TypeAndValue sig;
        sig.IsFunctionPointer = true;
        sig.TypeName = isThin ? "__c_fn_ptr" : "__closure_fat_ptr";
        bool retPtr = fpSpec->pointer() != nullptr;
        int retStars = PointerDepthOf(fpSpec->pointer());
        const bool aliasReturn = fpSpec->functionReturnQualifier() != nullptr
            && fpSpec->functionReturnQualifier()->getText() == "alias";
        uint32_t retConst = 0;
        std::string retAliasSpelling;
        std::string retName = ResolveSigComponentConstScanner(fpSpec->typeSpecifier(), retPtr,
            retStars, retConst, fpSpec->multiWordTypeSuffix(), aliasReturn, &retAliasSpelling);
        if (!retName.empty() || sig.Rare.engaged()) sig.Rare.mut().FuncPtrReturnTypeName = retName;
        if (!retAliasSpelling.empty() || sig.Rare.engaged()) sig.Rare.mut().FuncPtrReturnAliasSpelling = retAliasSpelling;
        sig.FuncPtrReturnPointer = retPtr;
        sig.FuncPtrReturnPointerDepth = ReconcilePointerDepth(retPtr, retStars);
        sig.FuncPtrReturnConstMask = retConst;
        sig.FuncPtrReturnAlias = aliasReturn;
        sig.FuncPtrReturnOwned = fpSpec->functionReturnQualifier() != nullptr
            && fpSpec->functionReturnQualifier()->getText() == "move";
        std::string resolvedReturnKey = SigComponentResolvedKeyScanner(retName);
        if (!resolvedReturnKey.empty() || sig.Rare.engaged())
            sig.Rare.mut().FuncPtrReturnResolvedKey = std::move(resolvedReturnKey);
        if (!retPtr)
            if (const auto* nested = compilerLLVM->GetEncodedClosureType(retName))
                sig.Rare.mut().FuncPtrReturnFunctionType =
                    std::make_shared<LLVMBackend::TypeAndValue>(*nested);
        if (fpSpec->functionPointerParamList() != nullptr)
            for (auto* param : fpSpec->functionPointerParamList()->functionPointerParam())
            {
                if (auto suffixError = FunctionTypeArraySuffixError(param);
                    !suffixError.empty() && genericTypeUseScanDepth_ == 0)
                    Compiler(param)->LogError(suffixError);
                const bool pIsArrayView = param->arrayTypeSuffix() != nullptr;
                bool pPtr = param->pointer() != nullptr || pIsArrayView;
                int pStars = PointerDepthOf(param->pointer()) + (pIsArrayView ? 1 : 0);
                uint32_t pConst = 0;
                std::string pSpelling;
                std::string pName = ResolveSigComponentConstScanner(param->typeSpecifier(), pPtr,
                    pStars, pConst, param->multiWordTypeSuffix(), false, &pSpelling);
                const int pDepth = ReconcilePointerDepth(pPtr, pStars);
                LLVMBackend::TypeAndValue::FuncPtrParam p;
                p.TypeName = pName;
                p.Pointer = pPtr;
                p.PointerDepth = pDepth;
                p.IsArrayView = pIsArrayView;
                p.ConstMask = pConst;
                p.IsPointeeConst = (pConst & 1) != 0;
                p.AliasSpelling = pSpelling;
                p.IsMove = param->Move() != nullptr;
                std::string cxxUniqueError;
                CanonicalizeUniqueSigComponent(compilerLLVM, p.TypeName, p.Pointer,
                    p.PointerDepth, &cxxUniqueError);
                p.ResolvedTypeKey = SigComponentResolvedKeyScanner(p.TypeName);
                if (!pPtr)
                    if (const auto* nested = compilerLLVM->GetEncodedClosureType(p.TypeName))
                        p.FunctionTypeSignature =
                            std::make_shared<LLVMBackend::TypeAndValue>(*nested);
                sig.Rare.mut().FuncPtrParams.push_back(p);
            }
        return MainListener::EncodeClosureFromSig(compilerLLVM, sig);
    }

std::string ForwardRefScanner::EncodePlainFunctionTypeScanner(
    CFlatParser::FunctionTypeArgumentContext* fnSpec) {
        LLVMBackend::TypeAndValue sig;
        sig.IsFunctionPointer = true;
        sig.TypeName = "__c_fn_ptr";
        bool retPtr = fnSpec->pointer() != nullptr;
        int retStars = PointerDepthOf(fnSpec->pointer());
        uint32_t retConst = 0;
        std::string retAliasSpelling;
        std::string retName = ResolveSigComponentConstScanner(fnSpec->typeSpecifier(), retPtr,
            retStars, retConst, fnSpec->multiWordTypeSuffix(), false, &retAliasSpelling);
        if (!retName.empty() || sig.Rare.engaged()) sig.Rare.mut().FuncPtrReturnTypeName = retName;
        if (!retPtr)
            if (const auto* nested = compilerLLVM->GetEncodedClosureType(sig.Rare.get().FuncPtrReturnTypeName))
                sig.Rare.mut().FuncPtrReturnFunctionType =
                    std::make_shared<LLVMBackend::TypeAndValue>(*nested);
        if (!retAliasSpelling.empty() || sig.Rare.engaged()) sig.Rare.mut().FuncPtrReturnAliasSpelling = retAliasSpelling;
        sig.FuncPtrReturnConstMask = retConst;
        sig.FuncPtrReturnPointer = retPtr;
        sig.FuncPtrReturnPointerDepth = ReconcilePointerDepth(retPtr, retStars);
        if (fnSpec->functionPointerParamList() != nullptr)
            for (auto* param : fnSpec->functionPointerParamList()->functionPointerParam())
            {
                LLVMBackend::TypeAndValue::FuncPtrParam p;
                if (auto suffixError = FunctionTypeArraySuffixError(param);
                    !suffixError.empty() && genericTypeUseScanDepth_ == 0)
                    Compiler(param)->LogError(suffixError);
                const bool pIsArrayView = param->arrayTypeSuffix() != nullptr;
                bool pPtr = param->pointer() != nullptr || pIsArrayView;
                int pStars = PointerDepthOf(param->pointer()) + (pIsArrayView ? 1 : 0);
                uint32_t pConst = 0;
                p.TypeName = ResolveSigComponentConstScanner(param->typeSpecifier(), pPtr,
                    pStars, pConst, param->multiWordTypeSuffix(), false, &p.AliasSpelling);
                if (!pPtr)
                    if (const auto* nested = compilerLLVM->GetEncodedClosureType(p.TypeName))
                        p.FunctionTypeSignature =
                            std::make_shared<LLVMBackend::TypeAndValue>(*nested);
                p.ConstMask = pConst;
                p.IsPointeeConst = (pConst & 1) != 0;
                p.Pointer = pPtr;
                p.IsArrayView = pIsArrayView;
                p.PointerDepth = ReconcilePointerDepth(pPtr, pStars);
                p.IsMove = param->Move() != nullptr;
                std::string cxxUniqueError;
                CanonicalizeUniqueSigComponent(compilerLLVM, p.TypeName, p.Pointer,
                    p.PointerDepth, &cxxUniqueError);
                sig.Rare.mut().FuncPtrParams.push_back(p);
            }
        std::string encoded = MainListener::EncodeClosureFromSig(compilerLLVM, sig);
        encoded.replace(0, 3, "barefn");
        compilerLLVM->RegisterEncodedClosureType(encoded, sig);
        return encoded;
    }

std::optional<int64_t> ForwardRefScanner::ScannerFoldIfConst(antlr4::tree::ParseTree* node) {
        return FoldIfConstChecked(compilerLLVM, node);
    }

std::optional<int64_t> ForwardRefScanner::ScannerFoldIfConstLeaf(antlr4::tree::ParseTree* node) {
        return FoldCompileTimeIntLeaf(compilerLLVM, node);
    }

int ForwardRefScanner::ScannerDecideIfConst(CFlatParser::ExpressionContext* expr) {
        auto v = ScannerFoldIfConst(expr);
        if (!v) return -1;
        return (*v != 0) ? 1 : 0;
    }

void ForwardRefScanner::CollectGenericTemplateDeclsIfConst(CFlatParser::IfConstDeclarationContext* ctx, bool certain,
                                            bool ifConstUnfoldable, const std::string& ns) {
        RequireRecursiveWalkHeadroom(compilerLLVM,
            TreeAs<antlr4::ParserRuleContext>(ctx));
        int decision = ScannerDecideIfConst(ctx->expression());
        if (auto recorded = compilerLLVM->GetSourceOrderedIfConstDecision(ctx))
            decision = *recorded;
        auto ifBlocks = ctx->ifConstBlock();
        if (ifBlocks.empty()) return;
        if (decision < 0)
        {
            // Unfoldable condition: not certain, AND the reason genuinely IS `if const` - the only
            // context permitted to claim `if const` as a cause downstream.
            for (auto* blk : ifBlocks) CollectGenericTemplateDecls(blk, false, /*ifConstUnfoldable*/ true, ns);
            if (auto* elseIf = ctx->ifConstDeclaration()) CollectGenericTemplateDeclsIfConst(elseIf, false, true, ns);
            return;
        }
        if (decision != 0)
        {
            CollectGenericTemplateDecls(ifBlocks[0], certain, ifConstUnfoldable, ns);
            return;
        }
        if (auto* elseIf = ctx->ifConstDeclaration()) CollectGenericTemplateDeclsIfConst(elseIf, certain, ifConstUnfoldable, ns);
        else if (ifBlocks.size() > 1) CollectGenericTemplateDecls(ifBlocks[1], certain, ifConstUnfoldable, ns);
    }

void ForwardRefScanner::CollectGenericTemplateDeclsIfConstMember(CFlatParser::IfConstMemberContext* ctx, bool certain,
                                                 bool ifConstUnfoldable, const std::string& ns,
                                                 const std::string& typePath, bool unkeyable) {
        RequireRecursiveWalkHeadroom(compilerLLVM,
            TreeAs<antlr4::ParserRuleContext>(ctx));
        int decision = ScannerDecideIfConst(ctx->expression());
        auto ifBlocks = ctx->ifConstMemberBlock();
        if (ifBlocks.empty()) return;
        if (decision < 0)
        {
            for (auto* blk : ifBlocks) CollectGenericTemplateDecls(blk, false, /*ifConstUnfoldable*/ true, ns, typePath, unkeyable);
            if (auto* elseIf = ctx->ifConstMember()) CollectGenericTemplateDeclsIfConstMember(elseIf, false, true, ns, typePath, unkeyable);
            return;
        }
        if (decision != 0)
        {
            CollectGenericTemplateDecls(ifBlocks[0], certain, ifConstUnfoldable, ns, typePath, unkeyable);
            return;
        }
        if (auto* elseIf = ctx->ifConstMember()) CollectGenericTemplateDeclsIfConstMember(elseIf, certain, ifConstUnfoldable, ns, typePath, unkeyable);
        else if (ifBlocks.size() > 1) CollectGenericTemplateDecls(ifBlocks[1], certain, ifConstUnfoldable, ns, typePath, unkeyable);
    }

void ForwardRefScanner::CollectGenericTemplateDecls(antlr4::RuleContext* ctx, bool certain, bool ifConstUnfoldable,
                                     const std::string& ns, const std::string& typePath,
                                     bool unkeyable) {
        auto* compiler = compilerLLVM;
        /*
         * Record every type DEFINITION name in scannedTypeNames (the type-argument accept set)
         * under the key it is ACTUALLY registered with. A type nested in a struct is keyed with the
         * outer struct's full name (ScanStructOrClassDefinition passes it as the nested scan's
         * `namespaceName`), so `typePath` accumulates the enclosing struct/class names - the key is
         * never re-derived from a dotted string. Suppressing nested types instead left their only
         * source as dataStructures, which fills in textual order during the main pass, so one
         * spelling in one namespace got two answers depending on line order.
         * `unkeyable` covers a body whose nested types have NO fixed key: inside a GENERIC template
         * the real key is per-instantiation (Box$int.Inner), not Box.Inner.
         * `certain` gates the whole thing: it is false inside an unfoldable `if const` arm (a dead
         * arm's type never becomes a real key) and inside an expect_error block (whose type may fail
         * to register while a claim here would redirect a later argument to a key that never
         * appears). An invented key is a false rejection, so both must stay out.
         */
        auto recordTypeName = [&](const std::string& name)
        {
            if (certain && !unkeyable && !name.empty())
                compiler->gts.scannedTypeNames.insert(QualifyName(QualifyName(ns, typePath), name));
        };
        // Enum definitions, gated identically - keys must match scannedTypeNames exactly.
        auto recordEnumName = [&](const std::string& name)
        {
            if (certain && !unkeyable && !name.empty())
                compiler->gts.scannedEnumNames.insert(QualifyName(QualifyName(ns, typePath), name));
        };
        // The interface subset, gated identically - keys must match scannedTypeNames exactly.
        auto recordInterfaceName = [&](const std::string& name)
        {
            if (certain && !unkeyable && !name.empty())
                compiler->gts.scannedInterfaceNames.insert(QualifyName(QualifyName(ns, typePath), name));
        };
        for (auto* child : ctx->children)
        {
            auto* ruleCtx = TreeAs<antlr4::RuleContext>(child);
            if (!ruleCtx) continue;
            switch (ruleCtx->getRuleIndex())
            {
            case CFlatParser::RuleNamespaceDefinition:
            {
                const std::string name = NestedNamespaceName(
                    ns, static_cast<CFlatParser::NamespaceDefinitionContext*>(ruleCtx));
                if (certain && !unkeyable)
                {
                    for (size_t pos = 0; (pos = name.find('.', pos)) != std::string::npos; ++pos)
                        compiler->RegisterNamespace(name.substr(0, pos));
                    compiler->RegisterNamespace(name);
                }
                // Every name declared below here is keyed qualified, matching the main pass.
                CollectGenericTemplateDecls(ruleCtx, certain, ifConstUnfoldable,
                                            name, typePath, unkeyable);
                continue;
            }
            case CFlatParser::RuleIfConstDeclaration:
                CollectGenericTemplateDeclsIfConst(
                    static_cast<CFlatParser::IfConstDeclarationContext*>(ruleCtx), certain, ifConstUnfoldable, ns);
                continue;
            case CFlatParser::RuleIfConstMember:
                CollectGenericTemplateDeclsIfConstMember(
                    static_cast<CFlatParser::IfConstMemberContext*>(ruleCtx), certain, ifConstUnfoldable, ns,
                    typePath, unkeyable);
                continue;
            case CFlatParser::RuleExpectErrorDeclaration:
                // An expect_error block is compiled but its errors are swallowed, so a template
                // declared inside it must not veto (or claim) a name used outside the block. It is
                // NOT if-const-unfoldable: passing that on made the diagnostic blame `if const` on a
                // file containing none (scratch/rev6/g1_expect_error_false_ifconst_hint.cb).
                CollectGenericTemplateDecls(ruleCtx, false, /*ifConstUnfoldable*/ false, ns, typePath, unkeyable);
                continue;
            case CFlatParser::RuleEnumSpecifier:
            {
                auto* es = static_cast<CFlatParser::EnumSpecifierContext*>(ruleCtx);
                if (es->Identifier() != nullptr)
                {
                    recordEnumName(es->Identifier()->getText());
                    if (certain && !unkeyable)
                    {
                        bool insideFunction = false;
                        for (auto* parent = ruleCtx->parent; parent != nullptr; parent = parent->parent)
                            if (RuleAs<CFlatParser::FunctionDefinitionContext>(parent) != nullptr)
                            {
                                insideFunction = true;
                                break;
                            }
                        if (!insideFunction)
                            compiler->gts.scannedNonLocalEnumNames.insert(
                                QualifyName(QualifyName(ns, typePath), es->Identifier()->getText()));
                    }
                }
                continue;
            }
            case CFlatParser::RuleStructDefinition:
            {
                auto* sd = static_cast<CFlatParser::StructDefinitionContext*>(ruleCtx);
                std::string tn = sd->directDeclarator() != nullptr ? sd->directDeclarator()->getText() : std::string{};
                recordTypeName(tn);
                if (sd->genericTypeParameters() != nullptr && !tn.empty() && !unkeyable)
                {
                    const std::string templateKey = QualifyName(QualifyName(ns, typePath), tn);
                    if (certain) scannedGenericAggregates_[templateKey] = sd;
                    if (certain) scannedGenericAggregateNs_[templateKey] = ns;
                    if (certain) RecordScannedGenericStructName(templateKey);
                    else compiler->gts.scannedGenericStructNamesUncertain.insert(templateKey);
                }
                CollectGenericTemplateDecls(ruleCtx, certain, ifConstUnfoldable, ns, QualifyName(typePath, tn),
                                            unkeyable || sd->genericTypeParameters() != nullptr);
                continue;
            }
            case CFlatParser::RuleClassDefinition:
            {
                auto* cd = static_cast<CFlatParser::ClassDefinitionContext*>(ruleCtx);
                std::string tn = cd->directDeclarator() != nullptr ? cd->directDeclarator()->getText() : std::string{};
                recordTypeName(tn);
                if (cd->genericTypeParameters() != nullptr && !tn.empty() && !unkeyable)
                {
                    const std::string templateKey = QualifyName(QualifyName(ns, typePath), tn);
                    if (certain) scannedGenericAggregates_[templateKey] = cd;
                    if (certain) scannedGenericAggregateNs_[templateKey] = ns;
                    if (certain) RecordScannedGenericStructName(templateKey);
                    else compiler->gts.scannedGenericStructNamesUncertain.insert(templateKey);
                }
                CollectGenericTemplateDecls(ruleCtx, certain, ifConstUnfoldable, ns, QualifyName(typePath, tn),
                                            unkeyable || cd->genericTypeParameters() != nullptr);
                continue;
            }
            case CFlatParser::RuleNestedAggregateField:
            {
                const std::string tn = AggregateDefinitionName(
                    static_cast<CFlatParser::NestedAggregateFieldContext*>(ruleCtx));
                recordTypeName(tn);
                CollectGenericTemplateDecls(ruleCtx, certain, ifConstUnfoldable, ns,
                    QualifyName(typePath, tn), unkeyable);
                continue;
            }
            case CFlatParser::RuleInterfaceDefinition:
            {
                auto* nameGid = static_cast<CFlatParser::InterfaceDefinitionContext*>(ruleCtx)->genericIdentifier();
                if (nameGid && nameGid->Identifier())
                {
                    recordTypeName(nameGid->Identifier()->getText());
                    recordInterfaceName(nameGid->Identifier()->getText());
                }
                if (nameGid && nameGid->Identifier() && nameGid->genericTypeParameters() != nullptr)
                {
                    std::string key = QualifyName(ns, nameGid->Identifier()->getText());
                    compiler->gts.scannedGenericInterfaceNames.insert(key);
                    // Only genuine if-const UNFOLDABILITY may claim `if const` as a cause. `certain`
                    // is ALSO false inside an expect_error block, which has nothing to do with
                    // `if const` - conflating the two reasons made the diagnostic blame `if const`
                    // on files containing none, so they must stay distinct.
                    if (ifConstUnfoldable)
                        compiler->gts.ifConstUncertainInterfaceNames.insert(key);
                }
                break;
            }
            case CFlatParser::RuleFunctionDefinition:
            {
                auto* fd = static_cast<CFlatParser::FunctionDefinitionContext*>(ruleCtx);
                auto* gp = fd->genericTypeParameters();
                if (gp != nullptr)
                {
                    std::string fn = getFunctionName(fd);
                    if (!fn.empty())
                    {
                        std::string key = QualifyName(QualifyName(ns, typePath), fn);
                        const size_t candidateIndex =
                            compiler->gts.RegisterGenericFunctionTemplate(key, fd);
                        const std::string candidateKey =
                            GenericTemplateState::GenericFunctionCandidateKey(key, candidateIndex);
                        compiler->gts.genericTemplateNamespace[candidateKey] = ns;
                        if (candidateIndex == 0) compiler->gts.genericTemplateNamespace[key] = ns;
                        std::vector<std::string> params;
                        std::vector<std::string> valueParams;
                        std::vector<std::string> valueDefaults;
                        for (auto* entry : gp->typeParameterList()->typeParameterEntry())
                        {
                            if (IsValueParameterDeclaration(entry))
                            {
                                // A non-integral value parameter is rejected by the listener and dropped there;
                                // drop it here too or these vectors disagree with the listener's.
                                if (ValueParameterTypeSpelling(entry).empty()) continue;
                                params.push_back(entry->valueParameterDeclaration()->Identifier()->getText());
                                valueParams.push_back(ValueParameterTypeSpelling(entry));
                                std::string defaultSpelling;
                                if (auto* defExpr = entry->valueParameterDeclaration()->shiftExpression())
                                    if (auto folded = FoldCompileTimeValueArgSpelling(compiler, defExpr, /*fromScanner*/ true))
                                        defaultSpelling = *folded;
                                valueDefaults.push_back(defaultSpelling);
                            }
                            else
                            {
                                std::string typeName = entry->typeSpecifier() != nullptr
                                    ? CanonicalTemplateTypeArgument(entry) : entry->getText();
                                params.push_back(typeName);
                                valueParams.push_back("");
                                valueDefaults.push_back("");
                            }
                        }
                        compiler->gts.genericFunctionTypeParams[candidateKey] = params;
                        compiler->gts.genericFunctionValueParams[candidateKey] = valueParams;
                        compiler->gts.genericFunctionValueDefaults[candidateKey] = valueDefaults;
                        if (candidateIndex == 0)
                        {
                            compiler->gts.genericFunctionTypeParams[key] = params;
                            compiler->gts.genericFunctionValueParams[key] = valueParams;
                            compiler->gts.genericFunctionValueDefaults[key] = valueDefaults;
                        }
                        std::unordered_map<std::string, std::vector<std::string>> constraints;
                        if (auto* where = fd->whereClause(); where != nullptr)
                        {
                            for (auto* constraint : where->typeParameterConstraint())
                            {
                                if (constraint->assignmentExpression() != nullptr) continue;
                                auto* target = constraint->genericIdentifier();
                                auto* typeParam = constraint->Identifier();
                                if (target != nullptr && typeParam != nullptr)
                                    constraints[typeParam->getText()].push_back(target->getText());
                            }
                        }
                        compiler->gts.genericFunctionConstraints[candidateKey] = constraints;
                        if (candidateIndex == 0)
                            compiler->gts.genericFunctionConstraints[key] = std::move(constraints);
                        bool hasPack = !params.empty()
                            && !gp->typeParameterList()->typeParameterEntry().empty()
                            && gp->typeParameterList()->typeParameterEntry().back()->Ellipsis() != nullptr;
                        compiler->gts.genericFunctionPackIndex[candidateKey] =
                            hasPack ? params.size() - 1 : std::string::npos;
                        if (candidateIndex == 0)
                            compiler->gts.genericFunctionPackIndex[key] =
                                hasPack ? params.size() - 1 : std::string::npos;
                    }
                }
                break;
            }
            }
            CollectGenericTemplateDecls(ruleCtx, certain, ifConstUnfoldable, ns, typePath, unkeyable);
        }
    }

std::string ForwardRefScanner::QualifyName(const std::string& ns, const std::string& name) {
        // Either side may be empty (a namespace member has no typePath). Joining anyway produced
        // "N..T", a key no registry ever holds, so every namespaced type missed scannedTypeNames.
        if (ns.empty()) return name;
        if (name.empty()) return ns;
        return ns + "." + name;
    }

std::string ForwardRefScanner::NestedNamespaceName(const std::string& ns, CFlatParser::NamespaceDefinitionContext* ctx) {
        std::string inner;
        for (auto* id : ctx->Identifier())
            inner += (inner.empty() ? "" : ".") + id->getText();
        return QualifyName(ns, inner);
    }

void ForwardRefScanner::RecordScannedGenericStructName(const std::string& name) {
        compilerLLVM->gts.scannedGenericStructNames.insert(name);
        compilerLLVM->RevokeGenericInterfaceInstances(name);
    }

void ForwardRefScanner::ScanGenericInterfaceTemplateNames(antlr4::RuleContext* ctx) {
        CollectGenericTemplateDecls(ctx, /*certain*/ true);
    }

void ForwardRefScanner::PreRegisterCppStructNames(antlr4::RuleContext* ctx)
{
        if (ctx == nullptr) return;
        std::function<void(CFlatParser::ExternalDeclarationContext*, const std::string&)> visitExternal;
        std::function<void(CFlatParser::StructDefinitionContext*, const std::string&)> visitStruct;
        std::function<void(CFlatParser::ClassDefinitionContext*, const std::string&)> visitClass;
        auto qualify = [](const std::string& ns, const std::string& name) {
            return ns.empty() ? name : ns + "." + name;
        };
        visitStruct = [&](CFlatParser::StructDefinitionContext* str, const std::string& ns) {
            const std::string name = qualify(ns, str->directDeclarator()->getText());
            const bool isCppStruct = IsGeneratedCppStruct(str);
            if (isCppStruct) compilerLLVM->RegisterCppStructName(name);
            else compilerLLVM->RegisterCFlatStructName(name);
            for (auto* nested : MemberStructDefinitions(str)) visitStruct(nested, name);
            for (auto* nested : MemberClassDefinitions(str)) visitClass(nested, name);
        };
        visitClass = [&](CFlatParser::ClassDefinitionContext* cls, const std::string& ns) {
            const std::string name = qualify(ns, cls->directDeclarator()->getText());
            for (auto* nested : MemberStructDefinitions(cls)) visitStruct(nested, name);
            for (auto* nested : MemberClassDefinitions(cls)) visitClass(nested, name);
        };
        visitExternal = [&](CFlatParser::ExternalDeclarationContext* ext, const std::string& ns) {
            if (auto* nested = ext->namespaceDefinition())
            {
                std::string nestedNs;
                for (auto* id : nested->Identifier())
                    nestedNs = qualify(nestedNs, id->getText());
                nestedNs = qualify(ns, nestedNs);
                for (auto* child : nested->externalDeclaration()) visitExternal(child, nestedNs);
            }
            else if (auto* str = ext->structDefinition()) visitStruct(str, ns);
            else if (auto* cls = ext->classDefinition()) visitClass(cls, ns);
        };
        if (auto* tu = RuleAs<CFlatParser::TranslationUnitContext>(ctx))
            for (auto* ext : tu->externalDeclaration()) visitExternal(ext, {});
}

bool ForwardRefScanner::RecursesFromUntakenArm(antlr4::ParserRuleContext* use)
{
        if (!inUntakenArm_ || provisionalAliasChain_ == nullptr) return false;
        return MentionsExpandingGeneric(use,
            [&](const std::string& base, antlr4::ParserRuleContext* site)
            {
                return GenericTemplateState::Names(provisionalAliasChain_,
                    ResolveGenericTemplateBaseAtUse(Compiler(site), base, site, base));
            },
            [&](const std::string& name) { return scanTypeSubstitutions_.count(name) != 0; });
}

void ForwardRefScanner::ScanGenericTypeUses(antlr4::RuleContext* ctx,
                                            const std::unordered_set<std::string>* localEnumNames) {
        RequireRecursiveWalkHeadroom(compilerLLVM,
            TreeAs<antlr4::ParserRuleContext>(ctx));
        struct ScanScope
        {
            unsigned& depth;
            explicit ScanScope(unsigned& value) : depth(value) { ++depth; }
            ~ScanScope() { --depth; }
        } scanScope(genericTypeUseScanDepth_);
        for (auto* child : ctx->children)
        {
            auto* ruleCtx = TreeAs<antlr4::RuleContext>(child);
            if (!ruleCtx) continue;
            // Every case below needs two or more tokens, in the node or under it.
            if (SpansOneToken(ruleCtx)) continue;

            auto tryPreDeclare = [&](const std::string& spelledBase, CFlatParser::GenericTypeParametersContext* genericParams)
            {
                auto* compiler = Compiler(genericParams);
                std::string baseName = ResolveGenericTemplateBaseAtUse(
                    compiler, spelledBase, genericParams, spelledBase);
                // No evidence of a generic TYPE template by this name anywhere: pre-declaring an
                // opaque shell here would suppress the `unknown type` diagnostic the use is owed.
                if (!compiler->AnyGenericTypeTemplateNamed(baseName)) return;
                // The type specifier or primary expression that spells these arguments.
                for (auto* up = genericParams->parent; up != nullptr && inUntakenArm_; up = up->parent)
                    if (RuleAs<CFlatParser::TypeSpecifierContext>(up) != nullptr
                        || RuleAs<CFlatParser::PrimaryExpressionContext>(up) != nullptr)
                    {
                        if (RecursesFromUntakenArm(static_cast<antlr4::ParserRuleContext*>(up))) return;
                        break;
                    }
                if (GenericArgumentsNeedFunctionLocalEnumDeferral(
                        genericParams, localEnumNames, compiler,
                        &compiler->gts.scannedNonLocalEnumNames,
                        &compiler->gts.scannedTypeNames))
                    return;  // The main walk queues this after the local enum declaration registers.
                for (auto* entry : genericParams->typeParameterList()->typeParameterEntry())
                    if (entry->shiftExpression() != nullptr && entry->typeSpecifier() == nullptr
                        && HasUnfoldableCountofCall(compiler,
                            entry->shiftExpression()))
                        return;  // An opaque zero-valued shell would disagree with the main pass.
                // Name the shell after the registered KEY, not the spelling: a bare use inside a
                // namespace would otherwise leave an opaque 'Box$int' that 'NS.Box$int' never completes.
                std::vector<std::string> args;
                for (auto* entry : genericParams->typeParameterList()->typeParameterEntry())
                    args.push_back(ResolveForwardTypeArg(entry));
                std::string mangledName = MangleGenericInstance(*compiler, baseName, args);
                // A generic INTERFACE instantiation has no struct shell and no default ctor - the
                // main pass builds it in interfaceTable. Pre-declaring one shadows it as opaque.
                if (compiler->IsGenericInterfaceTemplateName(
                        compiler->ResolveGenericBaseAlias(spelledBase)))
                {
                    compiler->gts.genericInterfaceInstances.insert(mangledName);
                    return;
                }
                compiler->CreateStructType(mangledName, {});
                LLVMBackend::TypeAndValue returnType{ .TypeName = mangledName };
                compiler->CreateFunctionDeclaration(mangledName, returnType, {});
                ScanTemplateAggregateAliases(mangledName, baseName, args);
            };

            // Use getRuleIndex() (integer compare) instead of dynamic_cast for each node type
            // to avoid the RTTI hierarchy walk (FindSITargetTypeInstance) on every tree node.
            switch (ruleCtx->getRuleIndex())
            {
            case CFlatParser::RuleNamespaceDefinition:
            {
                // Make the enclosing namespace visible so a bare 'Box<int>' written inside
                // 'namespace NS' resolves to the NS.Box template key, as the main pass does.
                auto* nsCtx = static_cast<CFlatParser::NamespaceDefinitionContext*>(ruleCtx);
                LLVMBackend::NamespaceScope nsScope(
                    compilerLLVM, NestedNamespaceName(compilerLLVM->GetCurrentNamespace(), nsCtx));
                ScanGenericTypeUses(ruleCtx, localEnumNames);
                continue;
            }
            case CFlatParser::RuleStructDefinition:
                // Skip generic template definitions - bodies contain unbound type parameters (e.g. T).
                if (static_cast<CFlatParser::StructDefinitionContext*>(ruleCtx)->genericTypeParameters() != nullptr)
                    continue;
                break;
            case CFlatParser::RuleClassDefinition:
                if (static_cast<CFlatParser::ClassDefinitionContext*>(ruleCtx)->genericTypeParameters() != nullptr)
                    continue;
                break;
            case CFlatParser::RuleFunctionDefinition:
            {
                // Skip generic function template definitions for the same reason.
                auto* function = static_cast<CFlatParser::FunctionDefinitionContext*>(ruleCtx);
                if (function->genericTypeParameters() != nullptr)
                    continue;
                // One alias frame per body, matching the main pass (ParseFunctionDefinition), so a
                // body-scope `using` names the same instance in both passes and dies with the body.
                const auto& localEnums = FunctionLocalEnumNames(function);
                LLVMBackend::AliasScopeGuard bodyAliasScope(compilerLLVM);
                ScanGenericTypeUses(ruleCtx, &localEnums);
                continue;
            }
            case CFlatParser::RuleProgramDefinition:
            {
                LLVMBackend::AliasScopeGuard bodyAliasScope(compilerLLVM);
                ScanGenericTypeUses(ruleCtx, localEnumNames);
                continue;
            }
            case CFlatParser::RuleCompoundStatement:
            {
                std::optional<LLVMBackend::AliasScopeGuard> blockAliasScope;
                if (!IsStatementIfConstArm(ruleCtx)) blockAliasScope.emplace(compilerLLVM);
                ScanGenericTypeUses(ruleCtx, localEnumNames);
                continue;
            }
            case CFlatParser::RuleIterationStatement:
            {
                LLVMBackend::AliasScopeGuard loopAliasScope(compilerLLVM);
                ScanGenericTypeUses(ruleCtx, localEnumNames);
                continue;
            }
            case CFlatParser::RuleIfConstDeclaration:
            case CFlatParser::RuleIfConstMember:
            {
                // Declaration/member `if const`: same reason as the statement form - an alias an
                // arm declares is confined to a frame of its own and never reaches the file map.
                LLVMBackend::AliasScopeGuard armAliasScope(compilerLLVM);
                ScanGenericTypeUses(ruleCtx, localEnumNames);
                continue;
            }
            case CFlatParser::RuleSelectionStatement:
            {
                // Statement-level `if const`: the taken arm splices into the body frame like `#if`;
                // scan the dead arm separately so its aliases cannot affect later type uses.
                auto* sel = RuleAs<CFlatParser::SelectionStatementContext>(ruleCtx);
                if (sel != nullptr && sel->If() != nullptr && sel->Const() != nullptr)
                {
                    int decision = ScannerDecideIfConst(sel->expression());
                    if (decision < 0)
                    {
                        // Undecidable at scan time: no arm's alias may bind, so every arm scans in
                        // a frame of its own - the main pass stays the only one that decides.
                        LLVMBackend::AliasScopeGuard armAliasScope(compilerLLVM);
                        llvm::SaveAndRestore undecidedScope(inUntakenArm_, true);
                        ScanGenericTypeUses(ruleCtx, localEnumNames);
                        continue;
                    }
                    auto arms = sel->statement();
                    auto* taken = decision != 0 ? (arms.empty() ? nullptr : arms[0])
                                                : (arms.size() > 1 ? arms[1] : nullptr);
                    auto* dead = decision != 0 ? (arms.size() > 1 ? arms[1] : nullptr)
                                               : (arms.empty() ? nullptr : arms[0]);
                    ScanGenericTypeUses(sel->expression(), localEnumNames);
                    if (dead != nullptr)
                    {
                        // Its aliases stay in their own frame; its uses are scanned as on master
                        // except one that expands a template already active in the chain (see inUntakenArm_).
                        LLVMBackend::AliasScopeGuard deadArmAliasScope(compilerLLVM);
                        llvm::SaveAndRestore deadArmScope(inUntakenArm_, true);
                        ScanGenericTypeUses(dead, localEnumNames);
                    }
                    if (taken != nullptr) ScanGenericTypeUses(taken, localEnumNames);
                    continue;
                }
                break;
            }
            case CFlatParser::RuleUsingDeclaration:
                // Position-dependent, like the main pass: only a `using` already met binds a name.
                // At file scope PreRegisterRenameAliases has registered it order-independently.
                {
                    auto* usingDecl = static_cast<CFlatParser::UsingDeclarationContext*>(ruleCtx);
                    std::string usingBase;
                    auto* usingParams = GenericSpecOf(usingDecl->typeSpecifier(), usingBase);
                    if (!GenericArgumentsNeedFunctionLocalEnumDeferral(
                            usingParams, localEnumNames, Compiler(usingDecl),
                            &Compiler(usingDecl)->gts.scannedNonLocalEnumNames,
                            &Compiler(usingDecl)->gts.scannedTypeNames))
                        RegisterRenameAlias(usingDecl);
                }
                break;
            case CFlatParser::RuleTypeSpecifier:
                {
                    auto* typeSpec = static_cast<CFlatParser::TypeSpecifierContext*>(ruleCtx);
                    if (typeSpec->genericIdentifier() != nullptr && typeSpec->genericIdentifier()->genericTypeParameters() != nullptr && typeSpec->genericIdentifier()->Identifier() != nullptr)
                        tryPreDeclare(typeSpec->genericIdentifier()->Identifier()->getText(), typeSpec->genericIdentifier()->genericTypeParameters());
                    // The qualified spelling 'NS.Box<int>', only when it names a CFlat template key:
                    // an imported winmd generic is built elsewhere and must get no opaque shell.
                    if (std::string qBase; auto* qParams = GenericSpecOf(typeSpec, qBase))
                    {
                        auto* c = Compiler(typeSpec);
                        const std::string resolvedBase = c->ResolveGenericTemplateBase(qBase);
                        if (typeSpec->qualifiedGenericIdentifier() != nullptr
                            && c->IsGenericTemplateKey(resolvedBase))
                            tryPreDeclare(qBase, qParams);
                    }
                    // `Other<int>.Id` in a field / local of a non-generic body, the template declared
                    // later: shell + provisional alias frame now (CFlat owners only, no clang request).
                    if (auto* memberType = typeSpec->memberTypeSpecifier())
                    {
                        const std::string ownerText = memberType->memberTypeOwner()->getText();
                        auto* ownerParams = memberType->memberTypeOwner()->genericTypeParameters();
                        if (Compiler(typeSpec)->AnyGenericTypeTemplateNamed(ownerText.substr(0, ownerText.find('<'))))
                            if (!GenericArgumentsNeedFunctionLocalEnumDeferral(
                                    ownerParams, localEnumNames, Compiler(typeSpec),
                                    &Compiler(typeSpec)->gts.scannedNonLocalEnumNames,
                                    &Compiler(typeSpec)->gts.scannedTypeNames))
                                ResolveMemberTypeSpecifier(memberType);
                    }

                    // Tuple type sugar: (T1, T2) -> pre-declare tuple__T1__T2
                    if (typeSpec->tupleTypeSpecifier() != nullptr)
                    {
                        auto* tts = typeSpec->tupleTypeSpecifier();
                        // Pack-only form (T...) resolved during instantiation - skip forward-declare here
                        if (tts->tupleTypePackEntry() == nullptr)
                        {
                            std::vector<std::string> typeArgs;
                            auto elementContext = TupleTypeElementContext(tts);
                            bool allArgsResolveAsTypes = true;
                            for (auto* entry : tts->tupleTypeEntry())
                            {
                                auto* compiler = Compiler(tts);
                                PrimitiveTypeError argError;
                                std::string argName = ResolveTupleTypeElementArgName(
                                    elementContext, entry, &argError);
                                if (HasPrimitiveTypeError(argError))
                                    compiler->LogError(LocalizePrimitiveTypeError(compiler, argError));
                                if (!TupleElementEntryNamesType(compiler, entry, argName))
                                    allArgsResolveAsTypes = false;
                                typeArgs.push_back(std::move(argName));
                            }
                            // A parenthesized expression inside `sizeof` can parse as tuple type
                            // sugar here. Do not predeclare tuple<x,y> unless each entry resolves.
                            if (!allArgsResolveAsTypes)
                                continue;
                            auto* c = Compiler(tts);
                            std::string mangledName = MangleGenericInstance(*c, "tuple", typeArgs);
                            c->CreateStructType(mangledName, {});
                            LLVMBackend::TypeAndValue rt{ .TypeName = mangledName };
                            c->CreateFunctionDeclaration(mangledName, rt, {});
                            c->gts.tupleTypeArgs[mangledName] = typeArgs;
                        }
                    }
                    break;
                }
            case CFlatParser::RulePostfixExpression:
                {
                    /*
                     * A qualified generic spelled as an expression (`ns.G<C>`, an is_assignable
                     * operand) is `ns` . `G` <C>: pre-declare it like the typeName spelling, only
                     * when the dotted prefix names a CFlat template key.
                     */
                    auto* postfix = static_cast<CFlatParser::PostfixExpressionContext*>(ruleCtx);
                    auto* primary = postfix->primaryExpression();
                    if (primary == nullptr || primary->genericIdentifier() == nullptr
                        || primary->genericIdentifier()->genericTypeParameters() != nullptr) break;
                    // Only a `<...>` step after a member pre-declares: skip spelling the chain otherwise.
                    if (std::none_of(postfix->children.begin(), postfix->children.end(), [](auto* child) {
                            return RuleAs<CFlatParser::GenericTypeParametersContext>(child) != nullptr; }))
                        break;
                    std::string qualified = primary->getText();
                    for (size_t i = 1; i + 1 < postfix->children.size(); i += 2)
                    {
                        auto* dot = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
                        auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i + 1]);
                        if (dot == nullptr || member == nullptr || dot->getText() != ".") break;
                        qualified += "." + member->getText();
                        if (i + 2 < postfix->children.size())
                            if (auto* params = RuleAs<CFlatParser::GenericTypeParametersContext>(postfix->children[i + 2]))
                            {
                                auto* c = Compiler(params);
                                const std::string resolvedBase = c->ResolveGenericTemplateBase(qualified);
                                if (c->IsGenericTemplateKey(resolvedBase))
                                    tryPreDeclare(qualified, params);
                                break;
                            }
                    }
                    break;
                }
            case CFlatParser::RulePrimaryExpression:
                {
                    auto* primaryExpr = static_cast<CFlatParser::PrimaryExpressionContext*>(ruleCtx);
                    if (primaryExpr->genericIdentifier() != nullptr && primaryExpr->genericIdentifier()->genericTypeParameters() != nullptr && primaryExpr->genericIdentifier()->Identifier() != nullptr)
                        tryPreDeclare(primaryExpr->genericIdentifier()->Identifier()->getText(), primaryExpr->genericIdentifier()->genericTypeParameters());
                    break;
                }
            case CFlatParser::RuleBraceConstruction:
                {
                    // `Box<long>{value = 3}` names an instance no other spelling reaches: pre-declare it.
                    auto* type = static_cast<CFlatParser::BraceConstructionContext*>(ruleCtx)->braceConstructionType();
                    if (type->Identifier() != nullptr && type->genericTypeParameters() != nullptr)
                        tryPreDeclare(type->Identifier()->getText(), type->genericTypeParameters());
                    else if (auto* q = type->qualifiedGenericIdentifier(); q != nullptr && q->genericTypeParameters() != nullptr)
                    {
                        const std::string text = q->getText();
                        const std::string base = text.substr(0, text.find('<'));
                        auto* c = Compiler(q);
                        if (c->IsGenericTemplateKey(c->ResolveGenericTemplateBase(base)))
                            tryPreDeclare(base, q->genericTypeParameters());
                    }
                    break;
                }
            }

            ScanGenericTypeUses(ruleCtx, localEnumNames);
        }
    }

LLVMBackend::TypeAndValue ForwardRefScanner::BuildFuncPtrAliasType(CFlatParser::FunctionPointerSpecifierContext* fpSpec) {
        LLVMBackend::TypeAndValue tv;
        tv.IsFunctionPointer = true;
        // `function` = thin C ptr ("__c_fn_ptr"); `Lambda` = fat ("__closure_fat_ptr"). IsThinFnPtr() derives from this.
        tv.TypeName = (fpSpec->Function() != nullptr) ? "__c_fn_ptr" : "__closure_fat_ptr";
        if (fpSpec->typeSpecifier() != nullptr)
        {
            // Resolve generic signature types (gap b) to match the main pass.
            bool retPtr = fpSpec->pointer() != nullptr;
            int retStars = PointerDepthOf(fpSpec->pointer());
            auto* returnQualifier = fpSpec->functionReturnQualifier();
            const std::string returnQualifierText = returnQualifier != nullptr
                ? returnQualifier->getText() : "";
            const bool aliasReturn = returnQualifierText == "alias";
            uint32_t retConst = 0;
            std::string retAliasSpelling;
            std::string retName = ResolveSigComponentConstScanner(
                fpSpec->typeSpecifier(), retPtr, retStars, retConst,
                fpSpec->multiWordTypeSuffix(), aliasReturn, &retAliasSpelling);
            if (!retName.empty() || tv.Rare.engaged()) tv.Rare.mut().FuncPtrReturnTypeName = retName;
            if (!retAliasSpelling.empty() || tv.Rare.engaged()) tv.Rare.mut().FuncPtrReturnAliasSpelling = retAliasSpelling;
            if (!retPtr)
                if (const auto* nested = compilerLLVM->GetEncodedClosureType(tv.Rare.get().FuncPtrReturnTypeName))
                    tv.Rare.mut().FuncPtrReturnFunctionType =
                        std::make_shared<LLVMBackend::TypeAndValue>(*nested);
            tv.FuncPtrReturnConstMask = retConst;
            tv.FuncPtrReturnPointer  = retPtr;
            tv.FuncPtrReturnOwned = returnQualifierText == "move";
            tv.FuncPtrReturnAlias = aliasReturn;
            tv.FuncPtrReturnPointerDepth = ReconcilePointerDepth(retPtr, retStars);
            std::string resolvedReturnKey = SigComponentResolvedKeyScanner(tv.Rare.get().FuncPtrReturnTypeName);
            if (!resolvedReturnKey.empty() || tv.Rare.engaged())
                tv.Rare.mut().FuncPtrReturnResolvedKey = std::move(resolvedReturnKey);
            if (fpSpec->functionPointerParamList() != nullptr)
                for (auto* param : fpSpec->functionPointerParamList()->functionPointerParam())
                {
                    LLVMBackend::TypeAndValue::FuncPtrParam p;
                    if (auto suffixError = FunctionTypeArraySuffixError(param); !suffixError.empty())
                        Compiler(param)->LogError(suffixError);
                    const bool pIsArrayView = param->arrayTypeSuffix() != nullptr;
                    bool pPtr = param->pointer() != nullptr || pIsArrayView;
                    int pStars = PointerDepthOf(param->pointer()) + (pIsArrayView ? 1 : 0);
                    uint32_t pConst = 0;
                    p.TypeName = ResolveSigComponentConstScanner(
                        param->typeSpecifier(), pPtr, pStars, pConst, param->multiWordTypeSuffix(),
                            false, &p.AliasSpelling);
                    if (!pPtr)
                        if (const auto* nested = compilerLLVM->GetEncodedClosureType(p.TypeName))
                            p.FunctionTypeSignature =
                                std::make_shared<LLVMBackend::TypeAndValue>(*nested);
                    p.ConstMask = pConst;
                    p.IsPointeeConst = (pConst & 1) != 0;
                    p.Pointer  = pPtr;
                    p.IsArrayView = pIsArrayView;
                    p.IsMove   = param->Move() != nullptr;
                    p.PointerDepth = ReconcilePointerDepth(pPtr, pStars);
                    std::string cxxUniqueError;
                    CanonicalizeUniqueSigComponent(compilerLLVM, p.TypeName, p.Pointer,
                        p.PointerDepth, &cxxUniqueError);
                    p.ResolvedTypeKey = SigComponentResolvedKeyScanner(p.TypeName);
                    tv.Rare.mut().FuncPtrParams.push_back(p);
                }
        }
        return tv;
    }

bool ForwardRefScanner::RegisterGenericAlias(const std::string& alias,
        CFlatParser::TypeSpecifierContext* typeSpec, const std::string& parsedSpelling,
        const std::string& suffix, uint32_t constMask, bool genericDerived,
        antlr4::ParserRuleContext* ctx, CFlatParser::GenericTypeParametersContext* genericCtx) {
        std::string baseName;
        auto* genParams = typeSpec != nullptr ? GenericSpecOf(typeSpec, baseName) : nullptr;
        if (genParams == nullptr) return false;
        auto* compiler = Compiler(ctx);
        std::vector<std::string> args;
        for (auto* entry : genParams->typeParameterList()->typeParameterEntry())
            args.push_back(ResolveForwardTypeArg(entry));
        std::string resolvedBase = ResolveGenericTemplateSpellingAtUse(
            compiler, baseName, args, genericCtx != nullptr ? genericCtx : genParams, baseName, false);
        compiler->CompleteCxxTemplateTypeArgs(resolvedBase, args);
        std::string mangled = MangleGenericInstance(*compiler, resolvedBase, args);
        if (compiler->IsGenericInterfaceTemplateName(resolvedBase))
            compiler->gts.genericInterfaceInstances.insert(mangled);
        else if (compiler->AnyGenericTypeTemplateNamed(resolvedBase))
        {
            compiler->CreateStructType(mangled, {});
            LLVMBackend::TypeAndValue ret{ .TypeName = mangled };
            compiler->CreateFunctionDeclaration(mangled, ret, {});
        }
        else
        {
            std::string cxxError;
            compiler->TryRequestCxxType(resolvedBase, args, mangled, cxxError);
        }
        compiler->RegisterTypeAlias(alias, mangled + suffix, constMask, genericDerived);
        return true;
}

void ForwardRefScanner::ScanUsingDeclaration(CFlatParser::UsingDeclarationContext* ctx) {
        auto* compiler = Compiler(ctx);

        std::string alias;
        if (ctx->String())
            alias = ctx->String()->getText();
        else if (ctx->Identifier() != nullptr)
            alias = ctx->Identifier()->getText();

        if (compiler->AliasInCurrentScope(alias))
            compiler->LogError(compiler->LocalizeMessage(
                "alias '{}' is already defined in this scope", { alias }));

        auto* typeSpec = ctx->typeSpecifier();
        bool genericDerived = false;
        if (typeSpec != nullptr && typeSpec->functionPointerSpecifier() == nullptr)
        {
            const std::string targetSpelling = CanonicalTypeSpecifierText(
                typeSpec, ctx->multiWordTypeSuffix(), false);
            genericDerived = scanTypeSubstitutions_.find(targetSpelling) != scanTypeSubstitutions_.end()
                || compiler->IsGenericDerivedTypeAlias(targetSpelling)
                || compiler->IsGenericDerivedTypeAlias(compiler->ResolveQualifiedName(targetSpelling));
        }

        // Function-type alias (using Cb = function<R(Args)>): store the resolved signature so the
        // alias name expands to a closure type wherever it is used (pre-registered here so a
        // forward reference in a function signature resolves during the scan pass).
        if (auto* fpSpec = typeSpec->functionPointerSpecifier())
        {
            compiler->RegisterFunctionTypeAlias(alias, BuildFuncPtrAliasType(fpSpec));
            return;
        }
        std::string functionTypeBase;
        if (typeSpec != nullptr && ctx->pointer() == nullptr && ArrayDimsOf(ctx) == nullptr
            && typeSpec->memberTypeSpecifier() == nullptr
            && GenericSpecOf(typeSpec, functionTypeBase) == nullptr)
        {
            std::string functionTypeName = CanonicalTypeSpecifierText(
                typeSpec, ctx->multiWordTypeSuffix(), false);
            const LLVMBackend::TypeAndValue* functionType = nullptr;
            for (int depth = 0; depth < 16; ++depth)
            {
                if ((functionType = compiler->FindFunctionTypeAlias(functionTypeName)) != nullptr)
                    break;
                std::string resolved = compiler->ResolveTypeAlias(functionTypeName);
                if (resolved == functionTypeName) break;
                functionTypeName = std::move(resolved);
            }
            if (functionType != nullptr)
            {
                compiler->RegisterFunctionTypeAlias(alias, *functionType);
                return;
            }
        }
        PrimitiveTypeError canonicalError;
        std::string target;
        uint32_t targetConstMask = 0;
        if (typeSpec->typeName() != nullptr)
        {
            ConstTypeSyntax shape;
            if (ResolveConstTypeSpecifierSyntax(compiler, typeSpec, shape,
                    &scanTypeSubstitutions_,
                    [this](auto* entry) { return ResolveForwardTypeArg(entry); },
                    [this](auto* member) { return ResolveMemberTypeSpecifier(member); },
                    [this](auto* tuple) {
                        return ResolveTupleTypeSpecifier(tuple);
                    }))
            {
                target = shape.TypeName + std::string(shape.PointerDepth, '*');
                targetConstMask = shape.ConstMask;
            }
        }
        else if (auto* tupleSpec = typeSpec->tupleTypeSpecifier())
            target = ResolveTupleTypeSpecifier(tupleSpec);  // `using TP = (int, Foo);`
        else
        {
            target = CanonicalTypeSpecifierText(
                typeSpec, ctx->multiWordTypeSuffix(), false, &canonicalError);
            if (HasPrimitiveTypeError(canonicalError))
                compiler->LogError(LocalizePrimitiveTypeError(compiler, canonicalError));
            if (auto* memberType = typeSpec->memberTypeSpecifier())
                target = ResolveMemberTypeSpecifier(memberType, &targetConstMask);  // member alias keeps its owner's mask
            else
            {
                if (auto subst = scanTypeSubstitutions_.find(target); subst != scanTypeSubstitutions_.end())
                    target = subst->second;
                // A scanned argument spells pointee const ("(const int)*"); the alias keeps it as a mask.
                std::string plainTarget;
                int substConstDepth = 0;
                if (SplitConstTypeArgument(target, plainTarget, substConstDepth) && substConstDepth > 0)
                    target = plainTarget;
                else
                    substConstDepth = 0;
                targetConstMask = compiler->ResolveTypeAliasConstMask(target);
                if (substConstDepth > 0)
                    targetConstMask |= LLVMBackend::TypeAndValue::ConstBitsBelow(substConstDepth);
            }
        }
        // A pointer alias (using Handle = void*) stores its trailing stars in the alias string;
        // they are peeled back onto the pointer flags at the resolution site (GetType /
        // ParseDeclarationSpecifiers). Storage stays string-shaped - no descriptor struct.
        std::string suffix(ctx->pointer() != nullptr ? ctx->pointer()->Star().size() : 0, '*');
        if (ctx->Const() != nullptr)
            targetConstMask = UsingWholeWordConstMask(compiler, target, suffix.size());
        // A fixed array alias keeps its sizes: a layout may be made before the walk gets here.
        if (auto* dimSpec = ArrayDimsOf(ctx); dimSpec != nullptr && ArrayPtrOf(ctx) == nullptr
            && !DimSpecIsUnsizedMultiDim(dimSpec))
        {
            std::string arraySuffix;
            for (auto* dim : dimSpec->assignmentExpression())
            {
                auto value = FoldCompileTimeIntWide(compiler, dim);
                if (!value || static_cast<long long>(*value) <= 0) { arraySuffix.clear(); break; }
                arraySuffix += "[" + std::to_string(static_cast<long long>(*value)) + "]";
            }
            suffix += arraySuffix;
        }

        // Generic RHS (using IL = list<int>): mangle to list$int, pre-declare the shell +
        // default ctor to enqueue the instantiation (mirrors the use-site path at
        // ParseDeclarationSpecifiers), then alias to the mangled name - still a plain string.
        // The forward-ref pass is opportunistic: it never errors (templates may not be scanned
        // yet); ParseUsingDeclaration is authoritative and emits the diagnostics.
        std::string baseName;
        if (GenericSpecOf(typeSpec, baseName) != nullptr)
        {
            RegisterGenericAlias(alias, typeSpec, target, suffix, targetConstMask,
                genericDerived, ctx, GenericSpecOf(typeSpec, baseName));
            return;
        }

        // An alias of an alias names whatever the RHS already names (one hop).
        if (IsUnparameterizedNamedTypeSpecifier(typeSpec)
            && scanTypeSubstitutions_.find(target) == scanTypeSubstitutions_.end())
        {
            const std::string contextual = ResolveContextualTypeName(compiler,
                typeSpec->getText(), compiler->ResolveQualifiedName(target), typeSpec,
                EnclosingAggregateNamesFromContext(compiler, typeSpec),
                NamespaceNameFromContext(compiler, typeSpec));
            if (!contextual.empty()) target = contextual;
        }
        target = compiler->ResolveQualifiedName(target);
        if (!compiler->HasCxxAliasTemplate(target))
            target = compiler->ResolveGenericBaseAlias(compiler->ResolveTypeAlias(target));
        std::string targetBase = target;
        std::vector<uint64_t> targetArrayDims;
        PeelAliasArrayDims(targetBase, targetArrayDims);
        int targetPointerDepth = PeelAliasPointerStars(targetBase);
        std::string targetDecorated = targetBase + std::string(targetPointerDepth, '*');
        for (uint64_t dim : targetArrayDims)
            targetDecorated += "[" + std::to_string(dim) + "]";

        // Alias of a generic BASE (using IVector = Windows.Foundation.Collections.IVector;) - the
        // use site supplies the <...> args. IsGenericTemplateKey also sees a same-TU template, whose
        // main-pass maps are still empty here. Authoritative handling is in ParseUsingDeclaration.
        if (suffix.empty() && (compiler->IsWinrtGenericBase(targetBase)
                               || compiler->IsGenericTemplateKey(targetBase)
                               || compiler->gts.scannedGenericStructNamesUncertain.count(targetBase) != 0
                               || compiler->HasCxxClassTemplate(targetBase)
                               || compiler->HasCxxAliasTemplate(targetBase)))
        {
            compiler->RegisterGenericBaseAlias(alias, targetBase);
            return;
        }

        // `using D = Dir;` where Dir is an enum: alias the enum's registered (scoped) key, so the
        // alias resolves as a type and not as a namespace alias onto the member scope.
        if (std::string enumKey = compiler->ResolveEnumTypeName(targetBase); !enumKey.empty())
        {
            targetBase = enumKey;
            targetDecorated = enumKey + std::string(targetPointerDepth, '*');
            for (uint64_t dim : targetArrayDims)
                targetDecorated += "[" + std::to_string(dim) + "]";
            compiler->RegisterTypeAlias(alias, targetDecorated + suffix, targetConstMask, genericDerived);
            return;
        }

        if (compiler->IsInterfaceType(targetBase) || compiler->dataStructures.count(targetBase) > 0
            || LLVMBackend::IsPrimitiveTypeName(targetBase) || compiler->IsWinrtFullName(targetBase))
            compiler->RegisterTypeAlias(alias, targetDecorated + suffix, targetConstMask, genericDerived);
        else if (provisionalAliasNs_.has_value())
        {
            // A template member alias naming a record declared later in the file: the name scan
            // knows it, its shell comes with ScanExternalDeclaration (namespace sibling first).
            const std::string sibling = QualifyName(*provisionalAliasNs_, targetBase);
            const std::string known = compiler->gts.scannedTypeNames.count(sibling) != 0 ? sibling
                : compiler->gts.scannedTypeNames.count(targetBase) != 0 ? targetBase : std::string{};
            if (!known.empty())
                compiler->RegisterTypeAlias(alias, known + targetDecorated.substr(targetBase.size()) + suffix,
                                            targetConstMask, genericDerived);
        }
    }

void ForwardRefScanner::ScanAggregateAliases(
    const std::vector<CFlatParser::AggregateMemberContext*>& members)
{
        auto scanIfConst = [&](auto&& self, CFlatParser::IfConstMemberContext* ifConst) -> void
        {
            int decision = ScannerDecideIfConst(ifConst->expression());
            auto blocks = ifConst->ifConstMemberBlock();
            if (decision > 0 && !blocks.empty())
                ScanAggregateAliases(blocks[0]->aggregateMember());
            else if (decision == 0)
            {
                if (auto* elseIf = ifConst->ifConstMember())
                    self(self, elseIf);
                else if (blocks.size() > 1)
                    ScanAggregateAliases(blocks[1]->aggregateMember());
            }
        };
        for (auto* member : members)
        {
            if (auto* usingDecl = member->usingDeclaration())
            {
                ScanUsingDeclaration(usingDecl);
                continue;
            }

            auto* ifConst = member->ifConstMember();
            if (ifConst == nullptr) continue;
            scanIfConst(scanIfConst, ifConst);
        }
    }

void ForwardRefScanner::ScanInlineAggregateMembers(
        const std::vector<CFlatParser::AggregateMemberContext*>& members,
        const std::string& ownerName)
{
        unsigned anonymousIndex = 0;
        std::function<void(const std::vector<CFlatParser::AggregateMemberContext*>&,
                           const std::string&, const std::string&, bool, bool)> scan;
        scan = [&](const std::vector<CFlatParser::AggregateMemberContext*>& current,
                   const std::string& typeOwner, const std::string& promotedOwner,
                   bool registerFields, bool scanTypeMembers)
        {
            for (auto* member : current)
            {
                if (auto* function = member->functionDefinition())
                {
                    if (!scanTypeMembers) continue;
                    const std::string baseName = typeOwner.substr(
                        typeOwner.rfind('.') == std::string::npos ? 0 : typeOwner.rfind('.') + 1);
                    if (!FunctionDeclaresReturnType(function)
                        && getFunctionName(function) == baseName)
                    {
                        LLVMBackend::TypeAndValue returnType{ .TypeName = typeOwner };
                        std::vector<LLVMBackend::TypeAndValue> params;
                        if (function->parameterTypeList() != nullptr)
                        {
                            auto parsed = ParseParameterTypeList(function->parameterTypeList());
                            params.assign(parsed.begin(), parsed.end());
                        }
                        Compiler(member)->CreateFunctionDeclaration(typeOwner, returnType, params);
                    }
                    else
                        ScanFunctionDefinition(function, typeOwner);
                    continue;
                }

                if (auto* destructor = member->destructorDefinition())
                {
                    if (!scanTypeMembers) continue;
                    LLVMBackend::DeclTypeAndValue thisParam;
                    thisParam.TypeName = typeOwner;
                    thisParam.VariableName = typeOwner + "__";
                    thisParam.Pointer = true;
                    LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
                    Compiler(destructor)->CreateFunctionDeclaration(
                        "~" + typeOwner, voidReturn, { thisParam });
                    continue;
                }

                if (scanTypeMembers)
                {
                    if (auto* nested = member->structDefinition())
                    {
                        ScanStructDefinition(nested, typeOwner);
                        continue;
                    }
                    if (auto* nested = member->classDefinition())
                    {
                        ScanClassDefinition(nested, typeOwner);
                        continue;
                    }
                }

                if (auto* declaration = member->declaration())
                {
                    if (!registerFields || declaration->initDeclaratorList() == nullptr) continue;
                    for (auto* init : declaration->initDeclaratorList()->initDeclarator())
                        if (auto* declarator = init->declarator())
                            Compiler(member)->aggregateValueMembers_[promotedOwner].insert(
                                getDirectDeclName(declarator->directDeclarator()));
                    continue;
                }

                if (auto* anonymous = member->anonymousAggregateMember())
                {
                    const std::string syntheticType = typeOwner + ".@inline"
                        + std::to_string(anonymousIndex++);
                    Compiler(member)->CreateStructType(syntheticType, {});
                    const bool transparent = anonymous->directDeclarator() == nullptr;
                    scan(ResolveAggregateMembers(anonymous), syntheticType,
                        transparent ? promotedOwner : syntheticType, true, !transparent);
                    continue;
                }

                if (auto* nested = member->nestedAggregateField())
                {
                    const auto declarators = nested->directDeclarator();
                    const std::string nestedType = typeOwner + "." + declarators[0]->getText();
                    Compiler(member)->gts.scannedTypeNames.insert(nestedType);
                    Compiler(member)->CreateStructType(nestedType, {});
                    scan(ResolveAggregateMembers(nested), nestedType, nestedType, true, true);
                }
            }
        };
        scan(members, ownerName, ownerName, false, false);
}

void ForwardRefScanner::ScanProgramDefinition(CFlatParser::ProgramDefinitionContext* ctx) {
        auto* compiler = Compiler(ctx);
        if (ctx->children.empty() || ctx->children[0]->getText() != "program")
            compiler->LogError("expected 'program' at the start of a program definition");
        compiler->ValidateIsolatedProgram(ctx);
        std::string name = ctx->directDeclarator()->getText();

        // Register opaque struct shell and default constructor
        compiler->CreateStructType(name, {});
        LLVMBackend::TypeAndValue returnType{ .TypeName = name };
        compiler->CreateFunctionDeclaration(name, returnType, {});

        // Pre-declare trampoline: int __program_run_Name(void*)
        {
            LLVMBackend::TypeAndValue intReturn{ .TypeName = "int" };
            LLVMBackend::DeclTypeAndValue ctxParam;
            ctxParam.TypeName = "void";
            ctxParam.VariableName = "ctx";
            ctxParam.Pointer = true;
            compiler->CreateFunctionDeclaration("__program_run_" + name, intReturn, { ctxParam }, false, false, false, false);
        }

        // Pre-declare run(Name* this, list$string args) -> bool
        {
            LLVMBackend::TypeAndValue boolReturn{ .TypeName = "bool" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer = true;
            LLVMBackend::DeclTypeAndValue argsParam;
            argsParam.TypeName = MangleGenericInstance(*compiler, "list", { "string" });
            argsParam.VariableName = "args";
            argsParam.IsMove = true;  // run() takes ownership; caller's list is zeroed after the call
            compiler->CreateFunctionDeclaration("run", boolReturn, { thisParam, argsParam });
        }

        // Pre-declare WaitForExit(Name* this) -> void
        {
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer = true;
            compiler->CreateFunctionDeclaration("WaitForExit", voidReturn, { thisParam });
        }

        // Pre-declare WaitForExit(Name* this, stop_token token) -> bool
        {
            LLVMBackend::TypeAndValue boolReturn{ .TypeName = "bool" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            LLVMBackend::DeclTypeAndValue tokenParam;
            tokenParam.TypeName     = "stop_token";
            tokenParam.VariableName = "token";
            compiler->CreateFunctionDeclaration("WaitForExit", boolReturn, { thisParam, tokenParam });
        }

        // Pre-declare WaitForExit(Name* this, int timeoutMs) -> bool
        {
            LLVMBackend::TypeAndValue boolReturn{ .TypeName = "bool" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            LLVMBackend::DeclTypeAndValue msParam;
            msParam.TypeName     = "int";
            msParam.VariableName = "timeoutMs";
            compiler->CreateFunctionDeclaration("WaitForExit", boolReturn, { thisParam, msParam });
        }

        // Pre-declare Kill(Name* this) -> void
        {
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            compiler->CreateFunctionDeclaration("Kill", voidReturn, { thisParam });
        }

        // Pre-declare RequestStop(Name* this) -> void
        {
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            compiler->CreateFunctionDeclaration("RequestStop", voidReturn, { thisParam });
        }

        // Pre-declare exitCode(Name* this) -> int (IProcess method)
        {
            LLVMBackend::TypeAndValue intReturn{ .TypeName = "int" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            compiler->CreateFunctionDeclaration("exitCode", intReturn, { thisParam });
        }

        // Store declared interfaces in programTable for VTable dispatch
        {
            std::vector<std::string> ifaces;
            for (auto* id : ctx->Identifier())
                ifaces.push_back(id->getText());
            compiler->programTable[name].Interfaces = ifaces;
        }

        // Pre-declare member functions (including user's main) and destructor
        for (auto func : ctx->functionDefinition())
        {
            // 'program' has no user-constructor concept - its instance is built by the
            // runtime entry trampoline, not a hand-written ctor. Reject it cleanly here.
            // A constructor is ONLY a function with no declarationSpecifiers - an ordinary
            // method that happens to share the program's name is NOT one.
            if (func->declarationSpecifiers() == nullptr && getFunctionName(func) == name)
                Compiler(func)->LogError(std::format(
                    "program '{}' does not support a user-defined constructor", name));
            else
                ScanFunctionDefinition(func, name);
        }
        for (auto dtor : ctx->destructorDefinition())
        {
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer = true;
            compiler->CreateFunctionDeclaration("~" + name, voidReturn, { thisParam });
        }
    }

void ForwardRefScanner::ScanImportedProgramDefinition(const std::string& name) {
        auto* compiler = compilerLLVM;

        compiler->CreateStructType(name, {});
        LLVMBackend::TypeAndValue returnType{ .TypeName = name };
        compiler->CreateFunctionDeclaration(name, returnType, {});

        // Pre-declare trampoline: int __program_run_Name(void*)
        {
            LLVMBackend::TypeAndValue intReturn{ .TypeName = "int" };
            LLVMBackend::DeclTypeAndValue ctxParam;
            ctxParam.TypeName = "void";
            ctxParam.VariableName = "ctx";
            ctxParam.Pointer = true;
            compiler->CreateFunctionDeclaration("__program_run_" + name, intReturn, { ctxParam }, false, false, false, false);
        }

        // Pre-declare run(Name* this, list$string args) -> bool
        {
            LLVMBackend::TypeAndValue boolReturn{ .TypeName = "bool" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer = true;
            LLVMBackend::DeclTypeAndValue argsParam;
            argsParam.TypeName = MangleGenericInstance(*compiler, "list", { "string" });
            argsParam.VariableName = "args";
            argsParam.IsMove = true;
            compiler->CreateFunctionDeclaration("run", boolReturn, { thisParam, argsParam });
        }

        // Pre-declare WaitForExit(Name* this) -> void
        {
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer = true;
            compiler->CreateFunctionDeclaration("WaitForExit", voidReturn, { thisParam });
        }

        // Pre-declare WaitForExit(Name* this, stop_token token) -> bool
        {
            LLVMBackend::TypeAndValue boolReturn{ .TypeName = "bool" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            LLVMBackend::DeclTypeAndValue tokenParam;
            tokenParam.TypeName     = "stop_token";
            tokenParam.VariableName = "token";
            compiler->CreateFunctionDeclaration("WaitForExit", boolReturn, { thisParam, tokenParam });
        }

        // Pre-declare WaitForExit(Name* this, int timeoutMs) -> bool
        {
            LLVMBackend::TypeAndValue boolReturn{ .TypeName = "bool" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            LLVMBackend::DeclTypeAndValue msParam;
            msParam.TypeName     = "int";
            msParam.VariableName = "timeoutMs";
            compiler->CreateFunctionDeclaration("WaitForExit", boolReturn, { thisParam, msParam });
        }

        // Pre-declare Kill(Name* this) -> void
        {
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            compiler->CreateFunctionDeclaration("Kill", voidReturn, { thisParam });
        }

        // Pre-declare RequestStop(Name* this) -> void
        {
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            compiler->CreateFunctionDeclaration("RequestStop", voidReturn, { thisParam });
        }
        // Pre-declare exitCode(Name* this) -> int (IProcess method)
        {
            LLVMBackend::TypeAndValue intReturn{ .TypeName = "int" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName     = name;
            thisParam.VariableName = name + "__";
            thisParam.Pointer      = true;
            compiler->CreateFunctionDeclaration("exitCode", intReturn, { thisParam });
        }

        // All imported programs implicitly implement IProcess.
        compiler->programTable[name].Interfaces = { "IProcess" };
    }

void ForwardRefScanner::ScanAnnotationDefinition(CFlatParser::AnnotationDefinitionContext* ctx) {
        auto* compiler = Compiler(ctx);
        std::string name = ctx->Identifier()->getText();

        std::vector<std::string> fields;
        for (auto* decl : ctx->declaration())
        {
            if (auto* initList = decl->initDeclaratorList())
                for (auto* initDecl : initList->initDeclarator())
                    if (auto* dir = initDecl->declarator())
                        fields.push_back(getDirectDeclName(dir->directDeclarator()));
        }
        compiler->annotationRegistry[name] = fields;
    }

void ForwardRefScanner::PreRegisterAggregateTypeShells(
    CFlatParser::ExternalDeclarationContext* ctx, const std::string& namespaceName)
{
        std::function<void(CFlatParser::StructDefinitionContext*, const std::string&)> visitStruct;
        std::function<void(CFlatParser::ClassDefinitionContext*, const std::string&)> visitClass;
        std::function<void(CFlatParser::ExternalDeclarationContext*, const std::string&)> visitExternal;
        std::function<void(CFlatParser::IfConstDeclarationContext*, const std::string&)> visitIfConst;
        visitStruct = [&](CFlatParser::StructDefinitionContext* str, const std::string& ns) {
            RequireRecursiveWalkHeadroom(compilerLLVM, str);
            std::string name = QualifyName(ns, str->directDeclarator()->getText());
            if (str->genericTypeParameters() == nullptr)
            {
                forwardDeclaredStructTypeSourceOrder_[name] = str->getStart()->getStartIndex();
                compilerLLVM->CreateStructType(name, {});
                RecordScannedAggregateLayout(str, name);
            }
            else
            {
                auto& scanned = compilerLLVM->scannedTemplates_[name];
                scanned.NeedsInPlace = TemplateStructNeedsInPlace(str);
                scanned.ValueTypes = ByValueMemberTypeNames(str);
                for (auto* entry : str->genericTypeParameters()->typeParameterList()->typeParameterEntry())
                    if (auto* param = entry->typeSpecifier())
                        std::erase(scanned.ValueTypes, param->getText());
            }
            for (auto* nested : MemberStructDefinitions(str)) visitStruct(nested, name);
            for (auto* nested : MemberClassDefinitions(str)) visitClass(nested, name);
        };
        visitClass = [&](CFlatParser::ClassDefinitionContext* cls, const std::string& ns) {
            RequireRecursiveWalkHeadroom(compilerLLVM, cls);
            std::string name = QualifyName(ns, cls->directDeclarator()->getText());
            if (cls->genericTypeParameters() == nullptr)
            {
                forwardDeclaredStructTypeSourceOrder_[name] = cls->getStart()->getStartIndex();
                compilerLLVM->CreateStructType(name, {});
                RecordScannedAggregateLayout(cls, name);
            }
            for (auto* nested : MemberStructDefinitions(cls)) visitStruct(nested, name);
            for (auto* nested : MemberClassDefinitions(cls)) visitClass(nested, name);
        };
        visitIfConst = [&](CFlatParser::IfConstDeclarationContext* ifConst, const std::string& ns) {
            RequireRecursiveWalkHeadroom(compilerLLVM, ifConst);
            int decision = ScannerDecideIfConst(ifConst->expression());
            if (auto recorded = compilerLLVM->GetSourceOrderedIfConstDecision(ifConst))
                decision = *recorded;
            auto blocks = ifConst->ifConstBlock();
            if (blocks.empty() || decision < 0) return;
            if (decision == 0 && ifConst->ifConstDeclaration() != nullptr)
            {
                visitIfConst(ifConst->ifConstDeclaration(), ns);
                return;
            }
            const size_t index = decision != 0 ? 0 : 1;
            if (index < blocks.size())
                for (auto* decl : blocks[index]->externalDeclaration()) visitExternal(decl, ns);
        };
        visitExternal = [&](CFlatParser::ExternalDeclarationContext* ext, const std::string& ns) {
            RequireRecursiveWalkHeadroom(compilerLLVM, ext);
            if (auto* nestedNs = ext->namespaceDefinition())
            {
                const std::string nested = NestedNamespaceName(ns, nestedNs);
                for (size_t pos = 0; (pos = nested.find('.', pos)) != std::string::npos; ++pos)
                    compilerLLVM->RegisterNamespace(nested.substr(0, pos));
                compilerLLVM->RegisterNamespace(nested);
                LLVMBackend::NamespaceScope scope(compilerLLVM, nested);
                for (auto* decl : nestedNs->externalDeclaration()) visitExternal(decl, nested);
                return;
            }
            if (auto* str = ext->structDefinition())
            {
                visitStruct(str, ns);
                return;
            }
            if (auto* cls = ext->classDefinition())
            {
                visitClass(cls, ns);
                return;
            }
            if (auto* iface = ext->interfaceDefinition())
            {
                auto* gid = iface->genericIdentifier();
                if (gid == nullptr || gid->Identifier() == nullptr || gid->genericTypeParameters() != nullptr)
                    return;
                const std::string name = QualifyName(ns, gid->Identifier()->getText());
                // The real definition pass fills methods, fields, and inheritance after all
                // qualified interface names are visible.
                compilerLLVM->CreateInterfaceDefinition(name, {}, {}, {});
                return;
            }
            if (auto* ifConst = ext->ifConstDeclaration())
                visitIfConst(ifConst, ns);
        };
        visitExternal(ctx, namespaceName);
}

void ForwardRefScanner::PreRegisterEnums(CFlatParser::ExternalDeclarationContext* ctx, const std::string& namespaceName)
{
        RequireRecursiveWalkHeadroom(compilerLLVM, ctx);
        if (auto* ns = ctx->namespaceDefinition())
        {
            const std::string nested = NestedNamespaceName(namespaceName, ns);
            LLVMBackend::NamespaceScope scope(compilerLLVM, nested);
            for (auto* decl : ns->externalDeclaration())
                PreRegisterEnums(decl, nested);
        }
        else if (auto* decl = ctx->declaration())
            if (auto* spec = decl->enumSpecifier())
                compilerLLVM->RegisterEnumSpecifier(spec, namespaceName, nullptr, {});
}

void ForwardRefScanner::PreRegisterGlobals(CFlatParser::ExternalDeclarationContext* ctx, const std::string& namespaceName)
{
        RequireRecursiveWalkHeadroom(compilerLLVM, ctx);
        if (auto* ns = ctx->namespaceDefinition())
        {
            const std::string nested = NestedNamespaceName(namespaceName, ns);
            LLVMBackend::NamespaceScope scope(compilerLLVM, nested);
            for (auto* decl : ns->externalDeclaration())
                PreRegisterGlobals(decl, nested);
            return;
        }
        auto* decl = ctx->declaration();
        if (decl == nullptr || decl->declarationSpecifiers() == nullptr
            || decl->initDeclaratorList() == nullptr)
            return;
        auto* specs = decl->declarationSpecifiers();
        for (auto* spec : specs->declarationSpecifier())
            if (auto* storage = spec->storageClassSpecifier();
                storage != nullptr && storage->Typedef() != nullptr)
                return;
        auto type = ParseDeclarationSpecifiers(specs);
        if ((type.TypeName.empty() && !type.IsFunctionPointer) || type.TypeName == "auto")
            return;
        auto knownType = [&](const LLVMBackend::TypeAndValue& value) {
            return value.IsFunctionPointer || value.IsSimd
                || compilerLLVM->IsKnownTypeName(value.TypeName);
        };
        if (!knownType(type)) return;
        if (type.ArraySize != nullptr)
        {
            auto size = FoldCompileTimeIntWide(compilerLLVM, type.ArraySize);
            if (!size || *size <= 0) return;
            type.ConstArraySize = static_cast<uint64_t>(*size);
            for (auto* dim : type.ExtraArrayDims)
            {
                auto inner = FoldCompileTimeIntWide(compilerLLVM, dim);
                if (!inner || *inner <= 0) return;
                type.Rare.mut().ConstInnerDimensions.push_back(static_cast<uint64_t>(*inner));
            }
            if (type.AliasArraySize != 0 || type.Rare.engaged())
                AppendAliasArrayDimensions(type.AliasArraySize,
                    type.Rare.get().AliasInnerDims, type.Rare.mut().ConstInnerDimensions);
        }
        else if (type.AliasArraySize > 0)
        {
            type.ConstArraySize = type.AliasArraySize;
            if (!type.Rare.get().AliasInnerDims.empty() || type.Rare.engaged())
            {
                auto dims = type.Rare.get().AliasInnerDims;
                type.Rare.mut().ConstInnerDimensions = std::move(dims);
            }
        }
        for (auto* item : decl->initDeclaratorList()->initDeclarator())
        {
            auto* declarator = item->declarator();
            auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
            if (direct == nullptr) continue;
            if (declarator->LeftParen() != nullptr)
            {
                auto* params = declarator->parameterTypeList();
                auto parsed = params != nullptr ? ParseParameterTypeList(params)
                    : std::vector<LLVMBackend::DeclTypeAndValue>{};
                if (std::any_of(parsed.begin(), parsed.end(),
                        [&](const auto& param) { return !knownType(param); }))
                    continue;
                std::vector<LLVMBackend::TypeAndValue> arguments(parsed.begin(), parsed.end());
                const std::string bareName = getDirectDeclName(direct);
                const std::string name = QualifyName(namespaceName, bareName);
                const std::string linkage = type.external ? bareName : std::string();
                compilerLLVM->CreateFunctionDeclaration(name, type, arguments, type.external,
                    params != nullptr && params->Ellipsis() != nullptr, false, false, type.CallConv, linkage);
                continue;
            }
            // Keep namespace storage shells in the scan map; record root types for default lookup.
            auto itemType = type;
            if (direct->assignmentExpression() != nullptr)
            {
                auto size = FoldCompileTimeIntWide(compilerLLVM, direct->assignmentExpression());
                if (!itemType.Pointer || !size || *size <= 0) continue;
                itemType.ConstArraySize = static_cast<uint64_t>(*size);
                if (itemType.Rare.engaged()) itemType.Rare.mut().ConstInnerDimensions.clear();
                if (itemType.AliasArraySize != 0 || itemType.Rare.engaged())
                    AppendAliasArrayDimensions(itemType.AliasArraySize,
                        itemType.Rare.get().AliasInnerDims, itemType.Rare.mut().ConstInnerDimensions);
            }
            const std::string resolvedTypeName = compilerLLVM->ResolveTypeAlias(itemType.TypeName);
            bool genericType = false;
            for (auto* spec : specs->declarationSpecifier())
                if (auto* typeSpec = spec->typeSpecifier(); typeSpec != nullptr)
                    if (auto* generic = typeSpec->genericIdentifier(); generic != nullptr
                        && generic->genericTypeParameters() != nullptr)
                        genericType = true;
            if (namespaceName.empty() && genericType)
            {
                auto typeData = compilerLLVM->dataStructures.find(resolvedTypeName);
                if (typeData == compilerLLVM->dataStructures.end()
                    || typeData->second.StructType == nullptr || typeData->second.StructType->isOpaque())
                    continue;
            }
            const std::string name = QualifyName(namespaceName, getDirectDeclName(direct));
            if (compilerLLVM->GlobalVariableStorage(name) != nullptr)
                continue;
            itemType.VariableName = name;
            if (namespaceName.empty()
                && namespaceFunctionValueNames_.count(getDirectDeclName(direct)) == 0)
            {
                auto scannedType = itemType;
                const bool externalDeclOnly = itemType.external && item->initializer() == nullptr
                    && item->initializerList() == nullptr;
                if (itemType.external && !externalDeclOnly)
                    scannedType.external = false;
                const auto* token = direct->getStart();
                auto* input = token != nullptr ? token->getInputStream() : nullptr;
                compilerLLVM->scannedDefaultGlobals_.try_emplace(name,
                    LLVMBackend::ScannedDefaultGlobal{
                        scannedType,
                        token != nullptr ? token->getTokenIndex() : 0,
                        input != nullptr ? input->getSourceName() : std::string() });
                continue;
            }
            const bool externOnly = itemType.external && item->initializer() == nullptr
                && item->initializerList() == nullptr;
            auto* global = compilerLLVM->CreateGlobalVariable(itemType, nullptr, itemType.threadLocal,
                itemType.UserAlignValue, true, false, externOnly ? getDirectDeclName(direct) : name);
            if (itemType.IsArrayView)
            {
                auto& context = global->getContext();
                auto* length = new llvm::GlobalVariable(*global->getParent(), llvm::Type::getInt64Ty(context),
                    false, llvm::GlobalValue::InternalLinkage,
                    llvm::ConstantInt::getSigned(llvm::Type::getInt64Ty(context), -1),
                    global->getName() + ".raw_array_count");
                if (itemType.threadLocal)
                    length->setThreadLocalMode(llvm::GlobalVariable::GeneralDynamicTLSModel);
                global->setMetadata("cflat.array-view.length",
                    llvm::MDNode::get(context, llvm::ValueAsMetadata::get(length)));
                global->setMetadata("cflat.array-view.length-known",
                    llvm::MDNode::get(context, llvm::MDString::get(context, "0")));
            }
            global->setMetadata(externOnly ? "cflat.forward_external" : "cflat.forward_definition",
                llvm::MDNode::get(global->getContext(), {}));
        }
}

void ForwardRefScanner::ScanExternalDeclaration(CFlatParser::ExternalDeclarationContext* ctx, const std::string& namespaceName) {
        RequireRecursiveWalkHeadroom(compilerLLVM, ctx);
        if (auto annDef = ctx->annotationDefinition())
            ScanAnnotationDefinition(annDef);
        else if (auto ns = ctx->namespaceDefinition())
            ScanNamespace(ns, namespaceName);
        else if (auto func = ctx->functionDefinition())
            ScanFunctionDefinition(func, {}, namespaceName);
        else if (auto dataStruct = ctx->structDefinition())
            ScanStructDefinition(dataStruct, namespaceName);
        else if (auto classDef = ctx->classDefinition())
            ScanClassDefinition(classDef, namespaceName);
        else if (auto iface = ctx->interfaceDefinition())
            ScanInterfaceDefinition(iface, namespaceName);
        else if (auto usingDecl = ctx->usingDeclaration())
            ScanUsingDeclaration(usingDecl);
        else if (auto progDef = ctx->programDefinition())
            ScanProgramDefinition(progDef);
        else if (auto imp = ctx->importDeclaration())
        {
            if (imp->children.size() >= 2 && imp->children[1]->getText() == "program")
            {
                std::string alias = ImportProgramAlias(imp);
                ScanImportedProgramDefinition(alias);
            }
        }
        else if (auto* lfg = ctx->lockFieldGroup())
            ScanGlobalLockGroup(lfg, namespaceName);
        else if (auto* decl = ctx->declaration())
        {
            // A typedef declaration contributes a name to the type namespace before the
            // code-generation pass visits later signatures and declarations.
            auto* specs = decl->declarationSpecifiers();
            bool isTypedef = false;
            if (specs != nullptr)
                for (auto* spec : specs->declarationSpecifier())
                    if (auto* storage = spec->storageClassSpecifier();
                        storage != nullptr && storage->Typedef() != nullptr)
                        isTypedef = true;
            if (isTypedef && decl->initDeclaratorList() != nullptr)
            {
                auto type = ParseDeclarationSpecifiers(specs);
                std::string suffix = std::string(type.PointerDepth, '*');
                std::string target = type.TypeName + suffix;
                if (type.ArraySize != nullptr)
                {
                    suffix += "[" + type.ArraySize->getText() + "]";
                    target += "[" + type.ArraySize->getText() + "]";
                    for (auto* dim : type.ExtraArrayDims)
                    {
                        suffix += "[" + dim->getText() + "]";
                        target += "[" + dim->getText() + "]";
                    }
                }
                for (auto* item : decl->initDeclaratorList()->initDeclarator())
                {
                    auto* declarator = item->declarator();
                    auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
                    auto* id = LexicalDirectDeclaratorIdentifier(direct);
                    if (item->initializer() != nullptr || item->initializerList() != nullptr)
                        compilerLLVM->LogError("typedef declarations cannot have an initializer");
                    if (direct != nullptr && direct->assignmentExpression() != nullptr)
                        compilerLLVM->LogError(std::format(
                            "C-style array declaration '{}[{}]' is not allowed; use '{}[{}] {}'",
                            id != nullptr ? id->getText() : std::string("<anonymous>"),
                            direct->assignmentExpression()->getText(),
                            SpellType(*compilerLLVM, type),
                            direct->assignmentExpression()->getText(),
                            id != nullptr ? id->getText() : std::string("<anonymous>")));
                    if (declarator != nullptr
                        && (declarator->parameterTypeList() != nullptr
                            || declarator->identifierList() != nullptr))
                        compilerLLVM->LogError("typedef function declarators are not supported");
                    if (id != nullptr)
                    {
                        if (type.IsFunctionPointer && !type.Pointer && !type.IsArrayView
                            && !type.Rare.get().FuncPtrReturnTypeName.empty())
                        {
                            compilerLLVM->RegisterFunctionTypeAlias(id->getText(), type);
                            continue;
                        }
                        std::string baseName;
                        auto* lastSpec = LastDeclarationTypeSpecifier(specs->declarationSpecifier());
                        auto* typeSpec = lastSpec != nullptr ? lastSpec->typeSpecifier() : nullptr;
                        if (typeSpec != nullptr)
                            if (auto* genParams = GenericSpecOf(typeSpec, baseName))
                            {
                                const std::string targetSpelling = typeSpec->getText();
                                const bool genericDerived = scanTypeSubstitutions_.find(targetSpelling)
                                        != scanTypeSubstitutions_.end()
                                    || compilerLLVM->IsGenericDerivedTypeAlias(targetSpelling)
                                    || compilerLLVM->IsGenericDerivedTypeAlias(
                                        compilerLLVM->ResolveQualifiedName(targetSpelling));
                                RegisterGenericAlias(id->getText(), typeSpec, target, suffix,
                                    type.ConstMask, genericDerived, item, genParams);
                                continue;
                            }
                        compilerLLVM->RegisterTypeAlias(id->getText(), target);
                    }
                }
            }
            // Pre-register the enum so a signature (`int f(Dir d)`), a qualified spelling
            // (`Ns.Dir.Back`) and a member used before this declaration all resolve.
            if (auto* enumSpec = decl->enumSpecifier())
                compilerLLVM->RegisterEnumSpecifier(enumSpec, namespaceName, nullptr, {});
        }
        else if (auto expectErrDecl = ctx->expectErrorDeclaration())
        {
            // Bare-semicolon file-scope form (no inner declarations) is armed before
            // ProcessImports in LLVMBackend::Compile; leave that standing expectation
            // untouched here. Only the scoped-block form has declarations to scan.
            if (expectErrDecl->externalDeclaration().empty())
                return;
            // Set expectedError so errors during the scan are caught rather than aborting.
            std::string rawText = expectErrDecl->StringLiteral()->getText();
            size_t expectScope = compilerLLVM->ArmExpectScope(DequoteStringLiteral(rawText), SIZE_MAX);
            try
            {
                for (auto* nested : expectErrDecl->externalDeclaration())
                    ScanExternalDeclaration(nested, namespaceName);
            }
            catch (const ExpectedErrorReceived&)
            {
            }
            compilerLLVM->RestoreExpectScope(expectScope);
            return;
        }
        else if (auto* ifConst = ctx->ifConstDeclaration())
            MarkIfConstClassImplsUncertain(compilerLLVM, ifConst, namespaceName, {}, namespaceName);
        // if const declarations are otherwise skipped here; they are handled in MainListener
        // which has access to expression evaluation and can determine the taken branch
    }

void ForwardRefScanner::ScanNamespace(CFlatParser::NamespaceDefinitionContext* ctx, const std::string& parentNamespace) {
        RequireRecursiveWalkHeadroom(compilerLLVM, ctx);
        std::string namespaceName;
        for (auto* id : ctx->Identifier())
            namespaceName += (namespaceName.empty() ? "" : ".") + id->getText();
        if (!parentNamespace.empty())
            namespaceName = parentNamespace + "." + namespaceName;

        // Member signatures may reference sibling types unqualified (a struct param
        // declared earlier in the namespace) - make the namespace visible to GetType.
        auto* compiler = Compiler(ctx);
        LLVMBackend::NamespaceScope nsScope(compiler, namespaceName);
        for (auto* extDecl : ctx->externalDeclaration())
            ScanExternalDeclaration(extDecl, namespaceName);
    }

void ForwardRefScanner::PrepareWinrtClasses(antlr4::RuleContext* ctx, const std::string& namespaceName)
{
        if (auto* context = TreeAs<antlr4::ParserRuleContext>(ctx))
            RequireRecursiveWalkHeadroom(compilerLLVM, context);
        if (auto* tu = RuleAs<CFlatParser::TranslationUnitContext>(ctx))
        {
            for (auto* decl : tu->externalDeclaration())
                PrepareWinrtClasses(decl, namespaceName);
            return;
        }
        if (auto* ext = RuleAs<CFlatParser::ExternalDeclarationContext>(ctx))
        {
            if (auto* ns = ext->namespaceDefinition())
            {
                std::string nested;
                for (auto* id : ns->Identifier())
                    nested += (nested.empty() ? "" : ".") + id->getText();
                if (!namespaceName.empty()) nested = namespaceName + "." + nested;
                for (auto* decl : ns->externalDeclaration())
                    PrepareWinrtClasses(decl, nested);
            }
            else if (auto* cls = ext->classDefinition())
                PrepareWinrtClasses(cls, namespaceName);
            else if (auto* str = ext->structDefinition())
                PrepareWinrtClasses(str, namespaceName);
            return;
        }
        if (auto* cls = RuleAs<CFlatParser::ClassDefinitionContext>(ctx))
        {
            std::string typeName = cls->directDeclarator()->getText();
            if (!namespaceName.empty()) typeName = namespaceName + "." + typeName;
            if (Compiler(cls)->FindTypeAnnotation(typeName, "winrt") != nullptr)
            {
                auto bases = cls->baseSpecifier();
                if (bases.size() == 1)
                {
                    auto* compiler = Compiler(cls);
                    compiler->PrepareWinrtClass(typeName, BaseSpecifierName(bases[0]));
                    auto vtblName = typeName + "__" + BaseSpecifierName(bases[0]) + "_comvtbl";
                    if (MemberDeclarations(cls).empty())
                    {
                        LLVMBackend::DeclTypeAndValue lpVtbl;
                        lpVtbl.VariableName = "lpVtbl";
                        lpVtbl.TypeName = vtblName;
                        lpVtbl.Pointer = true;
                        LLVMBackend::DeclTypeAndValue refcount;
                        refcount.VariableName = "__refcount";
                        refcount.TypeName = "u32";
                        compiler->CreateStructType(typeName, { lpVtbl, refcount });
                    }
                }
            }
            for (auto* nested : MemberStructDefinitions(cls))
                PrepareWinrtClasses(nested, typeName);
            for (auto* nested : MemberClassDefinitions(cls))
                PrepareWinrtClasses(nested, typeName);
            return;
        }
        if (auto* str = RuleAs<CFlatParser::StructDefinitionContext>(ctx))
        {
            std::string typeName = str->directDeclarator()->getText();
            if (!namespaceName.empty()) typeName = namespaceName + "." + typeName;
            for (auto* nested : MemberStructDefinitions(str))
                PrepareWinrtClasses(nested, typeName);
            for (auto* nested : MemberClassDefinitions(str))
                PrepareWinrtClasses(nested, typeName);
        }
    }

std::string ForwardRefScanner::ResolveMemberTypeSpecifier(CFlatParser::MemberTypeSpecifierContext* ctx,
        uint32_t* constMask) {
        auto* compiler = Compiler(ctx);
        auto* ownerCtx = ctx->memberTypeOwner();
        std::vector<std::string> ownerParts{ ownerCtx->Identifier()->getText() };
        for (auto* part : ownerCtx->memberNameToken()) ownerParts.push_back(part->getText());
        std::string base;
        for (const auto& part : ownerParts)
            base += (base.empty() ? "" : ".") + part;
        std::string ownerText = base + ownerCtx->genericTypeParameters()->getText();
        if (ownerParts.size() >= 2)
        {
            std::string aliasOwnerSpelling;
            for (size_t i = 0; i + 1 < ownerParts.size(); ++i)
                aliasOwnerSpelling += (aliasOwnerSpelling.empty() ? "" : ".") + ownerParts[i];
            const std::string aliasOwner = compiler->ResolveTypeAlias(
                compiler->ResolveQualifiedName(aliasOwnerSpelling));
            if (aliasOwner != compiler->ResolveQualifiedName(aliasOwnerSpelling)
                || compiler->IsDataStructure(aliasOwner) || compiler->IsCxxForeignTypeRegistered(aliasOwner))
            {
                base = aliasOwner + "." + ownerParts.back();
                ownerText = base + ownerCtx->genericTypeParameters()->getText();
            }
        }
        const std::string spelledBase = base;
        std::vector<std::string> args;
        for (auto* entry : ownerCtx->genericTypeParameters()->typeParameterList()->typeParameterEntry())
            args.push_back(ResolveForwardTypeArg(entry));
        base = ResolveGenericTemplateSpellingAtUse(
            compiler, spelledBase, args, ownerCtx, spelledBase, false);
        compiler->CompleteCxxTemplateTypeArgs(base, args);
        std::string owner = MangleGenericInstance(*compiler, base, args);
        // Mirror of ScanUsingDeclaration's generic RHS: a CFlat template gets its shell (the main
        // pass queues the instantiation), a C++ specialization is requested for its layout.
        if (compiler->AnyGenericTypeTemplateNamed(base))
        {
            if (compiler->GetDataStructureType(owner) == nullptr)
            {
                compiler->CreateStructType(owner, {});
                LLVMBackend::TypeAndValue returnType{ .TypeName = owner };
                compiler->CreateFunctionDeclaration(owner, returnType, {});
            }
        }
        else
        {
            std::string cxxError;
            compiler->TryRequestCxxType(base, args, owner, cxxError);
            owner = compiler->ResolveTypeAlias(owner);
        }
        // Opportunistic like the rest of the scan: a member the scan cannot see keeps the
        // written text; the main pass reports.
        std::string resolvedBase = compiler->AnyGenericTypeTemplateNamed(base)
            ? compiler->ResolveGenericTemplateBase(base) : std::string{};
        std::string lastOwner, lastMember;
        for (auto* member : ctx->memberTypeMember())
        {
            lastOwner = owner;
            lastMember = member->memberNameToken()->getText();
            LLVMBackend::MemberTypeResult result;
            std::string next;
            if (member->genericTypeParameters() == nullptr)
                next = compiler->ResolveMemberType(owner, lastMember, result);
            else
            {
                std::vector<std::string> memberArgs;
                for (auto* entry : member->genericTypeParameters()->typeParameterList()->typeParameterEntry())
                    memberArgs.push_back(ResolveForwardTypeArg(entry));
                compiler->CompleteCxxTemplateTypeArgs(owner + "." + lastMember, memberArgs);
                if (compiler->IsCxxForeignTypeRegistered(owner))
                {
                    const std::string memberType = MangleGenericInstance(
                        *compiler, owner + "." + lastMember, memberArgs);
                    std::string cxxError;
                    if (compiler->TryRequestCxxMemberTemplateType(
                            owner, lastMember, memberArgs, memberType, cxxError))
                        next = compiler->ResolveTypeAlias(memberType);
                }
                else
                {
                    const std::string memberBase = compiler->ResolveGenericTemplateBase(owner + "." + lastMember);
                    if (compiler->AnyGenericTypeTemplateNamed(memberBase))
                        next = MangleGenericInstance(*compiler, memberBase, memberArgs);
                    else if (!resolvedBase.empty())
                    {
                        ScanTemplateAggregateAliases(owner, resolvedBase, args);
                        antlr4::ParserRuleContext* outerTemplate = nullptr;
                        if (auto it = scannedGenericAggregates_.find(resolvedBase);
                            it != scannedGenericAggregates_.end())
                            outerTemplate = it->second;
                        else
                            outerTemplate = compiler->MaterializeGenericStruct(resolvedBase);
                        auto* outerStruct = RuleAs<CFlatParser::StructDefinitionContext>(outerTemplate);
                        auto* outerClass = RuleAs<CFlatParser::ClassDefinitionContext>(outerTemplate);
                        CFlatParser::StructDefinitionContext* nestedStruct = nullptr;
                        CFlatParser::ClassDefinitionContext* nestedClass = nullptr;
                        if (outerStruct != nullptr)
                            for (auto* nested : MemberStructDefinitions(outerStruct))
                                if (nested->genericTypeParameters() != nullptr
                                    && nested->directDeclarator()->Identifier() != nullptr
                                    && nested->directDeclarator()->Identifier()->getText() == lastMember)
                                    nestedStruct = nested;
                        if (outerClass != nullptr)
                            for (auto* nested : MemberClassDefinitions(outerClass))
                                if (nested->genericTypeParameters() != nullptr
                                    && nested->directDeclarator()->Identifier() != nullptr
                                    && nested->directDeclarator()->Identifier()->getText() == lastMember)
                                    nestedClass = nested;
                        if (nestedStruct != nullptr || nestedClass != nullptr)
                        {
                            const std::string nestedBase = owner + "." + lastMember;
                            scannedGenericAggregates_[nestedBase] = nestedStruct != nullptr
                                ? static_cast<antlr4::ParserRuleContext*>(nestedStruct)
                                : static_cast<antlr4::ParserRuleContext*>(nestedClass);
                            if (auto ns = scannedGenericAggregateNs_.find(resolvedBase);
                                ns != scannedGenericAggregateNs_.end())
                                scannedGenericAggregateNs_[nestedBase] = ns->second;
                            const auto savedSubstitutions = scanTypeSubstitutions_;
                            auto* outerParams = outerStruct != nullptr
                                ? outerStruct->genericTypeParameters() : outerClass->genericTypeParameters();
                            if (outerParams != nullptr)
                            {
                                auto entries = outerParams->typeParameterList()->typeParameterEntry();
                                for (size_t i = 0; i < entries.size() && i < args.size(); ++i)
                                {
                                    auto* generic = entries[i]->typeSpecifier() != nullptr
                                        ? entries[i]->typeSpecifier()->genericIdentifier() : nullptr;
                                    if (generic != nullptr && generic->Identifier() != nullptr)
                                        scanTypeSubstitutions_[generic->Identifier()->getText()] = args[i];
                                }
                            }
                            const std::string nestedType = MangleGenericInstance(
                                *compiler, nestedBase, memberArgs);
                            if (ScanTemplateAggregateAliases(
                                    nestedType, nestedBase, memberArgs, false))
                            {
                                next = nestedType;
                                if (compiler->GetDataStructureType(nestedType) == nullptr)
                                {
                                    compiler->CreateStructType(nestedType, {});
                                    LLVMBackend::TypeAndValue returnType{ .TypeName = nestedType };
                                    compiler->CreateFunctionDeclaration(nestedType, returnType, {});
                                }
                            }
                            scanTypeSubstitutions_ = savedSubstitutions;
                        }
                    }
                }
                result = next.empty() ? LLVMBackend::MemberTypeResult::NotFound
                                      : LLVMBackend::MemberTypeResult::Found;
            }
            if (next.empty() && !resolvedBase.empty()
                && ScanTemplateAggregateAliases(owner, resolvedBase, args))
                next = compiler->ResolveMemberType(owner, lastMember, result);
            if (next.empty() && result == LLVMBackend::MemberTypeResult::NotFound)
                next = MainListener::ResolveFunctionTypeAliasMember(
                    compiler, owner, lastMember, &result);
            if (next.empty()) return ctx->getText();
            resolvedBase.clear();
            owner = next;
        }
        if (constMask != nullptr && !lastMember.empty())
            *constMask = compiler->ResolveTypeAliasConstMask(lastOwner + "." + lastMember);
        return owner;
}

bool ForwardRefScanner::ScanTemplateAggregateAliases(const std::string& owner, const std::string& base,
                                                     const std::vector<std::string>& args, bool scanSignatures) {
        auto* compiler = compilerLLVM;
        // A template of this file was recorded by the name scan; an imported (core) one is
        // materialized from its cached source.
        antlr4::ParserRuleContext* templateCtx = nullptr;
        if (auto it = scannedGenericAggregates_.find(base); it != scannedGenericAggregates_.end())
            templateCtx = it->second;
        else if (auto* sd = compiler->MaterializeGenericStruct(base))
            templateCtx = sd;
        else
            templateCtx = compiler->MaterializeGenericClass(base);
        auto* structCtx = RuleAs<CFlatParser::StructDefinitionContext>(templateCtx);
        auto* classCtx = RuleAs<CFlatParser::ClassDefinitionContext>(templateCtx);
        if (structCtx == nullptr && classCtx == nullptr) return false;
        auto* generic = structCtx != nullptr ? structCtx->genericTypeParameters()
                                             : classCtx->genericTypeParameters();
        if (generic == nullptr) return false;
        // Plain `<T, U>` parameter lists only: a value or pack parameter is left to the main pass.
        std::vector<std::string> params;
        for (auto* entry : generic->typeParameterList()->typeParameterEntry())
        {
            auto* gid = entry->typeSpecifier() != nullptr ? entry->typeSpecifier()->genericIdentifier() : nullptr;
            if (entry->valueParameterDeclaration() != nullptr || entry->Ellipsis() != nullptr
                || gid == nullptr || gid->genericTypeParameters() != nullptr)
                return false;
            params.push_back(gid->Identifier()->getText());
        }
        if (params.size() != args.size()) return false;
        // A signature that names its own template (R<R<T>>* in R<T>) adds an owner per level. The scan
        // does not evaluate `if const`, so it only stops; instantiation reports a really endless one.
        const auto ownerChain = GenericTemplateState::Extend(provisionalAliasChain_, base, args);
        if (!GenericTemplateState::WithinLimits(*ownerChain, GenericTemplateState::kMaxGrownTypes)) return false;
        if (std::none_of(provisionalAliasOwners_.begin(), provisionalAliasOwners_.end(),
                         [&](const auto& seen) { return seen.owner == owner; }))
        {
            // The scan is breadth first: two growing uses per body double the owners at every level.
            constexpr size_t kMaxGrownOwners = 2048;
            if (ownerChain->grown > 2 && ++provisionalGrownOwners_ > kMaxGrownOwners) return false;
            provisionalAliasOwners_.push_back({ owner, base, args, ownerChain });
        }
        llvm::SaveAndRestore chainScope(provisionalAliasChain_, ownerChain);
        std::string ns;
        if (auto it = scannedGenericAggregateNs_.find(base); it != scannedGenericAggregateNs_.end())
            ns = it->second;
        else if (auto it = compiler->gts.genericTemplateNamespace.find(base);
                 it != compiler->gts.genericTemplateNamespace.end())
            ns = it->second;
        auto saved = scanTypeSubstitutions_;
        for (size_t i = 0; i < args.size(); i++)
            scanTypeSubstitutions_[params[i]] = args[i];
        {
            // Alias targets name the template's namespace siblings first (`using Id = Payload;`).
            LLVMBackend::NamespaceScope nsScope(compiler, ns);
            LLVMBackend::AliasScopeGuard aliasScope(compiler);
            auto savedNs = std::exchange(provisionalAliasNs_, ns);
            ScanAggregateAliases(structCtx != nullptr ? structCtx->aggregateMember()
                                                      : classCtx->aggregateMember());
            if (scanSignatures)
            {
                auto scanFunction = [&](CFlatParser::FunctionDefinitionContext* function)
                {
                    if (function == nullptr || function->genericTypeParameters() != nullptr) return;
                    if (function->declarationSpecifiers() != nullptr)
                        ParseDeclarationSpecifiers(function->declarationSpecifiers());
                    ParseParameterTypeList(function->parameterTypeList());
                    ScanGenericTypeUses(function);
                };
                auto functions = structCtx != nullptr ? MemberFunctionDefinitions(structCtx)
                                                      : MemberFunctionDefinitions(classCtx);
                for (auto* function : functions) scanFunction(function);
                auto lockGroups = structCtx != nullptr ? MemberLockFieldGroups(structCtx)
                                                       : MemberLockFieldGroups(classCtx);
                for (auto* group : lockGroups)
                    for (auto* function : group->functionDefinition()) scanFunction(function);
            }
            provisionalAliasNs_ = std::move(savedNs);
            compiler->SaveAggregateAliasScope(owner, /*provisional*/ true);
        }
        scanTypeSubstitutions_ = std::move(saved);
        return true;
}

void ForwardRefScanner::RefreshProvisionalAggregateAliases() {
        // A record alias target (`using Id = Payload;`, `Later<Payload>`) is only a known type once
        // ScanExternalDeclaration registered its shell; re-collect each still-provisional frame.
        for (size_t i = 0; i < provisionalAliasOwners_.size(); ++i)
        {
            const auto entry = provisionalAliasOwners_[i];
            if (compilerLLVM->provisionalAggregateAliasScopes_.count(entry.owner) != 0)
            {
                // The owner's scan runs under its ancestors, so its new owners extend its chain.
                llvm::SaveAndRestore chainScope(provisionalAliasChain_, entry.chain->parent);
                ScanTemplateAggregateAliases(entry.owner, entry.base, entry.args, /*scanSignatures*/ true);
            }
        }
}
