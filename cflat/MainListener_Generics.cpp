#include "MainListener.h"
#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/SaveAndRestore.h>

namespace {
// Names the template's own file (and the instantiation) when that body lives in another file.
void SetTemplateBodyOrigin(LLVMBackend* backend, const antlr4::ParserRuleContext* tmpl,
    const std::string& templateName, const std::vector<std::string>& typeArgs,
    GenericTemplateState::ActiveInstantiationOrigin& origin)
{
    origin.bodyFile = LLVMBackend::TemplateBodyFileName(tmpl);
    if (!origin.valid || origin.bodyFile == origin.file) { origin.bodyFile.clear(); return; }
    origin.note = backend->TemplateInstantiationNote(templateName, typeArgs,
        origin.file, origin.line, origin.column);
}

// The drain body has early 'continue's, so the previous origin is restored by a scope guard.
struct ActiveOriginScope
{
    GenericTemplateState::ActiveInstantiationOrigin* slot_;
    GenericTemplateState::ActiveInstantiationOrigin saved_;
    ActiveOriginScope(GenericTemplateState::ActiveInstantiationOrigin* slot,
                      GenericTemplateState::ActiveInstantiationOrigin next)
        : slot_(slot), saved_(std::move(*slot)) { *slot_ = std::move(next); }
    ~ActiveOriginScope() { *slot_ = std::move(saved_); }
    ActiveOriginScope(const ActiveOriginScope&) = delete;
    ActiveOriginScope& operator=(const ActiveOriginScope&) = delete;
};
struct ActiveEnumSpecializationScope
{
    std::string* slot_;
    std::string saved_;
    ActiveEnumSpecializationScope(std::string* slot, std::string next)
        : slot_(slot), saved_(std::move(*slot)) { *slot_ = std::move(next); }
    ~ActiveEnumSpecializationScope() { *slot_ = std::move(saved_); }
    ActiveEnumSpecializationScope(const ActiveEnumSpecializationScope&) = delete;
    ActiveEnumSpecializationScope& operator=(const ActiveEnumSpecializationScope&) = delete;
};
struct LocalEnumScopeParkGuard
{
    std::vector<std::string>* slot_;
    std::vector<std::string> saved_;
    explicit LocalEnumScopeParkGuard(std::vector<std::string>* slot)
        : slot_(slot), saved_(std::move(*slot)) { slot_->clear(); }
    ~LocalEnumScopeParkGuard() { *slot_ = std::move(saved_); }
    LocalEnumScopeParkGuard(const LocalEnumScopeParkGuard&) = delete;
    LocalEnumScopeParkGuard& operator=(const LocalEnumScopeParkGuard&) = delete;
};

static std::vector<size_t> GenericParameterArgumentMap(
        const std::vector<CFlatParser::ParameterDeclarationContext*>& parameters,
        const std::vector<LLVMBackend::NamedVariable>& arguments,
        CFlatParser::ArgumentExpressionListContext* argList, bool variadic)
{
    const size_t missing = std::numeric_limits<size_t>::max();
    std::vector<size_t> map(parameters.size(), missing);
    if (argList == nullptr)
    {
        for (size_t i = 0; i < parameters.size() && i < arguments.size(); ++i)
            map[i] = i;
        return map;
    }

    const auto expressions = argList->argumentNamedExpression();
    if (arguments.size() < expressions.size()) return map;
    const size_t prefix = arguments.size() - expressions.size();
    if (prefix > parameters.size()) return map;

    std::vector<LLVMBackend::TypeAndValue> targets(parameters.size());
    std::vector<cflat_cinterop::RawDefaultArg> defaults(parameters.size());
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        auto* declarator = parameters[i]->declarator();
        targets[i].VariableName = declarator != nullptr
            ? getDirectDeclName(declarator->directDeclarator()) : std::string{};
        if (parameters[i]->initializer() != nullptr)
            defaults[i].kind = "nonconst";
        if (i < prefix) map[i] = i;
    }

    std::vector<std::string> names;
    names.reserve(expressions.size());
    for (auto* expression : expressions)
        names.push_back(expression->Identifier() != nullptr
            ? expression->Identifier()->getText() : std::string{});
    if (std::all_of(names.begin(), names.end(), [](const std::string& name) {
            return name.empty();
        }))
    {
        for (size_t i = 0; i < expressions.size() && prefix + i < parameters.size(); ++i)
            map[prefix + i] = prefix + i;
        return map;
    }
    const auto binding = LLVMBackend::ComputeArgumentPositions(
        names, targets, variadic, prefix, &defaults);
    if (!binding.Ok) return map;
    for (size_t i = 0; i < binding.PosMap.size(); ++i)
    {
        const int64_t parameter = binding.PosMap[i];
        if (parameter >= 0 && static_cast<size_t>(parameter) < map.size())
            map[parameter] = prefix + i;
    }
    return map;
}

}



bool MainListener::ValidateGenericArgumentKinds(const std::string& templateName,
    const std::vector<std::string>& typeParams, const std::vector<std::string>& valueParams,
    const std::vector<std::string>& typeArgs)
{
    // A refused value argument is reported at the use that instantiated the template, not its declaration.
    const auto& origin = compilerLLVM->gts.activeInstantiationOrigin;
    std::optional<LLVMBackend::ReportingFileScope> atUse;
    if (origin.valid) atUse.emplace(compilerLLVM, origin.file, origin.line, origin.column);
    bool valid = true;
    for (size_t i = 0; i < typeParams.size() && i < typeArgs.size(); i++)
    {
        std::string valueType = i < valueParams.size() ? valueParams[i] : std::string{};
        bool expectsValue = !valueType.empty();
        bool isValue = IsDecimalIntegerSpelling(typeArgs[i]);
        if (expectsValue != isValue)
        {
            Compiler()->LogError(std::format(
                "generic argument for {} parameter '{}' in template '{}' has the wrong kind; expected a {}",
                expectsValue ? "value" : "type", typeParams[i], templateName,
                expectsValue ? "compile-time value" : "type"));
            valid = false;
            continue;
        }
        if (!expectsValue) continue;

        int64_t value = ParseValueArg(typeArgs[i]);
        auto* llvmType = Compiler()->GetType(LLVMBackend::TypeAndValue{ .TypeName = valueType });
        unsigned bits = llvmType != nullptr && llvmType->isIntegerTy()
            ? llvmType->getIntegerBitWidth() : 0;
        bool unsignedType = LLVMBackend::TypeAndValue{ .TypeName = valueType }.IsUnsignedInteger() != -1;
        bool inRange = bits != 0;
        // A written minus is a negative value; a positive spelling that reads negative is a u64 above INT64_MAX.
        const bool negativeSpelling = !typeArgs[i].empty() && typeArgs[i][0] == '-';
        bool beyondSigned = false;
        if (inRange && valueType == "bool") inRange = value == 0 || value == 1;
        else if (inRange && unsignedType)
            inRange = !negativeSpelling && (bits >= 64 || static_cast<uint64_t>(value) < (uint64_t{1} << bits));
        else if (inRange && bits < 64)
        {
            int64_t minValue = -(int64_t{1} << (bits - 1));
            int64_t maxValue = (int64_t{1} << (bits - 1)) - 1;
            inRange = value >= minValue && value <= maxValue;
        }
        else if (inRange && value < 0 && !negativeSpelling) { beyondSigned = true; inRange = false; }  // no i64 room above INT64_MAX
        if (!inRange && beyondSigned)
        {
            Compiler()->LogError(std::format(
                "value argument '{}' does not fold to an integer of type '{}' for parameter '{}' in template '{}'",
                typeArgs[i], valueType, typeParams[i], templateName));
            valid = false;
        }
        else if (!inRange)
        {
            Compiler()->LogError(std::format(
                "value argument '{}' is outside the range of '{}' for parameter '{}' in template '{}'",
                typeArgs[i], valueType, typeParams[i], templateName));
            valid = false;
        }
    }
    return valid;
}


void MainListener::InstantiateGenericInterface(const std::string& baseName, const std::string& mangledName,
                                     const std::unordered_map<std::string, std::string>& substitutions,
                                     const std::unordered_map<std::string, std::vector<std::string>>& packSubstitutions,
                                     const std::unordered_map<std::string, std::string>& valueSubstitutions) {
        // The INSTANCE exists from here on, so its implementor set is enumerable even though the
        // template's never is. Recorded before the dedupe return - a repeat call is still an
        // instantiation of the same concrete name.
        compilerLLVM->RecordCertainInstantiatedInterface(mangledName);
        if (instantiatedInterfaces.count(mangledName)) return;
        instantiatedInterfaces.insert(mangledName);
        compilerLLVM->interfaceKinds_.insert(mangledName);
        auto kindRecorded = llvm::make_scope_exit([&] { compilerLLVM->interfaceKinds_.erase(mangledName); });

        auto templateIt = genericInterfaceTemplates.find(baseName);
        if (templateIt == genericInterfaceTemplates.end()) return;

        auto* ctx = compilerLLVM->MaterializeGenericInterface(baseName);
        if (!ctx) return;

        TemplateNamespaceScope nsScope(compilerLLVM, baseName);

        // Apply substitutions to instantiate the interface methods
        auto savedSubst = activeTypeSubstitutions;
        auto savedValueSubst = activeValueSubstitutions;
        auto savedPackSubst = activePackSubstitutions;
        GenericValueMacroScope valueMacros(compilerLLVM);
        valueMacros.Park(savedValueSubst);
        activeTypeSubstitutions = TypeSubstitutionMap{};
        activeValueSubstitutions.clear();
        activePackSubstitutions.clear();
        for (const auto& [k, v] : substitutions)
        {
            activeTypeSubstitutions.Bind(k, v);
        }
        for (const auto& [k, v] : packSubstitutions)
        {
            activePackSubstitutions[k] = v;
        }
        for (const auto& [k, v] : valueSubstitutions)
        {
            activeValueSubstitutions[k] = v;
            // The declared type of the template's value parameter named k ("" when k is a type parameter).
            std::string declared;
            const auto& ifaceNames = genericInterfaceTypeParams[baseName];
            const auto& ifaceTypes = genericInterfaceValueParams[baseName];
            for (size_t i = 0; i < ifaceNames.size() && i < ifaceTypes.size() && declared.empty(); ++i)
                if (ifaceNames[i] == k) declared = ifaceTypes[i];
            valueMacros.Bind(k, v, declared);
        }

        // Resolve and materialize generic parents after the child substitutions are active.
        // BaseSpecifierName intentionally drops the parent's type arguments, so passing that
        // bare name to CreateInterfaceDefinition loses the concrete parent instance.
        std::vector<std::string> parentNames;
        for (auto* spec : ctx->baseSpecifier())
        {
            std::string parentBase = Compiler()->ResolveGenericBaseAlias(BaseSpecifierName(spec));
            if (spec->genericTypeParameters() == nullptr)
            {
                parentNames.push_back(Compiler()->ResolveInterfaceName(parentBase));
                continue;
            }

            std::vector<std::string> parentArgs;
            for (auto* entry : spec->genericTypeParameters()->typeParameterList()->typeParameterEntry())
                parentArgs.push_back(ResolveTypeArgEntry(entry));
            ResolveEnumTypeArguments(parentArgs);
            std::string parentMangled = MangledGenericName(parentBase, parentArgs);
            parentNames.push_back(parentMangled);

            auto parentIt = genericInterfaceTemplates.find(parentBase);
            if (parentIt != genericInterfaceTemplates.end())
            {
                std::unordered_map<std::string, std::string> parentSubst;
                std::unordered_map<std::string, std::vector<std::string>> parentPackSubst;
                const auto& parentParams = genericInterfaceTypeParams[parentBase];
                const auto& parentValueParams = genericInterfaceValueParams[parentBase];
                auto packIt = genericInterfacePackIndex.find(parentBase);
                size_t packIndex = packIt != genericInterfacePackIndex.end()
                    ? packIt->second : std::string::npos;
                std::unordered_map<std::string, std::string> parentValueSubst;
                if (packIndex == std::string::npos)
                {
                    for (size_t i = 0; i < parentParams.size() && i < parentArgs.size(); i++)
                    {
                        if (i < parentValueParams.size() && !parentValueParams[i].empty())
                            parentValueSubst[parentParams[i]] = parentArgs[i];
                        else
                            parentSubst[parentParams[i]] = parentArgs[i];
                    }
                }
                else
                {
                    for (size_t i = 0; i < packIndex && i < parentArgs.size(); i++)
                        parentSubst[parentParams[i]] = parentArgs[i];
                    parentPackSubst[parentParams[packIndex]] =
                        std::vector<std::string>(parentArgs.begin() + packIndex, parentArgs.end());
                }
                InstantiateGenericInterface(parentBase, parentMangled, parentSubst, parentPackSubst,
                                            parentValueSubst);
            }
        }

        // The method table does not exist yet: until it does, an instance the signatures name is only laid out.
        llvm::SaveAndRestore building(signaturesOnly_, true);

        // Entered after the substitutions are installed: this instantiation must re-evaluate the
        // if-const conditions under its own T, not reuse another instantiation's branch selection.
        ResolvedInterfaceMembersScope memberScope(resolvedInterfaceMembers_, (const void*)ctx);

        std::vector<LLVMBackend::InterfaceMethod> methods;
        std::vector<CFlatParser::InterfaceMethodContext*> defaultMethods;
        auto implementationUsesCoreUnique = [&](const std::string& methodName, size_t paramIndex) {
            auto functionIt = compilerLLVM->functionTable.find(methodName);
            if (functionIt == compilerLLVM->functionTable.end()) return false;
            for (const auto& [implName, data] : compilerLLVM->dataStructures)
            {
                if (std::find(data.Interfaces.begin(), data.Interfaces.end(), mangledName)
                    == data.Interfaces.end())
                    continue;
                for (const auto& symbol : functionIt->second)
                {
                    if (symbol.Parameters.size() <= paramIndex + 1
                        || symbol.Parameters[0].TypeName != implName)
                        continue;
                    if (compilerLLVM->IsCoreUniqueType(symbol.Parameters[paramIndex + 1].TypeName))
                        return true;
                }
            }
            return false;
        };
        for (auto method : InterfaceMethods(ctx))
        {
            if (RejectVariadicInterfaceMethod(mangledName, method)) continue;
            LLVMBackend::InterfaceMethod m;
            m.ReturnType = ParseDeclarationSpecifiers(method->declarationSpecifiers());
            m.IsConst = method->trailingConst() != nullptr;
            m.Name = getInterfaceMethodName(method);
            auto declParams = ParseParameterTypeList(method->parameterTypeList());
            for (const auto& p : declParams)
            {
                auto tv = p;
                if (compilerLLVM->IsCoreUniqueType(tv.TypeName)
                    && tv.Pointer && !tv.ElemPointer && !tv.IsInterface
                    && implementationUsesCoreUnique(m.Name, m.Parameters.size()))
                {
                    std::string uniqueType = MangledGenericName("unique", { tv.TypeName });
                    QueueGenericInstantiation("unique", { tv.TypeName }, uniqueType);
                    tv.TypeName = uniqueType;
                    tv.Pointer = false;
                    tv.ElemPointer = false;
                    tv.PointerDepth = 0;
                    tv.IsMove = true;
                }
                m.Parameters.push_back(tv);
                if (p.DefaultValue != nullptr)
                    m.DefaultWrapperName = InterfaceDefaultWrapperFunctionName(mangledName, m.Name);
            }
            if (!m.DefaultWrapperName.empty()) defaultMethods.push_back(method);
            methods.push_back(std::move(m));
        }

        auto fields = ParseInterfaceFields(ctx);
        Compiler()->CreateInterfaceDefinition(mangledName, parentNames, methods, fields);
        signaturesOnly_ = building.get();
        // Built once, so its wrappers may be emitted from a layout step.
        llvm::SaveAndRestore emits(compilerLLVM->layoutStepActive, false);
        for (auto* method : defaultMethods)
            GenerateInterfaceDefaultParamOverloads(mangledName, method);

        activeTypeSubstitutions = savedSubst;
        activeValueSubstitutions = savedValueSubst;
        activePackSubstitutions = savedPackSubst;
        valueMacros.Restore();
    }

std::string MainListener::GenericMemberTemplateOwner(
        const std::string& baseName, CFlatParser::FunctionDefinitionContext* tmplCtx) {
        size_t dot = baseName.rfind('.');
        if (dot == std::string::npos || tmplCtx == nullptr) return {};
        std::string owner = baseName.substr(0, dot);
        size_t candidateIndex = 0;
        if (auto it = genericFunctionTemplates.find(baseName); it != genericFunctionTemplates.end())
        {
            auto context = std::find(it->second.begin(), it->second.end(), tmplCtx);
            if (context != it->second.end())
                candidateIndex = static_cast<size_t>(context - it->second.begin());
        }
        const std::string candidateKey =
            GenericTemplateState::GenericFunctionCandidateKey(baseName, candidateIndex);
        // Struct nesting and namespace nesting share ONE dotted key space, so the prefix alone
        // cannot say which this is. The RECORDED declaring namespace can: when it equals the
        // prefix, "Ov.f" is a FREE template in `namespace Ov`, never a method on `struct Ov`.
        if (Compiler()->IsGenericFunctionKeyInNamespace(candidateKey, owner))
            return {};
        return Compiler()->IsDataStructure(owner) ? owner : std::string{};
    }

void MainListener::BindGenericOwnerSubstitutions(
        const std::string& owner, GenericValueMacroScope& valueMacros) {
        std::unordered_set<std::string> visited;
        std::vector<std::pair<std::string, std::vector<std::string>>> ownerBindings;
        for (std::string current = owner; !current.empty() && visited.insert(current).second; )
        {
            std::string ownerBase;
            std::vector<std::string> ownerArgs;
            auto instance = compilerLLVM->gts.genericAggregateInstances.find(current);
            if (instance != compilerLLVM->gts.genericAggregateInstances.end())
            {
                ownerBase = instance->second.templateName;
                ownerArgs = instance->second.typeArgs;
            }
            else
            {
                ownerBase = MangledBase(current);
                auto ownerParams = genericStructTypeParams.find(ownerBase);
                if (ownerParams != genericStructTypeParams.end())
                {
                    ownerArgs.reserve(ownerParams->second.size());
                    for (size_t i = 0; i < ownerParams->second.size(); ++i)
                        ownerArgs.push_back(MangledGenericArgument(*compilerLLVM, current, i));
                }
            }

            if (!ownerBase.empty()
                && std::none_of(ownerArgs.begin(), ownerArgs.end(),
                    [](const std::string& arg) { return arg.empty(); })
                && MangleGenericInstance(*compilerLLVM, ownerBase, ownerArgs) == current)
                ownerBindings.emplace_back(ownerBase, std::move(ownerArgs));

            auto parent = aggregateParentScopes_.find(current);
            if (parent == aggregateParentScopes_.end() || parent->second == current) break;
            current = parent->second;
        }
        for (auto binding = ownerBindings.rbegin(); binding != ownerBindings.rend(); ++binding)
        {
            auto ownerParams = genericStructTypeParams.find(binding->first);
            if (ownerParams == genericStructTypeParams.end()) continue;
            const auto& ownerValueParams = genericStructValueParams[binding->first];
            auto ownerPackIt = genericStructPackIndex.find(binding->first);
            size_t ownerPackIdx = ownerPackIt != genericStructPackIndex.end()
                ? ownerPackIt->second : std::string::npos;
            for (size_t i = 0; i < ownerParams->second.size() && i < binding->second.size(); ++i)
            {
                const std::string& param = ownerParams->second[i];
                if (i == ownerPackIdx)
                {
                    activePackSubstitutions[param] = std::vector<std::string>(
                        binding->second.begin() + i, binding->second.end());
                    if (!activePackSubstitutions[param].empty())
                        activeTypeSubstitutions.Bind(param, activePackSubstitutions[param].front());
                    break;
                }
                if (i < ownerValueParams.size() && !ownerValueParams[i].empty())
                {
                    activeValueSubstitutions[param] = binding->second[i];
                    valueMacros.Bind(param, binding->second[i], ownerValueParams[i]);
                }
                else activeTypeSubstitutions.Bind(param, binding->second[i]);
            }
        }
    }

std::string MainListener::GenericMethodOwner(
        const std::string& baseName, CFlatParser::FunctionDefinitionContext* tmplCtx) {
        if (tmplCtx == nullptr || isFunctionStatic(tmplCtx)) return {};
        return GenericMemberTemplateOwner(baseName, tmplCtx);
}

std::string MainListener::GenericMethodTemplateKey(const std::string& receiverType, const std::string& methodName) {
        if (receiverType.empty() || methodName.empty())
            return {};
        std::string key = receiverType + "." + methodName;
        auto templates = genericFunctionTemplates.find(key);
        if (templates == genericFunctionTemplates.end()) return {};
        for (size_t index = 0; index < templates->second.size(); ++index)
        {
            auto* context = compilerLLVM->MaterializeGenericFunction(key, index);
            if (context != nullptr && GenericMemberTemplateOwner(key, context) == receiverType)
                return key;
        }
        return {};
    }

static bool IsFollowedByToken(CFlatParser::PostfixExpressionContext* ctx, antlr4::tree::ParseTree* child,
                              size_t tokenType) {
        // The postfix walk hands over the identifier INSIDE a memberNameToken rule, so a
        // qualified member (`c10.IntArrayRef`) is matched through its wrapping rule node.
        const auto& children = ctx->children;
        for (size_t i = 0; i + 1 < children.size(); i++)
        {
            bool match = children[i] == child;
            if (!match)
                if (auto* rule = TreeAs<antlr4::RuleContext>(children[i]);
                    rule != nullptr && !rule->children.empty())
                    match = rule->children.front() == child;
            if (!match) continue;
            auto* next = TreeAs<antlr4::tree::TerminalNode>(children[i + 1]);
            return next != nullptr && next->getSymbol()->getType() == tokenType;
        }
        return false;
    }

bool MainListener::IsFollowedByDot(CFlatParser::PostfixExpressionContext* ctx, antlr4::tree::ParseTree* child) {
        return IsFollowedByToken(ctx, child, CFlatParser::Dot);
    }

bool MainListener::IsFollowedByCall(CFlatParser::PostfixExpressionContext* ctx, antlr4::tree::ParseTree* child) {
        return IsFollowedByToken(ctx, child, CFlatParser::LeftParen);
    }

/*
 * Per template parameter, whether its declared type names one of the function's type parameters
 * (`T v`, `T* p`, `Box<T> b`): read from the type-name nodes of its declaration specifiers.
 * Those keep today's C++ const deduction; a concrete `F* p` judges a const result like any CFlat
 * parameter. A variadic tail past the record keeps the exemption.
 */
void MainListener::RecordGenericParameterTypeParams(const std::string& mangledName,
        CFlatParser::FunctionDefinitionContext* tmplCtx, const std::vector<std::string>& typeParams,
        const std::vector<std::string>& valueParams) {
        auto& record = compilerLLVM->gts.genericFunctionParamTypeParams;
        record.erase(mangledName);
        auto* typeList = tmplCtx->parameterTypeList();
        if (typeList == nullptr || typeList->parameterList() == nullptr) return;
        std::unordered_set<std::string> typeNames;
        for (size_t i = 0; i < typeParams.size(); ++i)
            if (i >= valueParams.size() || valueParams[i].empty()) typeNames.insert(typeParams[i]);
        std::function<bool(antlr4::tree::ParseTree*)> namesTypeParam = [&](antlr4::tree::ParseTree* node) {
            antlr4::tree::TerminalNode* name = nullptr;
            if (auto* generic = RuleAs<CFlatParser::GenericIdentifierContext>(node))
                name = generic->Identifier();
            else if (auto* typedefName = RuleAs<CFlatParser::TypedefNameContext>(node))
                name = typedefName->Identifier();
            if (name != nullptr && typeNames.count(name->getText()) != 0) return true;
            for (auto* child : node->children)
                if (namesTypeParam(child)) return true;
            return false;
        };
        std::string flags;
        for (auto* parameter : typeList->parameterList()->parameterDeclaration())
            flags += parameter->declarationSpecifiers() != nullptr
                && !namesTypeParam(parameter->declarationSpecifiers()) ? '0' : '1';
        record[mangledName] = std::move(flags);
    }

std::string MainListener::InstantiateGenericFunction(const std::string& baseName,
        const std::vector<std::string>& spelledArgs, size_t candidateIndex) {
        if (StackBytesRemaining() < kMinStackHeadroomBytes)
            Compiler()->LogError("generic instantiation is nested too deeply; split it into named temporaries");
        // A body that instantiates the same function with deeper type arguments (gf<list<T>> inside
        // gf<T>) never ends, and each level is too small for the stack check: refuse at the limit.
        const auto chain = GenericTemplateState::Extend(activeFunctionChain_, baseName, spelledArgs);
        Compiler()->CheckGenericNestingLimit(chain, GenericTemplateState::kMaxGrownFunctions);
        llvm::SaveAndRestore functionChainScope(activeFunctionChain_, chain);
        std::vector<std::string> typeArgs = spelledArgs;
        ResolveEnumTypeArguments(typeArgs);
        if (genericFunctionTemplates.count(baseName) != 0
            && HasLongDoubleTypeArgument(typeArgs)
            && !compilerLLVM->IsCInteropLongDoubleSupported())
            compilerLLVM->LogError(compilerLLVM->CInteropLongDoubleRefusal());
        std::string mangledName = MangledGenericName(baseName, typeArgs);
        auto templateIt = genericFunctionTemplates.find(baseName);
        if (templateIt == genericFunctionTemplates.end()
            || candidateIndex >= templateIt->second.size()) return {};
        const std::string candidateKey =
            GenericTemplateState::GenericFunctionCandidateKey(baseName, candidateIndex);
        const auto typeParamsIt = genericFunctionTypeParams.find(candidateKey);
        const auto& typeParams = typeParamsIt != genericFunctionTypeParams.end()
            ? typeParamsIt->second : genericFunctionTypeParams[baseName];
        FillGenericValueDefaults(*Compiler(), candidateKey, typeParams.size(), typeArgs);
        if (templateIt->second.size() > 1)
            mangledName += "__genovl" + std::to_string(candidateIndex);
        compilerLLVM->gts.NoteMangledArityHint(mangledName, typeArgs.size());
        if (instantiatedGenericFunctions.count(mangledName)) return mangledName;
        instantiatedGenericFunctions.insert(mangledName);
        ActiveEnumSpecializationScope enumSpecializationScope(
            &compilerLLVM->activeGenericEnumSpecialization_,
            compilerLLVM->gts.instantiatedGenericFunctions.count(mangledName) != 0
                ? mangledName : std::string{});
        LocalEnumScopeParkGuard localEnumScopeGuard(&compilerLLVM->activeLocalEnumScopes_);

        auto* tmplCtx = compilerLLVM->MaterializeGenericFunction(baseName, candidateIndex);
        if (!tmplCtx) return {};

        // Generic FUNCTIONS do not go through pendingInstantiations, so publish the same origin
        // here: a body type that fails on a substituted array view is reported at the call.
        GenericTemplateState::ActiveInstantiationOrigin fnOrigin;
        {
            const auto& outer = compilerLLVM->gts.activeInstantiationOrigin;
            fnOrigin.templateName = baseName;
            const bool macroCall = compilerLLVM->IsCxxMacroFunctionTemplate(baseName);
            // A macro called from a user-written generic body reports its own line there; only a
            // macro expanded inside another macro keeps the outer use site.
            if (outer.valid && (!macroCall || outer.macroExpansion))
            {
                // Instantiated from inside another template body: keep the site the user wrote.
                fnOrigin.file = outer.file;
                fnOrigin.line = outer.line;
                fnOrigin.column = outer.column;
            }
            else
            {
                fnOrigin.file = compilerLLVM->sourceFileName;
                fnOrigin.line = compilerLLVM->currentLine;
                fnOrigin.column = compilerLLVM->currentColumn;
            }
            fnOrigin.valid = !fnOrigin.file.empty();
            fnOrigin.macroExpansion = macroCall;
            for (const auto& arg : typeArgs)
                if (arg.size() > 2 && arg.ends_with("[]")) fnOrigin.viewArgs.push_back(arg);
            SetTemplateBodyOrigin(compilerLLVM, tmplCtx, baseName, typeArgs, fnOrigin);
        }
        const std::string fnBodyFile = fnOrigin.bodyFile;
        ActiveOriginScope fnOriginScope(&compilerLLVM->gts.activeInstantiationOrigin, std::move(fnOrigin));
        LLVMBackend::TemplateBodyFileScope fnBodyFileScope(compilerLLVM, fnBodyFile);

        // The body is re-walked long after the declaring namespace's scope closed, so install it:
        // without this a sibling name inside the body resolves globally (or not at all).
        TemplateNamespaceScope nsScope(compilerLLVM, candidateKey);

        auto packIt = genericFunctionPackIndex.find(candidateKey);
        if (packIt == genericFunctionPackIndex.end() && candidateIndex == 0)
            packIt = genericFunctionPackIndex.find(baseName);
        size_t packIdx = packIt != genericFunctionPackIndex.end()
            ? packIt->second : std::string::npos;
        if ((packIdx == std::string::npos && typeParams.size() != typeArgs.size())
            || (packIdx != std::string::npos && typeArgs.size() < packIdx))
            return {};

        if (!CheckConstraints(candidateKey, typeParams, typeArgs, genericFunctionConstraints, tmplCtx))
            return {};

        auto savedSubst = activeTypeSubstitutions;
        auto savedValueSubst = activeValueSubstitutions;
        auto savedPackSubst = activePackSubstitutions;
        GenericValueMacroScope valueMacros(compilerLLVM);
        valueMacros.Park(savedValueSubst);
        activeTypeSubstitutions = TypeSubstitutionMap{};
        activeValueSubstitutions.clear();
        activePackSubstitutions.clear();
        const std::string genericMemberOwner = GenericMemberTemplateOwner(baseName, tmplCtx);
        BindGenericOwnerSubstitutions(genericMemberOwner, valueMacros);
        auto valueParamsIt = genericFunctionValueParams.find(candidateKey);
        if (valueParamsIt == genericFunctionValueParams.end() && candidateIndex == 0)
            valueParamsIt = genericFunctionValueParams.find(baseName);
        const auto& valueParams = valueParamsIt != genericFunctionValueParams.end()
            ? valueParamsIt->second : genericFunctionValueParams[baseName];
        if (!ValidateGenericArgumentKinds(baseName, typeParams, valueParams, typeArgs))
        {
            activeTypeSubstitutions = savedSubst;
            activeValueSubstitutions = savedValueSubst;
            activePackSubstitutions = savedPackSubst;
            valueMacros.Restore();
            return {};
        }
        // Same shadow rule as the struct drain: this instantiation OWNS its parameter names.
        for (const auto& tp : typeParams) valueMacros.Park(tp);
        for (const auto& tp : typeParams)
        {
            activeTypeSubstitutions.erase(tp);
            activeValueSubstitutions.erase(tp);
            activePackSubstitutions.erase(tp);
        }
        if (packIdx == std::string::npos)
        {
            for (size_t i = 0; i < typeParams.size(); i++)
            {
                if (i < valueParams.size() && !valueParams[i].empty())
                {
                    activeValueSubstitutions[typeParams[i]] = typeArgs[i];
                    valueMacros.Bind(typeParams[i], typeArgs[i], valueParams[i]);
                }
                else activeTypeSubstitutions.Bind(typeParams[i], typeArgs[i]);
            }
        }
        else
        {
            for (size_t i = 0; i < packIdx; i++)
                activeTypeSubstitutions.Bind(typeParams[i], typeArgs[i]);
            activePackSubstitutions[typeParams[packIdx]] =
                std::vector<std::string>(typeArgs.begin() + packIdx, typeArgs.end());
            if (!activePackSubstitutions[typeParams[packIdx]].empty())
                activeTypeSubstitutions.Bind(typeParams[packIdx],
                    activePackSubstitutions[typeParams[packIdx]].front());
        }

        if (!CheckValueConstraints(baseName, tmplCtx->whereClause(), typeParams, valueParams, typeArgs))
        {
            activeTypeSubstitutions = savedSubst;
            activeValueSubstitutions = savedValueSubst;
            activePackSubstitutions = savedPackSubst;
            valueMacros.Restore();
            return {};
        }

        // A generic member method is keyed "Owner.method". An instance method must be
        // emitted as a member (implicit `this` param) so its body can reach the owner's
        // fields; a static one keeps the free-function shape.
        std::string ownerStruct = GenericMethodOwner(baseName, tmplCtx);
        RecordGenericParameterTypeParams(mangledName, tmplCtx, typeParams, valueParams);

        // Save the current IRBuilder insertion point so that emitting a new
        // function definition mid-block does not corrupt the caller's block.
        auto* instCompiler = Compiler(tmplCtx);
        LLVMBackend::BuilderStateGuard savedState(instCompiler);
        // Isolate the outer function's local-variable stack: if we are
        // instantiating mid-emission of another function, its frames are still
        // on stackNamedVariable, and the generic body's identifier lookup would
        // otherwise reach past its own frame and bind to the outer's locals
        // (e.g. parameter 'a' shadowed by outer 'int a' -> cross-function load
        // and "Instruction does not dominate all uses" verifier error).
        auto savedStack = std::move(instCompiler->stackNamedVariable);
        instCompiler->stackNamedVariable.clear();
        // The body may itself return a foreign C++ class. Keep its transient sret arm private so
        // instantiating it cannot consume the caller's pending return destination.
        struct PendingCxxReturnScope
        {
            LLVMBackend* backend;
            llvm::Value* sret;
            llvm::Value* sretTargetDest;
            const void* sretCallSite;
            std::string sretType;
            bool sretReturn;
            llvm::Value* ternary;
            std::string ternaryType;
            bool ternaryConsumed;
            bool ternaryFailed;
            ~PendingCxxReturnScope()
            {
                backend->pendingCxxSretDest_ = sret;
                backend->pendingCxxSretTargetDest_ = sretTargetDest;
                backend->pendingCxxSretCallSite_ = sretCallSite;
                backend->pendingCxxSretTypeName_ = std::move(sretType);
                backend->pendingCxxSretReturn_ = sretReturn;
                backend->pendingCxxTernaryDeclDest_ = ternary;
                backend->pendingCxxTernaryDeclTypeName_ = std::move(ternaryType);
                backend->pendingCxxTernaryDeclConsumed_ = ternaryConsumed;
                backend->pendingCxxTernaryDeclFailed_ = ternaryFailed;
            }
        } pendingCxxReturnScope{
            instCompiler, instCompiler->pendingCxxSretDest_,
            instCompiler->pendingCxxSretTargetDest_, instCompiler->pendingCxxSretCallSite_,
            instCompiler->pendingCxxSretTypeName_, instCompiler->pendingCxxSretReturn_,
            instCompiler->pendingCxxTernaryDeclDest_,
            instCompiler->pendingCxxTernaryDeclTypeName_,
            instCompiler->pendingCxxTernaryDeclConsumed_, instCompiler->pendingCxxTernaryDeclFailed_};
        instCompiler->pendingCxxSretDest_ = nullptr;
        instCompiler->pendingCxxSretTargetDest_ = nullptr;
        instCompiler->pendingCxxSretCallSite_ = nullptr;
        instCompiler->pendingCxxSretTypeName_.clear();
        instCompiler->pendingCxxSretReturn_ = false;
        instCompiler->pendingCxxTernaryDeclDest_ = nullptr;
        instCompiler->pendingCxxTernaryDeclTypeName_.clear();
        instCompiler->pendingCxxTernaryDeclConsumed_ = false;
        instCompiler->pendingCxxTernaryDeclFailed_ = false;
        // Tail of the module's function list before the body walk: anything appended below is
        // this instantiation's, and must be sealed if the walk throws (expect_error resumes).
        auto& functionList = instCompiler->module->getFunctionList();
        llvm::Function* lastBefore = functionList.empty() ? nullptr : &functionList.back();
        try
        {
            // A bare static field in the body is the owner instance's, in a static method too.
            antlr4::ParserRuleContext* ownerDefinition = nullptr;
            for (antlr4::tree::ParseTree* node = tmplCtx; node != nullptr && ownerDefinition == nullptr;
                 node = node->parent)
                if (RuleAs<CFlatParser::StructDefinitionContext>(node) != nullptr
                    || RuleAs<CFlatParser::ClassDefinitionContext>(node) != nullptr)
                    ownerDefinition = TreeAs<antlr4::ParserRuleContext>(node);
            const size_t methodDot = baseName.rfind('.');
            LLVMBackend::ActiveAggregateInstanceScope instanceScope(*instCompiler, ownerDefinition,
                !ownerStruct.empty() || methodDot == std::string::npos
                    ? ownerStruct : baseName.substr(0, methodDot));
            if (!ownerStruct.empty())
            {
                LLVMBackend::AliasScopeGuard aggregateAliasScope(instCompiler, ownerStruct);
                // The injected class name inside a generic method body names this owner instance.
                struct OwnerScope
                {
                    std::string& slot;
                    std::string saved;
                    ~OwnerScope() { slot = std::move(saved); }
                } ownerScope{ genericMethodOwner_, std::exchange(genericMethodOwner_, ownerStruct) };
                ParseFunctionDefinition(tmplCtx, ownerStruct, {}, mangledName, DeclaringNamespaceOf(compilerLLVM, candidateKey));
            }
            else
                ParseFunctionDefinition(tmplCtx, ownerStruct, {}, mangledName, DeclaringNamespaceOf(compilerLLVM, candidateKey));
        }
        catch (...)
        {
            /*
             * The body walk was abandoned (an expect_error match, or a real diagnostic in batch
             * mode). Nothing below unwinds on its own: the outer function's locals were MOVED out
             * of stackNamedVariable, and the half-built instantiation is still in the module.
             * Every body sealed here is also unregistered and renamed out of the way, and
             * mangledName leaves instantiatedGenericFunctions, so a later good request re-emits
             * this instantiation instead of binding to the sealed body (which traps at runtime).
             */
            auto it = lastBefore != nullptr
                ? std::next(llvm::Module::iterator(lastBefore)) : functionList.begin();
            bool sealedAny = false;
            bool completeAny = false;
            for (; it != functionList.end(); ++it)
            {
                if (it->isDeclaration()) continue;
                if (instCompiler->SealAbandonedFunction(&*it))
                {
                    sealedAny = true;
                    instCompiler->DiscardAbandonedFunction(&*it);
                }
                // A nested instantiation that COMPLETED before this body threw is appended here
                // too, and keeps its registration.
                else completeAny = true;
            }
            // Only give up the name when this body was really abandoned.
            if (sealedAny || !completeAny) instantiatedGenericFunctions.erase(mangledName);
            instCompiler->stackNamedVariable = std::move(savedStack);
            activeTypeSubstitutions = savedSubst;
            activeValueSubstitutions = savedValueSubst;
            activePackSubstitutions = savedPackSubst;
            valueMacros.Restore();
            throw;   // BuilderStateGuard's destructor restores the caller's insert point.
        }
        instCompiler->stackNamedVariable = std::move(savedStack);
        savedState.restore();

        activeTypeSubstitutions = savedSubst;
        activeValueSubstitutions = savedValueSubst;
        activePackSubstitutions = savedPackSubst;
        valueMacros.Restore();
        return mangledName;
    }

std::string MainListener::InferAndInstantiateGenericFunction(const std::string& funcName, const std::string& receiverType) {
        auto templateIt = genericFunctionTemplates.find(funcName);
        if (templateIt == genericFunctionTemplates.end()) return {};
        for (size_t index = 0; index < templateIt->second.size(); ++index)
        {
            auto* funcCtx = compilerLLVM->MaterializeGenericFunction(funcName, index);
            if (funcCtx == nullptr || funcCtx->parameterTypeList() == nullptr
                || funcCtx->parameterTypeList()->parameterList() == nullptr)
                continue;
            const std::string candidateKey =
                GenericTemplateState::GenericFunctionCandidateKey(funcName, index);
            auto typeParams = genericFunctionTypeParams.find(candidateKey);
            if (typeParams == genericFunctionTypeParams.end() && index == 0)
                typeParams = genericFunctionTypeParams.find(funcName);
            if (typeParams == genericFunctionTypeParams.end()) continue;
            auto paramDecls = funcCtx->parameterTypeList()->parameterList()->parameterDeclaration();
            if (paramDecls.empty()) continue;
            for (auto* declSpec : paramDecls[0]->declarationSpecifiers()->declarationSpecifier())
            {
                auto* typeSpec = declSpec->typeSpecifier();
                if (!typeSpec || !typeSpec->genericIdentifier()) continue;
                auto* genId = typeSpec->genericIdentifier();
                if (!genId->Identifier()) continue;
                std::string interfaceName = genId->Identifier()->getText();
                TypeSpelling receiverSpelling;
                if (MangledBase(receiverType) != interfaceName
                    || !DemangleType(*Compiler(), receiverType, receiverSpelling)
                    || receiverSpelling.args.size() != typeParams->second.size())
                    continue;
                std::vector<std::string> typeArgs;
                typeArgs.reserve(typeArgs.size() + receiverSpelling.args.size());
                for (const auto& arg : receiverSpelling.args)
                    typeArgs.push_back(MangleType(*Compiler(), arg));
                return InstantiateGenericFunction(funcName, typeArgs, index);
            }
        }
        return {};
    }

static unsigned LiteralDefaultBits(const std::string& name)
{
        if (name == "char" || name == "bool") return 8;
        if (name == "int" || name == "u32" || name == "float") return 32;
        if (name == "long" || name == "ulong") return static_cast<unsigned>(LLVMBackend::longBits_);
        if (name == "i64" || name == "u64" || name == "double" || name == "longdouble") return 64;
        return 0;
}

static std::string GenericIntegerPromotion(const std::string& name)
{
        if (name == "c32") return "u32";
        if (name == "bool" || name == "char" || name == "i8" || name == "u8"
            || name == "short" || name == "i16" || name == "u16"
            || name == "wchar" || name == "c16")
            return "int";
        return name;
}

struct GenericIntegerIdentity
{
        int rank;
        unsigned bits;
        bool isUnsigned;
        const char* unsignedCounterpart;
};

static bool GetGenericIntegerIdentity(const std::string& name, GenericIntegerIdentity& out)
{
        if (name == "int") out = { 2, 32, false, "u32" };
        else if (name == "u32") out = { 2, 32, true, "u32" };
        else if (name == "long") out = { 3, static_cast<unsigned>(LLVMBackend::longBits_), false, "ulong" };
        else if (name == "ulong") out = { 3, static_cast<unsigned>(LLVMBackend::longBits_), true, "ulong" };
        else if (name == "c32") out = { 2, 32, true, "u32" };
        else if (name == "i64") out = { 4, 64, false, "u64" };
        else if (name == "u64") out = { 4, 64, true, "u64" };
        else return false;
        return true;
}

static std::string GenericLiteralArithmeticIdentity(const std::string& leftName,
                                                    const std::string& rightName)
{
        auto floatRank = [](const std::string& name) {
            if (name == "float") return 1;
            if (name == "double") return 2;
            if (name == "longdouble") return 3;
            return 0;
        };
        const int leftFloatRank = floatRank(leftName);
        const int rightFloatRank = floatRank(rightName);
        if (leftFloatRank != 0 || rightFloatRank != 0)
        {
            if (leftFloatRank == 3 || rightFloatRank == 3) return "longdouble";
            if (leftFloatRank == 2 || rightFloatRank == 2) return "double";
            return "float";
        }

        const std::string left = GenericIntegerPromotion(leftName);
        const std::string right = GenericIntegerPromotion(rightName);
        GenericIntegerIdentity leftType{}, rightType{};
        if (!GetGenericIntegerIdentity(left, leftType)
            || !GetGenericIntegerIdentity(right, rightType))
            return {};
        if (leftType.isUnsigned == rightType.isUnsigned)
            return leftType.rank >= rightType.rank ? left : right;
        const std::string& unsignedName = leftType.isUnsigned ? left : right;
        const GenericIntegerIdentity& unsignedType = leftType.isUnsigned ? leftType : rightType;
        const std::string& signedName = leftType.isUnsigned ? right : left;
        const GenericIntegerIdentity& signedType = leftType.isUnsigned ? rightType : leftType;
        if (unsignedType.rank >= signedType.rank) return unsignedName;
        if (signedType.bits > unsignedType.bits) return signedName;
        return signedType.unsignedCounterpart;
}

static std::string GenericLiteralBinaryIdentity(const std::string& leftName,
                                                const std::string& rightName,
                                                bool shift, bool integerOnly)
{
        if (shift)
        {
            std::string left = GenericIntegerPromotion(leftName);
            GenericIntegerIdentity leftType{}, rightType{};
            if (!GetGenericIntegerIdentity(left, leftType)
                || !GetGenericIntegerIdentity(GenericIntegerPromotion(rightName), rightType))
                return {};
            // CFlat types `1 << 2L` by the wider operand, unlike C; keep the argument's own type there.
            if (rightType.rank > leftType.rank || rightType.bits > leftType.bits) return {};
            return left;
        }
        if (integerOnly)
        {
            GenericIntegerIdentity leftType{}, rightType{};
            if (!GetGenericIntegerIdentity(GenericIntegerPromotion(leftName), leftType)
                || !GetGenericIntegerIdentity(GenericIntegerPromotion(rightName), rightType))
                return {};
        }
        return GenericLiteralArithmeticIdentity(leftName, rightName);
}

static std::string GenericLiteralExpressionIdentity(antlr4::tree::ParseTree* node,
                                                    const std::string& typedFallback = {});

static std::string GenericArgumentSubstitutionSpelling(const LLVMBackend& compiler,
                                                       const TypeSpelling& type)
{
        TypeSpelling base = type;
        const int pointerDepth = std::max(base.pointerDepth, 0);
        const bool arrayView = base.view;
        const bool alias = base.alias;
        const int constDepth = base.constDepth;
        base.pointerDepth = 0;
        base.view = false;
        base.alias = false;
        base.constDepth = 0;

        std::string result = MangleType(compiler, base);
        if (alias) result = "alias " + result;
        result.append(pointerDepth, '*');
        if (arrayView) result += "[]";
        return JoinConstTypeArgument(result, constDepth);
}

enum class GenericBinaryIdentityKind { Arithmetic, Shift, Bitwise };

static std::string GenericLiteralBinaryExpressionIdentity(
    antlr4::tree::ParseTree* node, GenericBinaryIdentityKind kind,
    const std::string& typedFallback = {})
{
        if (node == nullptr || node->children.empty()) return {};
        if (node->children.size() == 1)
            return GenericLiteralExpressionIdentity(node->children[0], typedFallback);
        if (node->children.size() < 3) return {};
        std::string identity = GenericLiteralExpressionIdentity(node->children[0]);
        if (identity.empty()) return {};
        size_t child = 1;
        while (child < node->children.size())
        {
            auto* op = TreeAs<antlr4::tree::TerminalNode>(node->children[child]);
            if (op == nullptr) return {};
            const size_t token = op->getSymbol()->getType();
            size_t rightChild = child + 1;
            bool shift = false;
            bool integerOnly = kind == GenericBinaryIdentityKind::Bitwise;
            if (kind == GenericBinaryIdentityKind::Arithmetic)
            {
                if (token != CFlatParser::Plus && token != CFlatParser::Minus
                    && token != CFlatParser::Star && token != CFlatParser::Div
                    && token != CFlatParser::Mod)
                    return {};
                integerOnly = token == CFlatParser::Mod;
            }
            else if (kind == GenericBinaryIdentityKind::Bitwise)
            {
                if (token != CFlatParser::And && token != CFlatParser::Caret
                    && token != CFlatParser::Or)
                    return {};
            }
            else
            {
                if (token == CFlatParser::LeftShift)
                    shift = true;
                else if (token == CFlatParser::Greater && child + 1 < node->children.size())
                {
                    auto* second = TreeAs<antlr4::tree::TerminalNode>(node->children[child + 1]);
                    if (second == nullptr || second->getSymbol()->getType() != CFlatParser::Greater)
                        return {};
                    shift = true;
                    rightChild = child + 2;
                }
                else return {};
            }
            if (rightChild >= node->children.size()) return {};
            const std::string right = GenericLiteralExpressionIdentity(node->children[rightChild]);
            if (right.empty()) return {};
            identity = GenericLiteralBinaryIdentity(identity, right, shift, integerOnly);
            if (identity.empty()) return {};
            child = rightChild + 1;
        }
        return identity;
}

static std::string GenericLiteralExpressionIdentity(antlr4::tree::ParseTree* node,
                                                    const std::string& typedFallback)
{
        if (node == nullptr) return {};
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
        {
            if (primary->Constant() != nullptr)
            {
                bool wideDecimal = false;
                const std::string identity = LLVMBackend::LiteralIdentityForOverload(
                    primary->Constant()->getText(), nullptr, &wideDecimal);
                return wideDecimal && LLVMBackend::longBits_ == 64 ? "ulong" : identity;
            }
            if (primary->NullPtrConstant() != nullptr)
                return LLVMBackend::LiteralIdentityForOverload("nullptr");
            if (node->children.size() == 3)
            {
                auto* left = TreeAs<antlr4::tree::TerminalNode>(node->children[0]);
                auto* right = TreeAs<antlr4::tree::TerminalNode>(node->children[2]);
                if (left != nullptr && right != nullptr
                    && left->getSymbol()->getType() == CFlatParser::LeftParen
                    && right->getSymbol()->getType() == CFlatParser::RightParen)
                    return GenericLiteralExpressionIdentity(node->children[1], typedFallback);
            }
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
            unary != nullptr && unary->children.size() == 2)
        {
            auto* op = RuleAs<CFlatParser::UnaryOperatorContext>(unary->children[0]);
            auto* operand = dynamic_cast<antlr4::tree::ParseTree*>(unary->children[1]);
            if (op != nullptr && op->children.size() == 1 && operand != nullptr)
            {
                auto* token = TreeAs<antlr4::tree::TerminalNode>(op->children[0]);
                if (token != nullptr && (token->getSymbol()->getType() == CFlatParser::Plus
                    || token->getSymbol()->getType() == CFlatParser::Minus))
                {
                    std::string identity = GenericLiteralExpressionIdentity(operand, typedFallback);
                    if (identity == "bool" || identity == "char" || identity == "i8"
                        || identity == "u8" || identity == "short" || identity == "i16"
                        || identity == "u16")
                        identity = "int";
                    return identity;
                }
            }
        }
        if (RuleAs<CFlatParser::AdditiveExpressionContext>(node) != nullptr)
            return GenericLiteralBinaryExpressionIdentity(
                node, GenericBinaryIdentityKind::Arithmetic, typedFallback);
        if (RuleAs<CFlatParser::MultiplicativeExpressionContext>(node) != nullptr)
            return GenericLiteralBinaryExpressionIdentity(
                node, GenericBinaryIdentityKind::Arithmetic, typedFallback);
        if (RuleAs<CFlatParser::ShiftExpressionContext>(node) != nullptr)
            return GenericLiteralBinaryExpressionIdentity(
                node, GenericBinaryIdentityKind::Shift, typedFallback);
        if (RuleAs<CFlatParser::AndExpressionContext>(node) != nullptr
            || RuleAs<CFlatParser::ExclusiveOrExpressionContext>(node) != nullptr
            || RuleAs<CFlatParser::InclusiveOrExpressionContext>(node) != nullptr)
            return GenericLiteralBinaryExpressionIdentity(
                node, GenericBinaryIdentityKind::Bitwise, typedFallback);
        if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
            conditional != nullptr && conditional->children.size() == 5)
        {
            auto* question = TreeAs<antlr4::tree::TerminalNode>(conditional->children[1]);
            auto* colon = TreeAs<antlr4::tree::TerminalNode>(conditional->children[3]);
            if (question != nullptr && colon != nullptr
                && question->getSymbol()->getType() == CFlatParser::Question
                && colon->getSymbol()->getType() == CFlatParser::Colon)
            {
                std::string left = GenericLiteralExpressionIdentity(conditional->children[2]);
                const std::string right = GenericLiteralExpressionIdentity(conditional->children[4]);
                if (left.empty() != right.empty() && !typedFallback.empty())
                    return GenericLiteralArithmeticIdentity(typedFallback,
                        left.empty() ? right : left);
                if (left.empty() || right.empty()) return {};
                if (left == right) return left;
                return GenericLiteralArithmeticIdentity(left, right);
            }
        }
        if (node->children.size() == 1
            && TreeAs<antlr4::RuleContext>(node->children[0]) != nullptr)
            return GenericLiteralExpressionIdentity(node->children[0], typedFallback);
        return {};
}

// The tuple spelling of a by-value parameter '(T1, T2) name', or null for any other shape.
static CFlatParser::TupleTypeSpecifierContext* ParameterTupleSpecifier(
    CFlatParser::ParameterDeclarationContext* decl)
{
    if (decl == nullptr || decl->declarationSpecifiers() == nullptr) return nullptr;
    for (auto* ds : decl->declarationSpecifiers()->declarationSpecifier())
        if (ds->typeSpecifier() != nullptr && ds->typeSpecifier()->tupleTypeSpecifier() != nullptr)
            return ds->pointer() == nullptr && ds->arrayTypeSuffix() == nullptr
                ? ds->typeSpecifier()->tupleTypeSpecifier() : nullptr;
    return nullptr;
}

/*
 * Structural deduction for a generic-instance or callable parameter (`Pair<K, V>`, `Box<Box<T>>`,
 * `Buf<T, N>`, `function<U(T)>`): match the parameter spelling against the argument's demangled
 * type and bind every type / value parameter it names from the matching component. Returns false
 * when the shapes disagree (the parameter then contributes no binding, as before).
 */
bool MainListener::DeduceStructuralBindings(const std::string& funcName,
        CFlatParser::FunctionDefinitionContext* funcCtx, const std::vector<std::string>& typeParams,
        CFlatParser::TypeSpecifierContext* pattern, int paramStars, bool paramView,
        const LLVMBackend::NamedVariable& argument,
        std::vector<std::pair<std::string, std::string>>& bindings,
        std::vector<std::pair<std::string, std::string>>& qualifiedBindings, bool& functionValue)
{
        const auto& tv = argument.TypeAndValue;
        const auto& sourceTV = argument.HasOriginalArgumentType ? argument.OriginalArgumentType.get() : tv;
        std::string mangled;
        LLVMBackend::TypeAndValue namedSignature;
        if (paramStars == 0 && !paramView && !sourceTV.Pointer && sourceTV.IsFunctionPointer
            && !sourceTV.Rare.get().FuncPtrReturnTypeName.empty())
            mangled = EncodeClosureFromSig(compilerLLVM, sourceTV);
        else if (paramStars == 0 && !paramView && !sourceTV.Pointer
            && compilerLLVM->GetEncodedClosureType(sourceTV.TypeName) != nullptr)
            mangled = sourceTV.TypeName;
        else if (paramStars == 0 && !paramView && NamedFreeFunctionSignature(argument, namedSignature))
            mangled = EncodeClosureFromSig(compilerLLVM, namedSignature);
        else
            mangled = tv.TypeName.empty() ? argument.InferSourceTypeName.get() : tv.TypeName;
        TypeSpelling argumentSpelling;
        if (mangled.empty() || !DemangleType(*compilerLLVM, mangled, argumentSpelling)) return false;
        // The parameter's own decoration is matched by overload scoring after instantiation;
        // the argument's TypeName already names the element / pointee type.
        argumentSpelling.pointerDepth = 0;
        argumentSpelling.view = false;

        functionValue = compilerLLVM->IsThinFunctionValue(argument);
        const std::string declaringNamespace = DeclaringNamespaceOf(compilerLLVM, funcName);
        auto resolvePatternBase = [&](const std::string& spelled)
        {
            std::string resolved;
            if (spelled.find('.') == std::string::npos)
                resolved = ResolveGenericTemplateBaseAtScope(
                    compilerLLVM, spelled, declaringNamespace, funcCtx, spelled);
            if (resolved.empty()) resolved = compilerLLVM->ResolveGenericTemplateBase(spelled);
            return resolved;
        };
        std::function<bool(CFlatParser::TypeSpecifierContext*, int, bool, const TypeSpelling&)> match;
        // A closure spelling is { return, params... }; a null `returnType` binds nothing from it.
        auto matchSignature = [&](CFlatParser::TypeSpecifierContext* returnType,
                                  CFlatParser::PointerContext* returnPointer,
                                  CFlatParser::FunctionPointerParamListContext* parameterList,
                                  const TypeSpelling& closure) -> bool
        {
            std::vector<CFlatParser::FunctionPointerParamContext*> parameters;
            if (parameterList != nullptr) parameters = parameterList->functionPointerParam();
            if (closure.pointerDepth != 0 || closure.view || closure.args.size() != parameters.size() + 1)
                return false;
            if (returnType != nullptr
                && !match(returnType, PointerDepthOf(returnPointer), false, closure.args.front()))
                return false;
            for (size_t j = 0; j < parameters.size(); ++j)
            {
                auto* parameter = parameters[j];
                if (parameter->multiWordTypeSuffix() != nullptr) continue;
                const bool parameterView = parameter->arrayTypeSuffix() != nullptr
                    && parameter->arrayTypeSuffix()->getText() == "[]";
                if (parameter->arrayTypeSuffix() != nullptr && !parameterView) continue;
                if (!match(parameter->typeSpecifier(), PointerDepthOf(parameter->pointer()),
                           parameterView, closure.args[j + 1]))
                    return false;
            }
            return true;
        };
        match = [&](CFlatParser::TypeSpecifierContext* type, int stars, bool view,
                    const TypeSpelling& component) -> bool
        {
            if (type == nullptr) return true;
            TypeSpelling stripped = component;
            if (view)
            {
                if (!stripped.view) return false;
                stripped.view = false;
            }
            if (stars > 0)
            {
                if (stripped.pointerDepth < stars) return false;
                // A const pointee under stripped levels has no plain spelling; bind nothing.
                if (stripped.constDepth > 0) return true;
                stripped.pointerDepth -= stars;
            }
            if (auto* gid = type->genericIdentifier(); gid != nullptr && gid->Identifier() != nullptr
                && gid->genericTypeParameters() == nullptr)
            {
                const std::string name = gid->Identifier()->getText();
                if (std::find(typeParams.begin(), typeParams.end(), name) != typeParams.end())
                    bindings.emplace_back(name, stripped.value
                        ? stripped.base : GenericArgumentSubstitutionSpelling(*compilerLLVM, stripped));
                return true;
            }
            // `function<R(Args)>` / `Lambda<R(Args)>`: unify the return and each parameter.
            if (auto* callable = type->functionPointerSpecifier(); callable != nullptr)
            {
                if (callable->typeSpecifier() == nullptr) return true;
                if (!stripped.closure) return false;
                auto* returnType = callable->multiWordTypeSuffix() != nullptr ? nullptr : callable->typeSpecifier();
                auto* qualifier = callable->functionReturnQualifier();
                if (qualifier == nullptr || returnType == nullptr)
                    return matchSignature(returnType, callable->pointer(), callable->functionPointerParamList(), stripped);
                // A `move` / `alias` return is ownership, not a type: the pointee binds, but late.
                // A `function<>` value does not convert to a `Lambda<move ..>` slot, so none there.
                if (!matchSignature(nullptr, nullptr, callable->functionPointerParamList(), stripped)) return false;
                if (functionValue && qualifier->Move() != nullptr && callable->Lambda() != nullptr) return true;
                const size_t mark = bindings.size();
                if (!match(returnType, PointerDepthOf(callable->pointer()), false, stripped.args.front())) return false;
                qualifiedBindings.insert(qualifiedBindings.end(), bindings.begin() + mark, bindings.end());
                bindings.erase(bindings.begin() + mark, bindings.end());
                return true;
            }
            std::string spelledBase;
            auto* spec = GenericSpecOf(type, spelledBase);
            if (spec == nullptr) return true;
            const auto entries = spec->typeParameterList()->typeParameterEntry();
            if (stripped.closure || stripped.value || stripped.args.size() != entries.size()
                || stripped.base != resolvePatternBase(spelledBase))
                return false;
            for (size_t j = 0; j < entries.size(); ++j)
            {
                auto* entry = entries[j];
                if (auto* signature = entry->functionTypeArgument(); signature != nullptr)
                {
                    if (!stripped.args[j].closure || !matchSignature(
                            signature->multiWordTypeSuffix() != nullptr ? nullptr : signature->typeSpecifier(),
                            signature->pointer(), signature->functionPointerParamList(), stripped.args[j]))
                        return false;
                    continue;
                }
                if (entry->typeSpecifier() == nullptr || entry->Identifier() != nullptr
                    || entry->Const() != nullptr || entry->Ellipsis() != nullptr
                    || entry->multiWordTypeSuffix() != nullptr)
                    continue;
                const bool entryView = entry->arrayTypeSuffix() != nullptr
                    && entry->arrayTypeSuffix()->getText() == "[]";
                if (entry->arrayTypeSuffix() != nullptr && !entryView) continue;
                if (!match(entry->typeSpecifier(), PointerDepthOf(entry->pointer()), entryView,
                           stripped.args[j]))
                    return false;
            }
            return true;
        };
        if (!match(pattern, 0, false, argumentSpelling))
        {
            bindings.clear();
            qualifiedBindings.clear();
            return false;
        }
        return true;
}

// A narrow string literal's deduced type (`(const char)*`), or empty for any other value.
static std::string StringLiteralDeductionType(const LLVMBackend& compiler, const llvm::Value* primary)
{
        if (!compiler.IsStringLiteralGlobal(primary)) return {};
        auto* global = llvm::dyn_cast<llvm::GlobalVariable>(primary->stripPointerCasts());
        if (global == nullptr || !global->getValueType()->isArrayTy()
            || !global->getValueType()->getArrayElementType()->isIntegerTy(8))
            return {};
        return JoinConstTypeArgument("char*", 1);
}

bool MainListener::NamedFreeFunctionSignature(const LLVMBackend::NamedVariable& argument,
        LLVMBackend::TypeAndValue& signature, std::string* severalSignatures)
{
        const auto* fn = argument.Primary != nullptr
            ? llvm::dyn_cast<llvm::Function>(argument.Primary->stripPointerCasts()) : nullptr;
        if (fn == nullptr) return false;
        for (const auto& [name, symbols] : compilerLLVM->functionTable)
        {
            const LLVMBackend::FunctionSymbol* named = nullptr;
            size_t freeFunctions = 0;
            for (const auto& symbol : symbols)
            {
                if (!symbol.IsMethod) ++freeFunctions;
                if (symbol.Function == fn) named = &symbol;
            }
            if (named == nullptr) continue;
            // An overload set deduces nothing, as in C++; default parameters register as one too.
            if (severalSignatures != nullptr && freeFunctions > 1 && !named->IsMethod)
                *severalSignatures = name;
            if (freeFunctions != 1 || named->IsMethod) return false;
            signature = compilerLLVM->FuncPtrSigOfSymbol(*named);
            return true;
        }
        return false;
}

// One argument's binding for a parameter `T`, `T*` or `T[]` (paramStars / paramView are the
// parameter's own decoration). Generic calls, constructor guides and designated braces share it.
MainListener::ArgumentTypeDeduction MainListener::DeduceArgumentTypeSpelling(
        const LLVMBackend::NamedVariable& argument, const std::string& literalIdentity,
        int paramStars, bool paramView, bool implicitArgument)
{
        ArgumentTypeDeduction result;
        LLVMBackend::TypeAndValue namedSignature;
        std::string& argType = result.type;
        bool& declared = result.declared;
        bool& fromLiteral = result.fromLiteral;
        const auto& tv = argument.TypeAndValue;
        const auto& sourceTV = argument.HasOriginalArgumentType
            ? argument.OriginalArgumentType.get() : tv;
        // The call site drops TypeName for primitives, so the declared name arrives on
        // the side channel; the reference-kind flags are propagated either way.
        const std::string base = tv.TypeName.empty() ? argument.InferSourceTypeName.get() : tv.TypeName;
        // Const levels behind the argument's value; a type-only argument (constructor guide or
        // designated brace) has no value, so its declared const spelling stands in.
        auto storedConstLevels = [&]() -> uint32_t {
            std::string constName;
            if (auto* value = compilerLLVM->ArgumentPointerValue(argument))
                // As the conversion check reads it: a `??` join says its const on the type alone.
                return compilerLLVM->ConversionSourceConstLevels(value, tv, constName);
            return compilerLLVM->DeclaredPointeeConstLevels(tv);
        };
        if (paramStars == 0 && !paramView && !sourceTV.Pointer
            && sourceTV.IsSimd)
        {
            argType = std::format("simd<{},{}>", sourceTV.TypeName, sourceTV.SimdLanes);
            declared = true;
        }
        // A function value's carrier is __closure_fat_ptr / __c_fn_ptr; T binds its declared
        // function type, re-encoded with the key explicit Lambda<> / function<> arguments use.
        else if (paramStars == 0 && !paramView && !sourceTV.Pointer
            && sourceTV.IsFunctionPointer && !sourceTV.Rare.get().FuncPtrReturnTypeName.empty())
        {
            argType = EncodeClosureFromSig(compilerLLVM, sourceTV);
            declared = true;
        }
        // A named free function (`call(dbl)`, `call(&dbl)`) offers its signature's closure for T;
        // weak, so a T another argument binds keeps that type.
        else if (paramStars == 0 && !paramView
            && NamedFreeFunctionSignature(argument, namedSignature, &result.severalSignatures))
        {
            argType = EncodeClosureFromSig(compilerLLVM, namedSignature);
            result.weak = true;
        }
        else if (!result.severalSignatures.empty())
            return result;
        else if (paramStars == 0 && !paramView && !sourceTV.Pointer
            && !sourceTV.IsFunctionPointer)
        {
            if (compilerLLVM->GetEncodedClosureType(sourceTV.TypeName) != nullptr)
            {
                argType = sourceTV.TypeName;
                declared = true;
            }
        }
        // A fixed array binds no bare T: C++ decays it to `int*`, CFlat `auto` makes a view; unruled.
        if (argType.empty() && paramStars == 0 && !paramView && !tv.Pointer && !tv.IsArrayView
            && tv.ConstArraySize > 0 && !argument.IsStringLiteral
            && !compilerLLVM->IsStringLiteralGlobal(argument.Primary))
            return {};
        // Literal-valued expressions can carry a narrowed LLVM type. Bind their C++
        // default type before the generic LLVM-type fallback below treats it as declared.
        if (argType.empty() && !literalIdentity.empty()
            && !paramView && paramStars == 0)
        {
            argType = literalIdentity;
            fromLiteral = true;
        }
        // Integer arithmetic binds a bare T to its C++ identity (`id(l + 1)` is long), as clang does.
        if (argType.empty() && paramStars == 0 && !paramView
            && argument.BaseType != nullptr && argument.BaseType->isIntegerTy())
        {
            argType = compilerLLVM->NativeArithIdentityForArgument(argument);
            declared = !argType.empty();
        }
        // Preserve the string-literal pointer type across ?: / ?? joins instead of
        // rebuilding it from LLVM's opaque i8 pointer carrier.
        if (argType.empty() && paramStars == 0 && !paramView
            && compilerLLVM->JoinIsAllStringLiterals(argument.Primary)
            && compilerLLVM->JoinIsCharPointer(argument.Primary, true))
        {
            argType = JoinConstTypeArgument("char*", 1);
            declared = true;
        }
        if (argType.empty() && !base.empty())
        {
            // Rebuild the argument's written spelling from its flags: a view carries its
            // ELEMENT's stars ('int*[]'), a plain pointer its own depth.
            int argStars = tv.IsArrayView
                ? (tv.ElemPointer ? std::max(tv.PointerDepth, 1) : 0)
                : tv.ValuePointerDepth();
            if (implicitArgument && argStars == 0 && paramStars > 0)
                argStars = 1;
            bool argView = tv.IsArrayView;
            if (paramView)
            {
                // A view parameter binds from a view argument or from a FIXED array,
                // which decays to one at the call (`First(plain)` with `int[3] plain`).
                if (!argView && tv.ConstArraySize == 0)
                {
                    // A C++ contiguous record can bind to T[] at the call site. Ask the
                    // same structural gate used by overload scoring for its exact data()
                    // element spelling, then let instantiation run through that path.
                    LLVMBackend::TypeAndValue viewParam;
                    viewParam.IsArrayView = true;
                    std::string elementType;
                    if (!compilerLLVM->IsCxxContiguousViewSource(argument, viewParam,
                                                                nullptr, &elementType))
                        return {};
                    argType = elementType;
                    declared = true;
                }
                else
                {
                    argView = false;
                }
            }
            else if (!paramView && argView && paramStars > 0)
            {
                // 'T*' over a view argument decays to the ELEMENT pointer (q09 ruling).
                argView = false;
                argStars += 1;
            }
            else if (!paramView && !argView && tv.ConstArraySize > 0 && paramStars > 0)
            {
                // A fixed array passed to 'T*' decays to a pointer to its element, just
                // like a view does; include that decay level before stripping T*.
                argStars += 1;
            }
            if (argType.empty())
            {
                if (argStars < paramStars) return {};
                argStars -= paramStars;
                argType = base + std::string(argStars, '*') + (argView ? "[]" : "");
                declared = true;
                // `T v` keeps the argument's pointee const and drops its own (C++):
                // `(const int)* p` and `const int* p` both deduce T = `(const int)*`.
                if (paramStars == 0 && !argView && argStars == 1)
                {
                    const uint32_t levels = storedConstLevels();
                    if ((levels & 1u) != 0) argType = JoinConstTypeArgument(argType, 1);
                }
                // A view of const elements deduces T = `(const int)[]` (ruling 2026-10-19).
                else if (paramStars == 0 && !paramView && argView && argStars == 0)
                {
                    const uint32_t levels = storedConstLevels();
                    if ((levels & 1u) != 0) argType = JoinConstTypeArgument(argType, 1);
                }
                // `T*` drops one pointer level, but T can itself be a const base type.
                else if (paramStars > 0 && paramStars <= 31 && argStars == 0)
                {
                    const uint32_t levels = storedConstLevels();
                    const uint32_t baseConstBit = uint32_t{ 1 } << (paramStars - 1);
                    if ((levels & baseConstBit) != 0)
                        argType = "(const " + argType + ")";
                }
            }
        }
        // A narrow string literal is a `(const char)*` (R2), as `auto s = "x"` deduces.
        if (argType.empty() && paramStars == 0 && !paramView)
            if (auto literalType = StringLiteralDeductionType(*compilerLLVM, argument.Primary);
                !literalType.empty())
            {
                argType = literalType;
                declared = true;
            }
        // Free-function calls drop TypeName for signed-int args. Fall back to the LLVM
        // BaseType so literals infer; NOT for a view, whose opaque pointer recovers as
        // a bogus 'i8' ELEMENT name that then fails the element-match gate.
        if (argType.empty() && argument.BaseType != nullptr
            && !argument.TypeAndValue.IsArrayView)
            argType = Compiler()->LlvmTypeToTypeName(argument.BaseType);
        return result;
}

// The pointer type the arms of a `?:` / `??` join agree on (`nullptr` arms aside); empty when
// they do not.
LLVMBackend::TypeAndValue MainListener::JoinedPointeeType(llvm::Value* value)
{
        std::unordered_set<const llvm::Value*> seen;
        std::vector<llvm::Value*> pending{ value };
        LLVMBackend::TypeAndValue joined;
        while (!pending.empty())
        {
            llvm::Value* arm = pending.back();
            pending.pop_back();
            if (arm == nullptr || llvm::isa<llvm::ConstantPointerNull>(arm) || !seen.insert(arm).second)
                continue;
            if (const auto* coalesce = compilerLLVM->FindNullCoalesceJoin(arm))
            {
                for (const auto& side : coalesce->Arms) pending.push_back(side.Value);
                if (!coalesce->Arms.empty()) continue;
            }
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(arm))
            {
                for (auto& incoming : phi->incoming_values()) pending.push_back(incoming.get());
                continue;
            }
            if (auto* select = llvm::dyn_cast<llvm::SelectInst>(arm))
            {
                pending.push_back(select->getTrueValue());
                pending.push_back(select->getFalseValue());
                continue;
            }
            LLVMBackend::TypeAndValue leaf;
            const auto* instruction = llvm::dyn_cast<llvm::Instruction>(arm);
            // `(T*)p`: the type it was cast to, not that of the slot it was read from.
            if (const auto* cast = instruction != nullptr ? instruction->getMetadata("cflat.cast.type") : nullptr)
            {
                leaf.TypeName = llvm::cast<llvm::MDString>(cast->getOperand(0))->getString().str();
                leaf.PointerDepth = (int)llvm::mdconst::extract<llvm::ConstantInt>(cast->getOperand(1))->getZExtValue();
            }
            // `p + n` (one index of the pointee's own type, unlike a field address) keeps the base's pointee.
            else if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(arm);
                gep != nullptr && gep->getNumIndices() == 1 && compilerLLVM->ResolvePointerElementTypeName(arm).empty())
            {
                const LLVMBackend::TypeAndValue base = JoinedPointeeType(gep->getPointerOperand());
                if (base.TypeName.empty()) return {};
                LLVMBackend::TypeAndValue element = base;
                element.PointerDepth = base.PointerDepth - 1;
                element.Pointer = element.PointerDepth > 0;
                element.ElemPointer = element.PointerDepth >= 2;
                llvm::Type* elementType = compilerLLVM->GetType(element);
                bool sameElement = elementType == gep->getSourceElementType();
                // A constant offset into a global scalar array folds to an i8 GEP.
                if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(gep->getPointerOperand());
                    !sameElement && global != nullptr && llvm::isa<llvm::ConstantExpr>(arm)
                    && !elementType->isAggregateType())
                    if (auto* array = llvm::dyn_cast<llvm::ArrayType>(global->getValueType()))
                        sameElement = array->getElementType() == elementType;
                if (!sameElement) return {};
                leaf = base;
            }
            else if (compilerLLVM->IsStringLiteralGlobal(arm))
            {
                leaf.TypeName = "char";
                leaf.PointerDepth = 1;
                leaf.ConstMask = 1;
            }
            // `&x`: the arm is a variable's own slot (an alloca, or a captured reference).
            else if (const auto* variable = compilerLLVM->FindVariableByStorage(arm))
            {
                leaf.TypeName = variable->TypeAndValue.TypeName;
                leaf.PointerDepth = variable->TypeAndValue.ValuePointerDepth() + 1;
            }
            else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(arm))
            {
                const auto* declared = compilerLLVM->FindDeclaredTypeAndValueForStorage(load->getPointerOperand());
                if (declared == nullptr)
                    declared = compilerLLVM->FindDeclaredFieldTypeAndValueForStorage(load->getPointerOperand());
                if (declared != nullptr && declared->Pointer)
                {
                    leaf.TypeName = declared->TypeName;
                    leaf.PointerDepth = declared->ValuePointerDepth();
                }
                // `tab[n]`: an element of a fixed array of pointers.
                else if (auto* element = llvm::dyn_cast<llvm::GEPOperator>(load->getPointerOperand()))
                {
                    const auto* table = compilerLLVM->FindDeclaredTypeAndValueForStorage(element->getPointerOperand());
                    if (table == nullptr)
                        table = compilerLLVM->FindDeclaredFieldTypeAndValueForStorage(element->getPointerOperand());
                    if (table != nullptr && table->ConstArraySize > 0 && table->Pointer && !table->IsArrayView)
                    {
                        leaf.TypeName = table->TypeName;
                        leaf.PointerDepth = table->ValuePointerDepth();
                    }
                }
            }
            if (leaf.TypeName.empty())
                leaf.TypeName = compilerLLVM->ResolvePointerElementTypeName(arm);
            // A `T**` call result has no element name of its own: take its declared type and depth.
            if (const auto* call = llvm::dyn_cast<llvm::CallBase>(arm); call != nullptr && leaf.TypeName.empty())
                if (const auto* symbol = compilerLLVM->FindSymbolForFunction(call->getCalledFunction());
                    symbol != nullptr && symbol->ReturnType.ElemPointer && !symbol->ReturnType.IsArrayView)
                {
                    leaf.TypeName = symbol->ReturnType.TypeName;
                    leaf.PointerDepth = symbol->ReturnType.ValuePointerDepth();
                }
            // `a[i]`, `*a` of a `T**`: one level below the pointer it is read through.
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(arm); load != nullptr && leaf.TypeName.empty())
                if (const LLVMBackend::TypeAndValue row = JoinedPointeeType(load->getPointerOperand());
                    row.PointerDepth >= 2)
                {
                    leaf.TypeName = row.TypeName;
                    leaf.PointerDepth = row.PointerDepth - 1;
                }
            // A global's address, or a one-dimensional global array decayed to its element.
            if (leaf.TypeName.empty() && llvm::isa<llvm::GlobalVariable>(arm))
                if (const auto* global = compilerLLVM->FindDeclaredTypeAndValueForStorage(arm);
                    global != nullptr && global->Rare.get().ConstInnerDimensions.empty())
                {
                    leaf.TypeName = global->TypeName;
                    leaf.PointerDepth = global->ValuePointerDepth() + 1;
                }
            if (leaf.TypeName.empty()) return {};
            leaf.Pointer = true;
            leaf.PointerDepth = std::max(leaf.PointerDepth, 1);
            leaf.ElemPointer = leaf.PointerDepth >= 2;
            // A const pointee in any arm is const in the join, as `auto p = c ? a + 1 : a;` says.
            const uint32_t constLevels = leaf.ConstMask | joined.ConstMask
                | compilerLLVM->DeducedPointeeConstMask(arm, leaf, leaf);
            if (!joined.TypeName.empty()
                && (joined.TypeName != leaf.TypeName || joined.PointerDepth != leaf.PointerDepth))
                return {};
            joined = leaf;
            joined.ConstMask = constLevels;
        }
        return joined;
}

// Who owns a pointer value, or the non-null arms of a `?:` / `??` join: one kind, both, or neither.
MainListener::ProbedOwners MainListener::ProbedValueOwners(llvm::Value* value)
{
        if (value == nullptr || !value->getType()->isPointerTy()) return {};
        const auto arms = compilerLLVM->JoinArmValues(value);
        if (arms.empty())
        {
            const bool fresh = !llvm::isa<llvm::Constant>(value)
                && (compilerLLVM->IsOwnedNewTemp(value) || compilerLLVM->TernaryArmJoinsOwning(value));
            return { fresh, !fresh };
        }
        ProbedOwners owners;
        for (auto* arm : arms)
        {
            if (auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arm);
                constant != nullptr && constant->isNullValue())
                continue;
            const ProbedOwners part = ProbedValueOwners(arm);
            owners.Fresh |= part.Fresh;
            owners.Borrowed |= part.Borrowed;
        }
        return owners;
}

LLVMBackend::TypeAndValue MainListener::ReturnedFunctionValueType(llvm::Value* value)
{
        if (value == nullptr || !value->getType()->isPointerTy()) return {};
        auto arms = compilerLLVM->JoinArmValues(value);
        if (arms.empty()) arms.push_back(value);
        LLVMBackend::TypeAndValue signature;
        bool sawFunction = false;
        bool typed = true;
        for (llvm::Value* arm : arms)
        {
            if (arm == nullptr || llvm::isa<llvm::ConstantPointerNull>(arm)) continue;
            LLVMBackend::TypeAndValue leaf;
            if (auto* function = llvm::dyn_cast<llvm::Function>(arm))
            {
                sawFunction = true;
                if (const auto* symbol = compilerLLVM->FindSymbolForFunction(function))
                    leaf = compilerLLVM->FuncPtrSigOfSymbol(*symbol);
            }
            else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(arm))
            {
                const auto* declared = compilerLLVM->FindDeclaredTypeAndValueForStorage(load->getPointerOperand());
                if (declared == nullptr)
                    declared = compilerLLVM->FindDeclaredFieldTypeAndValueForStorage(load->getPointerOperand());
                if (declared != nullptr && declared->IsFunctionPointer && !declared->Pointer) leaf = *declared;
            }
            if (leaf.IsFunctionPointer) sawFunction = true;
            leaf.VariableName.clear();
            if (leaf.Rare.get().FuncPtrReturnTypeName.empty()
                || (!signature.TypeName.empty() && !compilerLLVM->SameInferredReturnType(signature, leaf)))
                typed = false;
            else
                signature = leaf;
        }
        if (!sawFunction) return {};
        if (!typed) signature = {};
        signature.IsFunctionPointer = true;
        if (signature.TypeName.empty()) signature.TypeName = "__c_fn_ptr";
        return signature;
}

llvm::Value* MainListener::ReturnedRawArrayCount(const LLVMBackend::NamedVariable& returned, llvm::Value* value)
{
        auto* compiler = compilerLLVM;
        llvm::Value* count = compiler->LoadRawArrayLength(returned);
        if (returned.TypeAndValue.PointerDepth > 1 && !returned.TypeAndValue.IsArrayView)
        {
            llvm::Value* pointeeCount = compiler->LoadPointeeRawArrayLength(returned);
            if (count != nullptr || pointeeCount != nullptr)
                count = compiler->EncodeRawArrayAbiCount(count, pointeeCount);
        }
        if (count == nullptr) count = compiler->RawArrayCountOf(value);
        if (count == nullptr && returned.TypeAndValue.ConstArraySize > 0 && !returned.TypeAndValue.IsArrayView)
            count = compiler->builder->getInt64(returned.TypeAndValue.ConstArraySize);
        return count != nullptr ? compiler->Upconvert(count, compiler->builder->getInt64Ty()) : nullptr;
}

// LAMRET: the type a probed `return expr` gives, typed as a bare generic parameter deduces it (the
// literal and arithmetic rules), spelled with what a closure signature carries. A value type, as
// C++ auto: no alias, reference or top-level const. An owner is handed out as 'move T*'.
LLVMBackend::TypeAndValue MainListener::ProbedReturnType(const LLVMBackend::NamedVariable& returned,
        llvm::Value* value, CFlatParser::AssignmentExpressionContext* expr)
{
        LLVMBackend::TypeAndValue type = returned.TypeAndValue;
        const bool borrowed = type.IsAlias;
        type.DropCxxRef();
        type.IsAlias = false;
        type.IsRvalueRef = false;
        type.CxxTopLevelConst = false;
        // `return m[1];` of a 2-D array: the row decays to a pointer to its first element.
        if (type.IsFixedArrayRow() && !type.TypeName.empty() && value != nullptr && value->getType()->isPointerTy())
        {
            type.PointerDepth = type.ValuePointerDepth() + 1;
            type.Pointer = true;
            type.ElemPointer = type.PointerDepth >= 2;
            type.Rare.mut().ConstInnerDimensions.clear();
            return type;
        }
        if (!type.Pointer && !type.IsArrayView && type.ConstArraySize == 0) type.ConstMask = 0;
        // `new T[n]` is a heap pointer its receiver frees, as the written `move T*` says.
        if (type.IsArrayView && ((expr != nullptr && AsDirectNew(expr) != nullptr)
                || ProbedValueOwners(value).AllFresh()))
        {
            type.PointerDepth = type.ValuePointerDepth();
            type.ElemPointer = type.PointerDepth >= 2;
            type.IsArrayView = false;
            type.Pointer = true;
            type.IsMove = true;
            return type;
        }
        if (type.IsArrayView || type.ConstArraySize > 0) return type;   // refused by the caller
        // `return foo;`, `return c ? foo : bar;`: a function value, not a data pointer.
        if (value != nullptr && value->getType()->isPointerTy() && !type.Pointer
            && type.Rare.get().FuncPtrReturnTypeName.empty()
            && (type.TypeName.empty() || llvm::isa<llvm::Function>(value)))
        {
            LLVMBackend::TypeAndValue function = ReturnedFunctionValueType(value);
            if (function.IsFunctionPointer) return function;
        }
        if (type.IsFunctionPointer) return type;
        if (value != nullptr && type.TypeName.empty())
        {
            if (llvm::isa<llvm::ConstantPointerNull>(value))
            {
                type = {};
                type.TypeName = "nullptr";
                return type;
            }
            // `"x"` is `(const char)*`, as `auto s = "x";` deduces it.
            if (compilerLLVM->IsStringLiteralGlobal(value)
                || (compilerLLVM->JoinIsAllStringLiterals(value) && compilerLLVM->JoinIsCharPointer(value, true)))
            {
                type.TypeName = "char";
                type.Pointer = true;
                type.PointerDepth = 1;
                type.ConstMask = 1;
                return type;
            }
            // `c ? p : q`, `p ?? q`: a pointer or interface join is named by what it points at.
            if (!type.Pointer && (value->getType()->isPointerTy()
                    || value->getType() == compilerLLVM->GetFatPtrType()))
            {
                auto joined = value->getType()->isPointerTy()
                    ? JoinedPointeeType(value) : InferTernaryArmType(value);
                if (!joined.TypeName.empty() && joined.TypeName != LLVMBackend::kAmbiguousFatInterface)
                {
                    if (joined.Pointer && ProbedValueOwners(value).AllFresh()) joined.IsMove = true;
                    return joined;
                }
                // An unnamed pointer has no name: never spell it by its IR type ('i8').
                if (value->getType()->isPointerTy()) return {};
            }
        }
        if (type.IsSimd)
        {
            type.TypeName = std::format("simd<{},{}>", type.TypeName, type.SimdLanes);
            type.IsSimd = false;
            return type;
        }
        // `return u;` of a unique<T> local: the wrapper's pointer, owned by the caller.
        if (!borrowed && !type.Pointer && compilerLLVM->IsCoreUniqueType(type.TypeName))
        {
            const auto* local = compilerLLVM->FindLiveNamedVariable(returned.CallerName);
            if (returned.IsExplicitMove
                || (local != nullptr && returned.Storage != nullptr && local->Storage == returned.Storage))
                for (const auto& field : compilerLLVM->GetDataStructure(type.TypeName).StructFields)
                    if (field.VariableName == "_p" && field.Pointer && field.UserAlignValue == 0)
                    {
                        LLVMBackend::TypeAndValue owner = field;
                        owner.VariableName.clear();
                        owner.IsUnique = false;
                        owner.IsMove = true;
                        return owner;
                    }
        }
        // A fresh allocation or an all-owning join owns: the caller must see it, as 'move T*' says.
        if (type.Pointer && ((expr != nullptr && AsDirectNew(expr) != nullptr) || ProbedValueOwners(value).AllFresh()))
            type.IsMove = true;
        if (type.Pointer)
        {
            // `return a.next;` through a const `a` keeps the const, as `auto q = a.next;` does.
            if (value != nullptr) type.ConstMask |= compilerLLVM->DeducedPointeeConstMask(value, type, type);
            return type;
        }
        auto argument = returned;
        argument.TypeAndValue = type;
        argument.Primary = value;
        argument.BaseType = value != nullptr ? value->getType() : returned.BaseType;
        // A vector from arithmetic carries no name of its own.
        if (auto* vector = llvm::dyn_cast_or_null<llvm::FixedVectorType>(argument.BaseType);
            vector != nullptr && type.TypeName.empty())
        {
            type = {};
            type.TypeName = std::format("simd<{},{}>",
                compilerLLVM->LlvmTypeToTypeName(vector->getElementType()), vector->getNumElements());
            return type;
        }
        std::string literal = argument.LiteralIdentity;
        if (argument.LiteralIdentityWideDecimal && LLVMBackend::longBits_ == 64) literal = "ulong";
        if (literal.empty() && expr != nullptr)
            literal = GenericLiteralExpressionIdentity(expr, type.TypeName);
        const auto deduced = DeduceArgumentTypeSpelling(argument, literal, 0, false, false);
        if (deduced.fromLiteral) type = {};
        // Only a plain name: a spelled pointer or tuple keeps the operand's own type.
        if (!deduced.type.empty() && deduced.type.find_first_of("*[(") == std::string::npos)
            type.TypeName = deduced.type;
        return type;
}

std::string MainListener::TryInferAndInstantiateFromArgsCandidate(const std::string& funcName,
                                               size_t candidateIndex,
                                               const std::vector<LLVMBackend::NamedVariable>& args,
                                               CFlatParser::ArgumentExpressionListContext* argList,
                                               std::vector<std::string>* deducedParameterTypes,
                                               std::vector<std::string>* deducedTypeArgs,
                                               bool instantiate,
                                               std::vector<LLVMBackend::TypeAndValue>* deducedParameterValues,
                                               bool rejectDeductionConflicts, bool literalsAdapt,
                                               std::string* severalSignatures, int* lateBinding) {
        auto templateIt = genericFunctionTemplates.find(funcName);
        if (templateIt == genericFunctionTemplates.end()
            || candidateIndex >= templateIt->second.size()) return {};

        const std::string candidateKey =
            GenericTemplateState::GenericFunctionCandidateKey(funcName, candidateIndex);
        auto* funcCtx = compilerLLVM->MaterializeGenericFunction(funcName, candidateIndex);
        if (!funcCtx) return {};
        auto typeParamsIt = genericFunctionTypeParams.find(candidateKey);
        if (typeParamsIt == genericFunctionTypeParams.end() && candidateIndex == 0)
            typeParamsIt = genericFunctionTypeParams.find(funcName);
        if (typeParamsIt == genericFunctionTypeParams.end()) return {};
        const auto& typeParams = typeParamsIt->second;
        if (typeParams.empty()) return {};

        auto* paramTypeList = funcCtx->parameterTypeList();
        if (!paramTypeList || !paramTypeList->parameterList()) return {};
        auto paramDecls = paramTypeList->parameterList()->parameterDeclaration();

        std::unordered_map<std::string, std::string> inferred;
        // A binding read off the argument's DECLARED spelling outranks the LLVM-type fallback,
        // and two declared bindings that disagree infer nothing (the overload error stands).
        std::unordered_map<std::string, bool> declaredBinding;
        // True while a binding came from an unsuffixed literal's default type (not a declared name).
        std::unordered_map<std::string, bool> literalBinding;
        // True while a binding came from a structural match (`Pair<K, V>`, `function<U(T)>`).
        std::unordered_map<std::string, bool> structuralBinding;
        // Named-function offers (empty when two disagree) and functions that offer none.
        std::unordered_map<std::string, std::string> namedBinding;
        std::unordered_map<std::string, std::string> severalBinding;
        // Pointees bound through a `move` / `alias` return: type, and 2 when a `function<>` value did.
        std::unordered_map<std::string, std::pair<std::string, int>> qualifiedBinding;
        std::vector<CFlatParser::ArgumentNamedExpressionContext*> argumentExpressions;
        bool deductionConflict = false;
        if (argList != nullptr) argumentExpressions = argList->argumentNamedExpression();
        const size_t argumentOffset = args.size() >= argumentExpressions.size()
            ? args.size() - argumentExpressions.size() : 0;
        const size_t implicitArgumentPrefix = argList != nullptr ? argumentOffset : 0;
        const bool variadic = paramTypeList->Ellipsis() != nullptr;
        const auto argumentMap = GenericParameterArgumentMap(paramDecls, args, argList, variadic);
        for (size_t i = 0; i < paramDecls.size(); i++)
        {
            if (deductionConflict) break;
            if (argumentMap[i] == std::numeric_limits<size_t>::max()) continue;
            const size_t argumentIndex = argumentMap[i];
            const auto& argument = args[argumentIndex];
            // A tuple parameter '(int, U)' binds each bare type-parameter element from the matching
            // element of a tuple argument (`h((1, 2))` binds U = int), before any LLVM-type fallback.
            if (auto* paramTuple = ParameterTupleSpecifier(paramDecls[i]))
            {
                const auto& entries = paramTuple->tupleTypeEntry();
                auto argTuple = tupleTypeArgs.find(argument.TypeAndValue.TypeName);
                if (paramTuple->tupleTypePackEntry() == nullptr && argTuple != tupleTypeArgs.end()
                    && argTuple->second.size() == entries.size())
                    for (size_t j = 0; j < entries.size(); ++j)
                    {
                        auto* gid = entries[j]->typeSpecifier() != nullptr
                            ? entries[j]->typeSpecifier()->genericIdentifier() : nullptr;
                        if (gid == nullptr || gid->Identifier() == nullptr
                            || gid->genericTypeParameters() != nullptr
                            || entries[j]->pointer() != nullptr || entries[j]->arrayTypeSuffix() != nullptr)
                            continue;
                        const std::string name = gid->Identifier()->getText();
                        if (std::find(typeParams.begin(), typeParams.end(), name) == typeParams.end())
                            continue;
                        if (!inferred.count(name))
                        {
                            inferred[name] = argTuple->second[j];
                            declaredBinding[name] = true;
                            literalBinding[name] = false;
                        }
                    }
                continue;
            }
            std::string paramTypeName;
            std::string nestedParamTypeName;
            std::string nestedGenericBase;
            int paramStars = 0;
            bool paramView = false;
            CFlatParser::TypeSpecifierContext* structuralPattern = nullptr;
            for (auto* ds : paramDecls[i]->declarationSpecifiers()->declarationSpecifier())
            {
                auto* ts = ds->typeSpecifier();
                if (ts != nullptr && ts->functionPointerSpecifier() != nullptr
                    && ts->functionPointerSpecifier()->typeSpecifier() != nullptr)
                {
                    structuralPattern = ts;
                    paramStars = PointerDepthOf(ds->pointer());
                    paramView = IsArrayViewArg(ds);
                    break;
                }
                if (!ts || !ts->genericIdentifier()) continue;
                auto* gid = ts->genericIdentifier();
                if (!gid->Identifier()) continue;
                if (gid->genericTypeParameters() == nullptr)
                {
                    const std::string candidateTypeName = gid->Identifier()->getText();
                    if (std::find(typeParams.begin(), typeParams.end(), candidateTypeName)
                        == typeParams.end())
                        continue;
                    paramTypeName = candidateTypeName;
                }
                else if (auto* genericParams = GenericSpecOf(ts, nestedGenericBase);
                         genericParams != nullptr)
                {
                    const auto entries = genericParams->typeParameterList()->typeParameterEntry();
                    auto* entry = entries.size() == 1 ? entries.front() : nullptr;
                    auto* nestedType = entry != nullptr ? entry->typeSpecifier() : nullptr;
                    auto* nestedId = nestedType != nullptr ? nestedType->genericIdentifier() : nullptr;
                    if (nestedId != nullptr && nestedId->Identifier() != nullptr
                        && nestedId->genericTypeParameters() == nullptr
                        && entry->pointer() == nullptr && entry->arrayTypeSuffix() == nullptr
                        && entry->Identifier() == nullptr && entry->Const() == nullptr
                        && entry->Ellipsis() == nullptr)
                    {
                        const std::string candidateTypeName = nestedId->Identifier()->getText();
                        if (std::find(typeParams.begin(), typeParams.end(), candidateTypeName)
                            != typeParams.end())
                            nestedParamTypeName = candidateTypeName;
                    }
                    // Any other generic spelling (`Pair<K, V>`, `Box<Box<T>>`, `function<U(int)>`)
                    // deduces structurally below.
                    if (nestedParamTypeName.empty())
                    {
                        structuralPattern = ts;
                        paramStars = PointerDepthOf(ds->pointer());
                        paramView = IsArrayViewArg(ds);
                        break;
                    }
                }
                if (paramTypeName.empty() && nestedParamTypeName.empty()) continue;
                // The parameter's OWN decoration ('T[] v', 'T*[] v', 'T* p') is not part of
                // the binding: it is stripped off the argument's spelling below.
                paramStars = PointerDepthOf(ds->pointer());
                paramView = IsArrayViewArg(ds);
                break;
            }
            if (structuralPattern != nullptr)
            {
                std::vector<std::pair<std::string, std::string>> bindings, qualifiedBindings;
                bool functionValue = false;
                if (!DeduceStructuralBindings(funcName, funcCtx, typeParams, structuralPattern,
                                              paramStars, paramView, argument, bindings,
                                              qualifiedBindings, functionValue))
                    continue;
                for (const auto& [tp, argType] : qualifiedBindings)
                    qualifiedBinding.emplace(tp, std::make_pair(argType, functionValue ? 2 : 1));
                for (const auto& [tp, argType] : bindings)
                {
                    auto prev = inferred.find(tp);
                    if (prev == inferred.end())
                    {
                        inferred[tp] = argType;
                        declaredBinding[tp] = true;
                        literalBinding[tp] = false;
                        structuralBinding[tp] = true;
                    }
                    else if (prev->second == argType)
                        declaredBinding[tp] = true;
                    // Two structural bindings that disagree infer nothing (the overload error
                    // stands); a bare-T declared binding keeps its spelling, as before.
                    else if ((declaredBinding[tp] && (rejectDeductionConflicts || structuralBinding[tp]))
                             || (rejectDeductionConflicts && literalBinding[tp] && !literalsAdapt))
                    {
                        deductionConflict = true;
                        break;
                    }
                    else if (!declaredBinding[tp])
                    {
                        prev->second = argType;   // a declared spelling replaces the fallback
                        declaredBinding[tp] = true;
                        structuralBinding[tp] = true;
                    }
                }
                continue;
            }
            for (const auto& tp : typeParams)
            {
                const bool nestedTypeBinding = paramTypeName.empty() && nestedParamTypeName == tp;
                if (paramTypeName != tp && !nestedTypeBinding)
                    continue;
                const auto& tv = argument.TypeAndValue;
                // The call site drops TypeName for primitives, so the declared name arrives on
                // the side channel; the reference-kind flags are propagated either way.
                std::string base = tv.TypeName.empty() ? argument.InferSourceTypeName.get() : tv.TypeName;
                bool declared = false;
                bool fromLiteral = false;
                std::string argType;
                std::string literalIdentity = argument.LiteralIdentity;
                if (argument.LiteralIdentityWideDecimal && LLVMBackend::longBits_ == 64)
                    literalIdentity = "ulong";
                if (literalIdentity.empty() && argumentIndex >= argumentOffset
                    && argumentIndex - argumentOffset < argumentExpressions.size())
                    if (auto* assignment = argumentExpressions[argumentIndex - argumentOffset]->assignmentExpression())
                        literalIdentity = GenericLiteralExpressionIdentity(assignment,
                            argument.HasOriginalArgumentType
                                ? argument.OriginalArgumentType.get().TypeName
                                : argument.TypeAndValue.TypeName);
                // A `Box<T>` parameter binds T from the argument instance's own type argument.
                if (nestedTypeBinding)
                {
                    TypeSpelling argumentSpelling;
                    std::string resolvedPatternBase;
                    if (nestedGenericBase.find('.') == std::string::npos)
                    {
                        const std::string declaringNamespace = DeclaringNamespaceOf(
                            compilerLLVM, funcName);
                        resolvedPatternBase = ResolveGenericTemplateBaseAtScope(
                            compilerLLVM, nestedGenericBase, declaringNamespace, funcCtx,
                            nestedGenericBase);
                    }
                    if (resolvedPatternBase.empty())
                        resolvedPatternBase = compilerLLVM->ResolveGenericTemplateBase(nestedGenericBase);
                    if (base.empty() || !DemangleType(*compilerLLVM, base, argumentSpelling)
                        || MangledBase(base) != resolvedPatternBase
                        || argumentSpelling.args.size() != 1)
                        break;
                    argType = GenericArgumentSubstitutionSpelling(
                        *compilerLLVM, argumentSpelling.args.front());
                    declared = true;
                }
                else
                {
                    auto deduced = DeduceArgumentTypeSpelling(argument, literalIdentity, paramStars,
                        paramView, argumentIndex < implicitArgumentPrefix);
                    if (!deduced.severalSignatures.empty())
                        severalBinding[tp] = deduced.severalSignatures;
                    if (deduced.weak)
                    {
                        auto [offer, inserted] = namedBinding.emplace(tp, deduced.type);
                        if (!inserted && offer->second != deduced.type) offer->second.clear();
                        break;
                    }
                    argType = std::move(deduced.type);
                    declared = deduced.declared;
                    fromLiteral = deduced.fromLiteral;
                }
                if (argType.empty()) break;
                auto prev = inferred.find(tp);
                if (prev == inferred.end())
                {
                    inferred[tp] = argType;
                    declaredBinding[tp] = declared;
                    literalBinding[tp] = fromLiteral;
                }
                else if (declared && !declaredBinding[tp]
                    && literalBinding[tp] && prev->second != argType)
                {
                    if (rejectDeductionConflicts && !literalsAdapt)
                    {
                        deductionConflict = true;
                        break;
                    }
                    prev->second = argType;
                    declaredBinding[tp] = true;
                }
                else if (declared && !declaredBinding[tp])
                {
                    prev->second = argType;   // a declared spelling replaces the fallback
                    declaredBinding[tp] = true;
                }
                else if (declared && declaredBinding[tp] && prev->second != argType)
                {
                    if (rejectDeductionConflicts)
                    {
                        deductionConflict = true;
                        break;
                    }
                    prev->second = argType;
                }
                else if (!declared && !declaredBinding[tp])
                {
                    if (prev->second != argType)
                    {
                        if (rejectDeductionConflicts
                            && !(literalsAdapt && fromLiteral && literalBinding[tp]))
                        {
                            deductionConflict = true;
                            break;
                        }
                        const bool keepWider = fromLiteral && literalBinding[tp]
                            && LiteralDefaultBits(prev->second) > LiteralDefaultBits(argType);
                        if (!keepWider)
                        {
                            prev->second = argType;
                            literalBinding[tp] = fromLiteral;
                        }
                    }
                    else literalBinding[tp] = literalBinding[tp] || fromLiteral;
                }
                else if (prev->second != argType)
                {
                    if (rejectDeductionConflicts && !(literalsAdapt && fromLiteral))
                    {
                        deductionConflict = true;
                        break;
                    }
                }
                break;
            }
        }

        for (const auto& [tp, offer] : qualifiedBinding)
            if (inferred.emplace(tp, offer.first).second && lateBinding != nullptr)
                *lateBinding = std::max(*lateBinding, offer.second);
        for (const auto& [tp, offer] : namedBinding)
            if (!offer.empty()) inferred.emplace(tp, offer);
        if (severalSignatures != nullptr)
            for (const auto& [tp, functionName] : severalBinding)
                if (!inferred.count(tp)) *severalSignatures = functionName;
        if (deductionConflict || inferred.size() != typeParams.size()) return {};

        std::vector<std::string> typeArgs;
        for (const auto& tp : typeParams)
        {
            auto it = inferred.find(tp);
            if (it == inferred.end()) return {};
            typeArgs.push_back(it->second);
        }
        if (deducedParameterTypes != nullptr || deducedParameterValues != nullptr)
        {
            if (deducedParameterTypes != nullptr)
            {
                deducedParameterTypes->clear();
                deducedParameterTypes->reserve(paramDecls.size());
            }
            if (deducedParameterValues != nullptr)
            {
                deducedParameterValues->clear();
                deducedParameterValues->reserve(paramDecls.size());
            }
            GenericValueMacroScope ownerValueMacros(compilerLLVM);
            ownerValueMacros.Park(activeValueSubstitutions);
            llvm::SaveAndRestore savedSubstitutions(activeTypeSubstitutions);
            llvm::SaveAndRestore savedValueSubstitutions(activeValueSubstitutions);
            llvm::SaveAndRestore savedPackSubstitutions(activePackSubstitutions);
            BindGenericOwnerSubstitutions(GenericMemberTemplateOwner(funcName, funcCtx), ownerValueMacros);
            for (const auto& tp : typeParams)
                activeTypeSubstitutions.Bind(tp, inferred.at(tp));
            for (auto* declaration : paramDecls)
            {
                const auto parameterType = ParseDeclarationSpecifiers(
                    declaration->declarationSpecifiers());
                if (deducedParameterTypes != nullptr)
                    deducedParameterTypes->push_back(
                        SpellFunctionParameterValueType(*compilerLLVM, parameterType));
                if (deducedParameterValues != nullptr)
                    deducedParameterValues->push_back(parameterType);
            }
        }
        if (deducedTypeArgs != nullptr) *deducedTypeArgs = typeArgs;
        if (!instantiate) return {};
        return InstantiateGenericFunction(funcName, typeArgs, candidateIndex);
    }

struct GenericTemplateTypePattern
{
        std::string base;
        bool parameter = false;
        bool valid = true;
        bool arrayView = false;
        bool isConst = false;
        int pointerDepth = 0;
        std::vector<GenericTemplateTypePattern> arguments;
};

// GENCTAD: while constructor guides are ranked, each guide's type parameters are its template's.
static thread_local const std::unordered_map<const CFlatParser::FunctionDefinitionContext*,
    std::vector<std::string>>* constructorGuideTypeParams = nullptr;

static std::vector<std::string> GenericFunctionTypeParameterNames(
        CFlatParser::FunctionDefinitionContext* context)
{
        std::vector<std::string> names;
        if (constructorGuideTypeParams != nullptr && context != nullptr)
            if (auto guide = constructorGuideTypeParams->find(context);
                guide != constructorGuideTypeParams->end())
                return guide->second;
        if (context == nullptr || context->genericTypeParameters() == nullptr) return names;
        for (auto* entry : context->genericTypeParameters()->typeParameterList()->typeParameterEntry())
        {
            auto* type = entry->typeSpecifier();
            auto* generic = type != nullptr ? type->genericIdentifier() : nullptr;
            if (generic != nullptr && generic->Identifier() != nullptr
                && generic->genericTypeParameters() == nullptr
                && entry->pointer() == nullptr && entry->arrayTypeSuffix() == nullptr)
                names.push_back(generic->Identifier()->getText());
        }
        return names;
}

static GenericTemplateTypePattern GenericTemplatePatternOfType(
        CFlatParser::TypeSpecifierContext* type, const std::vector<std::string>& typeParams,
        LLVMBackend* compiler)
{
        GenericTemplateTypePattern pattern;
        if (type == nullptr)
        {
            pattern.valid = false;
            return pattern;
        }
        auto addArguments = [&](CFlatParser::GenericTypeParametersContext* args)
        {
            if (args == nullptr) return;
            for (auto* entry : args->typeParameterList()->typeParameterEntry())
            {
                if (entry->typeSpecifier() == nullptr)
                {
                    pattern.valid = false;
                    continue;
                }
                auto child = GenericTemplatePatternOfType(entry->typeSpecifier(), typeParams, compiler);
                child.pointerDepth += PointerDepthOf(entry->pointer());
                child.arrayView = entry->arrayTypeSuffix() != nullptr
                    && entry->arrayTypeSuffix()->getText() == "[]";
                pattern.valid &= child.valid;
                pattern.arguments.push_back(std::move(child));
            }
        };
        if (auto* generic = type->genericIdentifier(); generic != nullptr
            && generic->Identifier() != nullptr)
        {
            pattern.base = generic->Identifier()->getText();
            if (generic->genericTypeParameters() == nullptr
                && std::find(typeParams.begin(), typeParams.end(), pattern.base) != typeParams.end())
                pattern.parameter = true;
            else
            {
                pattern.base = compiler->ResolveTypeAlias(pattern.base);
                addArguments(generic->genericTypeParameters());
            }
        }
        else if (auto* qualified = type->qualifiedGenericIdentifier(); qualified != nullptr)
        {
            pattern.base = compiler->ResolveTypeAlias(qualified->getText());
            addArguments(qualified->genericTypeParameters());
        }
        else if (auto* tuple = type->tupleTypeSpecifier(); tuple != nullptr)
        {
            pattern.base = "tuple";
            for (auto* entry : tuple->tupleTypeEntry())
            {
                auto child = GenericTemplatePatternOfType(entry->typeSpecifier(), typeParams, compiler);
                child.pointerDepth += PointerDepthOf(entry->pointer());
                child.arrayView = entry->arrayTypeSuffix() != nullptr
                    && entry->arrayTypeSuffix()->getText() == "[]";
                pattern.valid &= child.valid;
                pattern.arguments.push_back(std::move(child));
            }
            if (tuple->tupleTypePackEntry() != nullptr) pattern.valid = false;
        }
        else if (auto* callable = type->functionPointerSpecifier(); callable != nullptr
                 && callable->typeSpecifier() != nullptr && callable->multiWordTypeSuffix() == nullptr)
        {
            // `function<R(A)>` / `Lambda<R(A)>` order like a generic instance over { R, A... }.
            pattern.base = callable->Lambda() != nullptr ? "@Lambda" : "@function";
            auto returnPattern = GenericTemplatePatternOfType(callable->typeSpecifier(), typeParams, compiler);
            returnPattern.pointerDepth += PointerDepthOf(callable->pointer());
            pattern.valid &= returnPattern.valid;
            pattern.arguments.push_back(std::move(returnPattern));
            if (auto* parameters = callable->functionPointerParamList(); parameters != nullptr)
                for (auto* parameter : parameters->functionPointerParam())
                {
                    if (parameter->Move() != nullptr || parameter->multiWordTypeSuffix() != nullptr)
                        pattern.valid = false;
                    auto child = GenericTemplatePatternOfType(parameter->typeSpecifier(), typeParams, compiler);
                    child.pointerDepth += PointerDepthOf(parameter->pointer());
                    child.arrayView = parameter->arrayTypeSuffix() != nullptr
                        && parameter->arrayTypeSuffix()->getText() == "[]";
                    if (parameter->arrayTypeSuffix() != nullptr && !child.arrayView) pattern.valid = false;
                    pattern.valid &= child.valid;
                    pattern.arguments.push_back(std::move(child));
                }
        }
        else if (type->functionPointerSpecifier() != nullptr)
        {
            pattern.valid = false;
        }
        else
            pattern.base = compiler->ResolveTypeAlias(type->getText());
        if (pattern.base.empty()) pattern.valid = false;
        return pattern;
}

static std::vector<GenericTemplateTypePattern> GenericFunctionParameterPatterns(
        CFlatParser::FunctionDefinitionContext* context, LLVMBackend* compiler)
{
        std::vector<GenericTemplateTypePattern> patterns;
        if (context == nullptr || context->parameterTypeList() == nullptr
            || context->parameterTypeList()->parameterList() == nullptr) return patterns;
        const auto typeParams = GenericFunctionTypeParameterNames(context);
        for (auto* parameter : context->parameterTypeList()->parameterList()->parameterDeclaration())
        {
            GenericTemplateTypePattern pattern;
            bool foundType = false;
            for (auto* spec : parameter->declarationSpecifiers()->declarationSpecifier())
            {
                if (spec->typeSpecifier() == nullptr) continue;
                pattern = GenericTemplatePatternOfType(spec->typeSpecifier(), typeParams, compiler);
                pattern.pointerDepth += PointerDepthOf(spec->pointer());
                pattern.arrayView = spec->arrayTypeSuffix() != nullptr
                    && spec->arrayTypeSuffix()->getText() == "[]";
                pattern.isConst = spec->typeQualifier() != nullptr
                    && spec->typeQualifier()->Const() != nullptr;
                foundType = true;
                break;
            }
            pattern.valid &= foundType;
            patterns.push_back(std::move(pattern));
        }
        return patterns;
}

static GenericTemplateTypePattern MakeRigidTemplatePattern(
        GenericTemplateTypePattern pattern, const std::vector<std::string>& typeParams)
{
        if (pattern.parameter)
        {
            auto it = std::find(typeParams.begin(), typeParams.end(), pattern.base);
            pattern.base = "@template-parameter-" + std::to_string(
                static_cast<size_t>(it - typeParams.begin()));
            pattern.parameter = false;
        }
        for (auto& child : pattern.arguments)
            child = MakeRigidTemplatePattern(std::move(child), typeParams);
        return pattern;
}

static bool SameGenericTemplatePattern(const GenericTemplateTypePattern& left,
                                       const GenericTemplateTypePattern& right)
{
        if (left.base != right.base || left.parameter != right.parameter
            || left.pointerDepth != right.pointerDepth || left.arrayView != right.arrayView
            || left.isConst != right.isConst || left.arguments.size() != right.arguments.size())
            return false;
        for (size_t i = 0; i < left.arguments.size(); ++i)
            if (!SameGenericTemplatePattern(left.arguments[i], right.arguments[i])) return false;
        return true;
}

static bool DeduceGenericTemplatePattern(const GenericTemplateTypePattern& pattern,
        const GenericTemplateTypePattern& argument,
        std::unordered_map<std::string, GenericTemplateTypePattern>& deductions)
{
        if (!pattern.valid || !argument.valid || argument.pointerDepth < pattern.pointerDepth
            || argument.arrayView != pattern.arrayView || argument.isConst != pattern.isConst)
            return false;
        if (pattern.parameter)
        {
            GenericTemplateTypePattern deduced = argument;
            deduced.pointerDepth -= pattern.pointerDepth;
            auto [it, inserted] = deductions.emplace(pattern.base, deduced);
            return inserted || SameGenericTemplatePattern(it->second, deduced);
        }
        if (pattern.pointerDepth != argument.pointerDepth || pattern.base != argument.base
            || pattern.arguments.size() != argument.arguments.size()) return false;
        for (size_t i = 0; i < pattern.arguments.size(); ++i)
            if (!DeduceGenericTemplatePattern(pattern.arguments[i], argument.arguments[i], deductions))
                return false;
        return true;
}

static bool CanDeduceGenericFunctionTemplate(
        const std::vector<GenericTemplateTypePattern>& target,
        const std::vector<GenericTemplateTypePattern>& source)
{
        if (target.size() != source.size()) return false;
        std::unordered_map<std::string, GenericTemplateTypePattern> deductions;
        for (size_t i = 0; i < target.size(); ++i)
            if (!DeduceGenericTemplatePattern(target[i], source[i], deductions)) return false;
        return true;
}

static bool GenericFunctionTemplateMoreSpecialized(
        CFlatParser::FunctionDefinitionContext* candidate,
        CFlatParser::FunctionDefinitionContext* other, LLVMBackend* compiler)
{
        auto* candidateList = candidate != nullptr ? candidate->parameterTypeList() : nullptr;
        auto* otherList = other != nullptr ? other->parameterTypeList() : nullptr;
        if (candidateList == nullptr || otherList == nullptr
            || candidateList->Ellipsis() != otherList->Ellipsis()) return false;
        auto candidatePatterns = GenericFunctionParameterPatterns(candidate, compiler);
        auto otherPatterns = GenericFunctionParameterPatterns(other, compiler);
        if (candidatePatterns.size() != otherPatterns.size()
            || std::any_of(candidatePatterns.begin(), candidatePatterns.end(),
                [](const auto& pattern) { return !pattern.valid; })
            || std::any_of(otherPatterns.begin(), otherPatterns.end(),
                [](const auto& pattern) { return !pattern.valid; })) return false;
        auto candidateParams = GenericFunctionTypeParameterNames(candidate);
        auto otherParams = GenericFunctionTypeParameterNames(other);
        auto rigidCandidate = candidatePatterns;
        auto rigidOther = otherPatterns;
        for (auto& pattern : rigidCandidate)
            pattern = MakeRigidTemplatePattern(std::move(pattern), candidateParams);
        for (auto& pattern : rigidOther)
            pattern = MakeRigidTemplatePattern(std::move(pattern), otherParams);
        return CanDeduceGenericFunctionTemplate(otherPatterns, rigidCandidate)
            && !CanDeduceGenericFunctionTemplate(candidatePatterns, rigidOther);
}

static std::string GenericFunctionCandidateDescription(
    const std::string& baseName, CFlatParser::FunctionDefinitionContext* context);

std::string MainListener::TryInferAndInstantiateFromArgs(const std::string& funcName,
        const std::vector<LLVMBackend::NamedVariable>& args,
        CFlatParser::ArgumentExpressionListContext* argList,
        std::vector<std::string>* deducedParameterTypes, bool instantiate,
        std::string* refusal, std::vector<std::string>* selectedTypeArgs, bool* ambiguous)
{
        if (refusal != nullptr) refusal->clear();
        if (ambiguous != nullptr) *ambiguous = false;
        auto templates = genericFunctionTemplates.find(funcName);
        if (templates == genericFunctionTemplates.end()) return {};
        std::string severalSignatures;
        auto severalSignaturesRefusal = [&]()
        {
            return std::format("cannot deduce a type from function '{}': it has more than one "
                "signature (an overload set or default parameters); declare a 'function<...>' "
                "variable with the signature you mean and pass that", severalSignatures);
        };
        // A deduction-guide query (selectedTypeArgs) always ranks, so a lone guide is still
        // checked for viability against every argument.
        if (templates->second.size() == 1 && selectedTypeArgs == nullptr)
        {
            std::vector<std::string> typeArgs;
            std::string mangled = TryInferAndInstantiateFromArgsCandidate(funcName, 0, args,
                argList, deducedParameterTypes, &typeArgs, instantiate, nullptr, false, false,
                &severalSignatures);
            if (instantiate && mangled.empty() && refusal != nullptr)
                *refusal = !severalSignatures.empty() ? severalSignaturesRefusal()
                    : std::format("no overload of '{}' matches the given arguments; candidates: '{}'",
                        funcName, GenericFunctionCandidateDescription(funcName,
                            compilerLLVM->MaterializeGenericFunction(funcName, 0)));
            if (!mangled.empty()) RecordOwnershipRemedies(mangled, funcName, 0, args, argList);
            return mangled;
        }
        struct Candidate
        {
            size_t index;
            std::vector<std::string> typeArgs;
            std::vector<std::string> parameterTypes;
            std::vector<LLVMBackend::TypeAndValue> parameterValues;
            std::vector<LLVMBackend::CxxConversionRank> conversionRanks;
            CFlatParser::FunctionDefinitionContext* context;
            bool wrongReturnOwnership = false;
            int lateBinding = 0;
            bool crashingConversion = false;
        };
        std::vector<Candidate> viable;
        std::vector<std::string> allCandidates;
        for (size_t index = 0; index < templates->second.size(); ++index)
        {
            auto* context = compilerLLVM->MaterializeGenericFunction(funcName, index);
            if (context == nullptr) continue;
            allCandidates.push_back(GenericFunctionCandidateDescription(funcName, context));
            auto* list = context->parameterTypeList();
            auto declarations = list != nullptr && list->parameterList() != nullptr
                ? list->parameterList()->parameterDeclaration()
                : std::vector<CFlatParser::ParameterDeclarationContext*>{};
            const bool variadic = list != nullptr && list->Ellipsis() != nullptr;
            if ((!variadic && args.size() > declarations.size())
                || (variadic && args.size() < declarations.size()))
                continue;
            bool defaultsCoverMissing = true;
            for (size_t i = args.size(); i < declarations.size(); ++i)
                if (declarations[i]->initializer() == nullptr) defaultsCoverMissing = false;
            if (!defaultsCoverMissing) continue;

            Candidate candidate{ index, {}, {}, {}, {}, context };
            // A constructor guide follows the single-template literal rule: two literals widen
            // and a literal adapts to a declared binding; two declared bindings still conflict.
            TryInferAndInstantiateFromArgsCandidate(funcName, index, args, argList,
                &candidate.parameterTypes, &candidate.typeArgs, false,
                &candidate.parameterValues, true, selectedTypeArgs != nullptr, &severalSignatures,
                &candidate.lateBinding);
            if (candidate.typeArgs.empty()) continue;
            const auto argumentMap = GenericParameterArgumentMap(
                declarations, args, argList, variadic);
            const size_t implicitArgumentPrefix = argList != nullptr
                ? args.size() - argList->argumentNamedExpression().size() : 0;
            bool pointerShapesMatch = true;
            for (size_t i = 0; i < declarations.size(); ++i)
            {
                if (argumentMap[i] == std::numeric_limits<size_t>::max()) continue;
                const size_t argumentIndex = argumentMap[i];
                size_t patternPointerDepth = 0;
                for (auto* specifier : declarations[i]->declarationSpecifiers()->declarationSpecifier())
                    if (specifier->typeSpecifier() != nullptr)
                    {
                        patternPointerDepth = PointerDepthOf(specifier->pointer());
                        break;
                    }
                if (patternPointerDepth == 0) continue;
                const auto& argumentType = args[argumentIndex].TypeAndValue;
                size_t argumentDepth = argumentType.IsArrayView ? 0
                    : static_cast<size_t>(std::max(argumentType.ValuePointerDepth(), 0));
                if (argumentIndex < implicitArgumentPrefix && argumentDepth == 0)
                    argumentDepth = 1;
                if (args[argumentIndex].IsStringLiteral)
                    argumentDepth = std::max(argumentDepth, size_t{1});
                const bool arrayDecay = argumentType.IsArrayView || argumentType.ConstArraySize > 0;
                const bool nullPointer = argumentType.TypeName == "nullptr_t"
                    || argumentType.TypeName == "nullptr";
                if (patternPointerDepth > argumentDepth && !arrayDecay && !nullPointer)
                {
                    pointerShapesMatch = false;
                    break;
                }
            }
            if (!pointerShapesMatch) continue;

            LLVMBackend::FunctionSymbol rankCandidate;
            rankCandidate.Function = nullptr;
            rankCandidate.Variadic = variadic;
            const size_t fixedArguments = std::min(args.size(), candidate.parameterValues.size());
            rankCandidate.Parameters.assign(candidate.parameterValues.begin(),
                candidate.parameterValues.begin() + fixedArguments);
            // A constructor guide binds named arguments (`Box(v: 3)`) by its parameter names.
            if (selectedTypeArgs != nullptr)
                for (size_t i = 0; i < rankCandidate.Parameters.size() && i < declarations.size(); ++i)
                    if (auto* declarator = declarations[i]->declarator())
                        rankCandidate.Parameters[i].VariableName =
                            getDirectDeclName(declarator->directDeclarator());
            auto matched = compilerLLVM->MatchFunction(args, rankCandidate.Parameters,
                rankCandidate.Variadic, true);
            if (matched.size() != args.size()) continue;
            for (size_t i = 0; i < matched.size() && i < rankCandidate.Parameters.size(); ++i)
            {
                candidate.wrongReturnOwnership |= compilerLLVM->FuncPtrReturnOwnershipDiffers(
                    matched[i], rankCandidate.Parameters[i]);
                candidate.crashingConversion |= compilerLLVM->IsOwningFunctionValueToClosure(
                    matched[i], rankCandidate.Parameters[i]);
            }
            candidate.conversionRanks = compilerLLVM->RankCxxConversionSequences(matched, rankCandidate);
            candidate.conversionRanks.resize(args.size());
            bool conversionViable = true;
            for (size_t i = 0; i < candidate.conversionRanks.size(); ++i)
            {
                auto& rank = candidate.conversionRanks[i];
                if (i >= rankCandidate.Parameters.size())
                {
                    rank.rank = LLVMBackend::kCxxEllipsisRank;
                    rank.cxxViable = true;
                    continue;
                }
                if (rank.rank == LLVMBackend::kCxxNonViableRank)
                {
                    conversionViable = false;
                    break;
                }
                if (rank.rank < 0)
                {
                    const std::string sourceType = !matched[i].TypeAndValue.TypeName.empty()
                        ? matched[i].TypeAndValue.TypeName
                        : !matched[i].LiteralIdentity.empty() ? matched[i].LiteralIdentity.get()
                        : matched[i].InferSourceTypeName.get();
                    // A callable parameter spells `<c_fn_ptr>` / `<closure_fat_ptr>`; its encoded name matches the argument.
                    const std::string targetType = i < candidate.parameterValues.size()
                        && (candidate.parameterValues[i].TypeName == "__c_fn_ptr"
                            || candidate.parameterValues[i].TypeName == "__closure_fat_ptr")
                        ? candidate.parameterValues[i].TypeName : candidate.parameterTypes[i];
                    rank.rank = !sourceType.empty() && !targetType.empty()
                        && compilerLLVM->ResolveTypeAlias(sourceType)
                            == compilerLLVM->ResolveTypeAlias(targetType) ? 0 : 2;
                }
                const auto& parameter = rankCandidate.Parameters[i];
                // Generic ranking must keep the native alias-versus-value rvalue preference.
                if (parameter.IsAlias && !parameter.Pointer && !parameter.IsRvalueRef
                    && (args[i].IsRvalue || args[i].IsExplicitMove))
                    rank.rank = std::max(rank.rank, 1);
                rank.cxxViable = true;
            }
            if (!conversionViable) continue;
            viable.push_back(std::move(candidate));
        }
        auto candidateList = [&](const std::vector<std::string>& names)
        {
            std::string list;
            for (size_t i = 0; i < names.size(); ++i)
                list += (i == 0 ? "'" : " and '") + names[i] + "'";
            return list;
        };
        if (viable.empty())
        {
            if (refusal != nullptr)
                *refusal = !severalSignatures.empty() ? severalSignaturesRefusal()
                    : std::format("no overload of '{}' matches the given arguments; candidates: {}",
                        funcName, candidateList(allCandidates));
            return {};
        }
        // A callable slot with the wrong return ownership ('move' / 'alias') cannot bind: it loses to
        // any candidate without one, and stays only to print its located refusal.
        auto preferOthers = [&](auto yields) {
            if (!std::all_of(viable.begin(), viable.end(), yields)) std::erase_if(viable, yields);
        };
        preferOthers([](const Candidate& c) { return c.crashingConversion; });
        preferOthers([](const Candidate& c) { return c.wrongReturnOwnership; });
        // A pointee bound only through a 'move' / 'alias' return yields too: among wrong ones, and
        // for a `function<>` value, whose exact-type candidate keeps the call.
        preferOthers([](const Candidate& c) {
            return c.lateBinding == 2 || (c.lateBinding == 1 && c.wrongReturnOwnership); });
        std::vector<bool> dominated(viable.size(), false);
        for (size_t i = 0; i < viable.size(); ++i)
            for (size_t j = 0; j < viable.size(); ++j)
            {
                if (i == j || dominated[j]) continue;
                bool crossing = false;
                if (compilerLLVM->CompareCxxConversionRanks(viable[i].conversionRanks,
                        viable[j].conversionRanks, crossing) == -1 && !crossing)
                    dominated[j] = true;
            }
        std::vector<size_t> best;
        for (size_t i = 0; i < viable.size(); ++i)
            if (!dominated[i]) best.push_back(i);
        if (best.size() > 1)
        {
            std::vector<bool> partiallyDominated(best.size(), false);
            for (size_t i = 0; i < best.size(); ++i)
                for (size_t j = 0; j < best.size(); ++j)
                    if (i != j && !partiallyDominated[j]
                        && GenericFunctionTemplateMoreSpecialized(viable[best[i]].context,
                            viable[best[j]].context, compilerLLVM))
                        partiallyDominated[j] = true;
            std::vector<size_t> ordered;
            for (size_t i = 0; i < best.size(); ++i)
                if (!partiallyDominated[i]) ordered.push_back(best[i]);
            best = std::move(ordered);
        }
        if (best.size() != 1)
        {
            if (ambiguous != nullptr) *ambiguous = best.size() > 1;
            if (refusal != nullptr)
            {
                std::vector<std::string> bestNames;
                bestNames.reserve(bestNames.size() + best.size());
                for (size_t index : best)
                    bestNames.push_back(GenericFunctionCandidateDescription(funcName,
                        viable[index].context));
                *refusal = std::format("ambiguous call to '{}': candidates {}",
                    funcName, candidateList(bestNames));
            }
            return {};
        }
        const Candidate& selected = viable[best.front()];
        if (deducedParameterTypes != nullptr)
            *deducedParameterTypes = selected.parameterTypes;
        if (selectedTypeArgs != nullptr) *selectedTypeArgs = selected.typeArgs;
        if (!instantiate) return {};
        std::string instance = InstantiateGenericFunction(funcName, selected.typeArgs, selected.index);
        if (!instance.empty())
            RecordOwnershipRemedies(instance, funcName, selected.index, args, argList);
        return instance;
}

void MainListener::RecordOwnershipRemedies(const std::string& instance, const std::string& funcName,
        size_t candidateIndex, const std::vector<LLVMBackend::NamedVariable>& args,
        CFlatParser::ArgumentExpressionListContext* argList)
{
        auto* funcCtx = compilerLLVM->MaterializeGenericFunction(funcName, candidateIndex);
        auto* list = funcCtx != nullptr ? funcCtx->parameterTypeList() : nullptr;
        if (list == nullptr || list->parameterList() == nullptr) return;
        const auto declarations = list->parameterList()->parameterDeclaration();
        const auto typeParams = GenericFunctionTypeParameterNames(funcCtx);
        const auto argumentMap = GenericParameterArgumentMap(declarations, args, argList,
            list->Ellipsis() != nullptr);
        for (size_t i = 0; i < declarations.size(); ++i)
        {
            if (argumentMap[i] == std::numeric_limits<size_t>::max()
                || !compilerLLVM->FuncPtrReturnsOwnedPointer(args[argumentMap[i]])) continue;
            CFlatParser::FunctionPointerSpecifierContext* callable = nullptr;
            for (auto* specifier : declarations[i]->declarationSpecifiers()->declarationSpecifier())
                if (callable == nullptr && specifier->typeSpecifier() != nullptr)
                    callable = specifier->typeSpecifier()->functionPointerSpecifier();
            auto* declarator = declarations[i]->declarator();
            if (callable == nullptr || declarator == nullptr || callable->functionReturnQualifier() != nullptr
                || callable->typeSpecifier() == nullptr) continue;
            auto* returned = callable->typeSpecifier()->genericIdentifier();
            if (returned == nullptr || returned->Identifier() == nullptr
                || returned->genericTypeParameters() != nullptr) continue;
            const std::string name = returned->Identifier()->getText();
            if (std::find(typeParams.begin(), typeParams.end(), name) == typeParams.end()) continue;
            std::string parameters;
            bool namedAgain = false;
            if (auto* params = callable->functionPointerParamList(); params != nullptr)
            {
                parameters = params->getStart()->getInputStream()->getText(antlr4::misc::Interval(
                    params->getStart()->getStartIndex(), params->getStop()->getStopIndex()));
                for (auto* parameter : params->functionPointerParam())
                    if (auto* type = parameter->typeSpecifier(); type != nullptr
                        && type->genericIdentifier() != nullptr
                        && type->genericIdentifier()->Identifier() != nullptr)
                        namedAgain |= type->genericIdentifier()->Identifier()->getText() == name;
            }
            // A bare U deduced as a pointer re-spells as U*, which a second use of U would not follow.
            const int depth = PointerDepthOf(callable->pointer());
            if (depth == 0 && namedAgain) continue;
            compilerLLVM->ownershipRemedies_[instance + " "
                + getDirectDeclName(declarator->directDeclarator())] = std::format("{}<move {}{}({})>",
                    callable->Lambda() != nullptr ? "Lambda" : "function", name,
                    std::string(std::max(depth, 1), '*'), parameters);
        }
}

std::string MainListener::DeduceNativeConstructorTemplate(const std::string& base,
        CFlatParser::ArgumentExpressionListContext* argList, antlr4::ParserRuleContext* site)
{
        auto* compiler = compilerLLVM;
        auto typeParamsIt = genericStructTypeParams.find(base);
        if (argList == nullptr || typeParamsIt == genericStructTypeParams.end()
            || typeParamsIt->second.empty())
            return {};
        const std::vector<std::string> typeParams = typeParamsIt->second;
        std::string example;
        for (size_t i = 0; i < typeParams.size(); ++i)
            example += (i == 0 ? "" : ", ") + std::string("int");
        example = base + "<" + example + ">";

        std::vector<CFlatParser::AggregateMemberContext*> members;
        if (genericStructTemplates.count(base) != 0)
        {
            if (auto* definition = compiler->MaterializeGenericStruct(base))
                members = definition->aggregateMember();
        }
        else if (auto* definition = compiler->MaterializeGenericClass(base))
            members = definition->aggregateMember();
        const size_t dot = base.rfind('.');
        const std::string simpleName = dot == std::string::npos ? base : base.substr(dot + 1);
        // Constructors are the guides; one inside an `if const` member block carries its arm
        // conditions, checked against the type arguments it deduces (a false arm is not viable).
        struct Guide
        {
            CFlatParser::FunctionDefinitionContext* function;
            std::vector<std::pair<CFlatParser::ExpressionContext*, bool>> conditions;
        };
        std::vector<Guide> guides;
        std::function<void(const std::vector<CFlatParser::AggregateMemberContext*>&,
            const std::vector<std::pair<CFlatParser::ExpressionContext*, bool>>&)> collectGuides;
        std::function<void(CFlatParser::IfConstMemberContext*,
            std::vector<std::pair<CFlatParser::ExpressionContext*, bool>>)> collectIfConst;
        collectGuides = [&](const auto& list, const auto& conditions) {
            for (auto* member : list)
            {
                if (auto* ifConst = member->ifConstMember()) collectIfConst(ifConst, conditions);
                else if (auto* function = member->functionDefinition();
                    function != nullptr && function->declarationSpecifiers() == nullptr
                    && function->genericTypeParameters() == nullptr
                    && getFunctionName(function) == simpleName)
                    guides.push_back({ function, conditions });
            }
        };
        collectIfConst = [&](CFlatParser::IfConstMemberContext* ifConst, auto conditions) {
            const auto blocks = ifConst->ifConstMemberBlock();
            if (blocks.empty() || ifConst->expression() == nullptr) return;
            auto taken = conditions;
            taken.emplace_back(ifConst->expression(), true);
            collectGuides(blocks[0]->aggregateMember(), taken);
            conditions.emplace_back(ifConst->expression(), false);
            if (auto* elseIf = ifConst->ifConstMember()) collectIfConst(elseIf, conditions);
            else if (blocks.size() > 1) collectGuides(blocks[1]->aggregateMember(), conditions);
        };
        collectGuides(members, {});

        // Type every argument through the normal expression path; nothing it emits survives.
        std::vector<LLVMBackend::NamedVariable> args;
        for (auto* named : argList->argumentNamedExpression())
        {
            if (named->assignmentExpression() == nullptr)
            {
                LogErrorContext(site, std::format(
                    "cannot deduce the type arguments of generic type '{}' from a brace-list "
                    "argument; write them explicitly, for example {}", base, example));
                return {};
            }
            auto arg = TypeOnlyDeductionArgument(named->assignmentExpression());
            // VariableName is the named-argument label at a call, never the argument's own name.
            arg.TypeAndValue.VariableName = named->Identifier() != nullptr
                ? named->Identifier()->getText() : std::string();
            args.push_back(std::move(arg));
        }

        std::vector<std::string> typeArgs;
        std::string mangled;
        // The copy deduction candidate: one argument that already is an instance of the template.
        if (args.size() == 1 && !args.front().TypeAndValue.Pointer
            && !args.front().TypeAndValue.IsArrayView
            && MangledBase(args.front().TypeAndValue.TypeName) == base)
            mangled = args.front().TypeAndValue.TypeName;
        else if (guides.empty())
        {
            LogErrorContext(site, std::format(
                "cannot deduce the type arguments of generic type '{}': it declares no constructor "
                "to deduce them from; write them explicitly, for example {}", base, example));
            return {};
        }
        else
        {
            // Register a set of constructors as a transient generic-function overload set so the
            // generic call resolver ranks them: deduction, conversion ranks, partial ordering.
            const std::string key = base + ".<constructor deduction>";
            // Removed on every exit: a diagnostic inside the ranking unwinds through here.
            struct GuideRegistration
            {
                MainListener* self;
                const std::string& key;
                const std::vector<std::string>& candidateKeys;
                decltype(constructorGuideTypeParams) savedGuides = constructorGuideTypeParams;
                ~GuideRegistration()
                {
                    constructorGuideTypeParams = savedGuides;
                    self->genericFunctionTemplates.erase(key);
                    for (const auto& candidateKey : candidateKeys)
                    {
                        self->genericFunctionTypeParams.erase(candidateKey);
                        self->compilerLLVM->gts.genericTemplateNamespace.erase(candidateKey);
                    }
                }
            };
            const std::string declaringNamespace = DeclaringNamespaceOf(compiler, base);
            auto rankGuides = [&](const std::vector<CFlatParser::FunctionDefinitionContext*>& set,
                                  std::vector<std::string>& selected, bool& isAmbiguous) {
                std::unordered_map<const CFlatParser::FunctionDefinitionContext*,
                    std::vector<std::string>> guideParams;
                std::vector<std::string> candidateKeys{ key };
                for (size_t i = 0; i < set.size(); ++i)
                {
                    guideParams[set[i]] = typeParams;
                    candidateKeys.push_back(GenericTemplateState::GenericFunctionCandidateKey(key, i));
                }
                GuideRegistration registration{ this, key, candidateKeys };
                genericFunctionTemplates[key] = set;
                for (const auto& candidateKey : candidateKeys)
                {
                    genericFunctionTypeParams[candidateKey] = typeParams;
                    compiler->gts.genericTemplateNamespace[candidateKey] = declaringNamespace;
                }
                constructorGuideTypeParams = &guideParams;
                TryInferAndInstantiateFromArgs(key, args, argList, nullptr, false, nullptr,
                    &selected, &isAmbiguous);
            };
            // An `if const` arm holds when its condition, with the deduced arguments bound, matches.
            auto conditionsHold = [&](const Guide& guide, const std::vector<std::string>& bound) {
                struct RestoreSubstitutions
                {
                    TypeSubstitutionMap& target;
                    TypeSubstitutionMap saved;
                    ~RestoreSubstitutions() { target = std::move(saved); }
                } restore{ activeTypeSubstitutions, activeTypeSubstitutions };
                for (size_t i = 0; i < typeParams.size() && i < bound.size(); ++i)
                    activeTypeSubstitutions.Bind(typeParams[i], bound[i]);
                for (const auto& [condition, expected] : guide.conditions)
                {
                    const int decision = DecideIfConstCondition(condition);
                    if (decision < 0 || (decision != 0) != expected) return false;
                }
                return true;
            };
            std::vector<CFlatParser::FunctionDefinitionContext*> viable;
            for (const auto& guide : guides)
            {
                if (!guide.conditions.empty())
                {
                    std::vector<std::string> own;
                    bool ownAmbiguous = false;
                    rankGuides({ guide.function }, own, ownAmbiguous);
                    if (own.size() != typeParams.size() || !conditionsHold(guide, own)) continue;
                }
                viable.push_back(guide.function);
            }
            bool ambiguous = false;
            if (!viable.empty()) rankGuides(viable, typeArgs, ambiguous);
            if (typeArgs.size() != typeParams.size())
            {
                LogErrorContext(site, ambiguous
                    ? std::format("ambiguous type argument deduction for generic type '{}': more "
                        "than one constructor matches these arguments equally well; write the type "
                        "arguments explicitly, for example {}", base, example)
                    : std::format("cannot deduce the type arguments of generic type '{}' from these "
                        "arguments: no constructor deduces every type parameter from them; write "
                        "them explicitly, for example {}", base, example));
                return {};
            }
            mangled = MangleGenericInstance(*compiler, base, typeArgs);
            QueueGenericInstantiation(base, typeArgs, mangled, site);
            NeedPendingInstance(mangled);
            LLVMBackend::BuilderStateGuard savedState(compiler);
            ProcessPendingInstantiations();
        }
        return mangled;
}

LLVMBackend::NamedVariable MainListener::TypeOnlyDeductionArgument(
        CFlatParser::AssignmentExpressionContext* expr)
{
        LLVMBackend::NamedVariable arg;
        const auto operand = EvaluateOperandTypeOnly([&]() {
            auto value = ParseAssignmentExpressionNamed(expr);
            // A constant (literal, null, string global) outlives the erased region.
            if (llvm::isa_and_nonnull<llvm::Constant>(value.Primary))
                arg.Primary = value.Primary;
            arg.IsStringLiteral = value.IsStringLiteral;
            arg.IsRvalue = value.IsRvalue;
            arg.IsTopLevelConst = value.IsTopLevelConst;
            return value;
        });
        arg.TypeAndValue = operand.Type;
        arg.OriginalArgumentType = operand.Type;
        arg.HasOriginalArgumentType = true;
        arg.InferSourceTypeName = operand.Type.TypeName.empty()
            ? operand.SourceTypeName : operand.Type.TypeName;
        arg.BaseType = operand.ValueType != nullptr ? operand.ValueType : operand.BaseType;
        arg.IsStringLiteral = arg.IsStringLiteral || operand.IsStringLiteral;
        return arg;
}

bool MainListener::NativeTemplateDeclaresConstructor(const std::string& base)
{
        auto* compiler = compilerLLVM;
        std::vector<CFlatParser::AggregateMemberContext*> members;
        if (genericStructTemplates.count(base) != 0)
        {
            if (auto* definition = compiler->MaterializeGenericStruct(base))
                members = definition->aggregateMember();
        }
        else if (auto* definition = compiler->MaterializeGenericClass(base))
            members = definition->aggregateMember();
        const size_t dot = base.rfind('.');
        const std::string simpleName = dot == std::string::npos ? base : base.substr(dot + 1);
        // A constructor in an `if const` arm counts too: any arm may declare it.
        std::function<bool(CFlatParser::IfConstMemberContext*)> ifConstDeclares;
        std::function<bool(const std::vector<CFlatParser::AggregateMemberContext*>&)> listDeclares;
        listDeclares = [&](const std::vector<CFlatParser::AggregateMemberContext*>& list) {
            for (auto* member : list)
            {
                if (auto* ifConst = member->ifConstMember())
                {
                    if (ifConstDeclares(ifConst)) return true;
                }
                else if (auto* function = member->functionDefinition();
                    function != nullptr && function->declarationSpecifiers() == nullptr
                    && function->genericTypeParameters() == nullptr
                    && getFunctionName(function) == simpleName)
                    return true;
            }
            return false;
        };
        ifConstDeclares = [&](CFlatParser::IfConstMemberContext* ifConst) {
            for (auto* block : ifConst->ifConstMemberBlock())
                if (listDeclares(block->aggregateMember())) return true;
            return ifConst->ifConstMember() != nullptr && ifConstDeclares(ifConst->ifConstMember());
        };
        return listDeclares(members);
}

std::string MainListener::DeduceDesignatedAggregateTemplate(const std::string& base,
        CFlatParser::InitializerListContext* list, antlr4::ParserRuleContext* site)
{
        auto* compiler = compilerLLVM;
        auto typeParamsIt = genericStructTypeParams.find(base);
        if (list == nullptr || typeParamsIt == genericStructTypeParams.end()
            || typeParamsIt->second.empty())
            return {};
        const std::vector<std::string> typeParams = typeParamsIt->second;
        std::string example;
        for (size_t i = 0; i < typeParams.size(); ++i)
            example += (i == 0 ? "" : ", ") + std::string("int");
        example = base + "<" + example + ">";

        std::vector<CFlatParser::AggregateMemberContext*> members;
        if (genericStructTemplates.count(base) != 0)
        {
            if (auto* definition = compiler->MaterializeGenericStruct(base))
                members = definition->aggregateMember();
        }
        else if (auto* definition = compiler->MaterializeGenericClass(base))
            members = definition->aggregateMember();

        // A field declared as exactly a type parameter (`T value;`, no pointer, array or '?') binds it.
        std::unordered_map<std::string, std::string> fieldParam;
        for (auto* member : members)
        {
            auto* decl = member->declaration();
            if (decl == nullptr || decl->initDeclaratorList() == nullptr || decl->declarationSpecifiers() == nullptr)
                continue;
            std::string paramName;
            for (auto* spec : decl->declarationSpecifiers()->declarationSpecifier())
            {
                auto* ts = spec->typeSpecifier();
                if (ts == nullptr) continue;
                auto* gid = ts->genericIdentifier();
                if (gid != nullptr && gid->Identifier() != nullptr && gid->genericTypeParameters() == nullptr
                    && spec->pointer() == nullptr && spec->arrayTypeSuffix() == nullptr && spec->Question() == nullptr)
                {
                    const std::string name = gid->Identifier()->getText();
                    if (std::find(typeParams.begin(), typeParams.end(), name) != typeParams.end())
                        paramName = name;
                }
                break;
            }
            if (paramName.empty()) continue;
            for (auto* init : decl->initDeclaratorList()->initDeclarator())
            {
                auto* declarator = init->declarator();
                if (declarator == nullptr || declarator->directDeclarator() == nullptr
                    || declarator->directDeclarator()->LeftBracket() != nullptr)
                    continue;
                fieldParam[getDirectDeclName(declarator->directDeclarator())] = paramName;
            }
        }

        // Each named field binds its parameter: a declared type conflicts with another declared
        // type; a literal's default type adapts to a declared one, and two literals widen.
        struct Binding
        {
            std::string type;
            bool declared = false;
            bool weak = false;
        };
        std::unordered_map<std::string, Binding> bound;
        for (auto* field : list->fieldInit())
        {
            if (field->Identifier() == nullptr || field->assignmentExpression().size() != 1
                || field->LeftBrace() != nullptr)
                continue;
            auto param = fieldParam.find(field->Identifier()->getText());
            if (param == fieldParam.end()) continue;
            auto* expr = field->assignmentExpression(0);
            auto arg = TypeOnlyDeductionArgument(expr);
            std::string literal = arg.LiteralIdentity;
            if (literal.empty())
                literal = GenericLiteralExpressionIdentity(expr, arg.HasOriginalArgumentType
                    ? arg.OriginalArgumentType.get().TypeName : arg.TypeAndValue.TypeName);
            // The field binds exactly as a constructor parameter `T v` would bind the argument.
            const auto deduced = DeduceArgumentTypeSpelling(arg, literal, 0, false, false);
            const std::string& type = deduced.type;
            const bool declared = !deduced.fromLiteral;
            if (type.empty()) continue;
            auto prev = bound.find(param->second);
            if (prev == bound.end())
            {
                bound[param->second] = { type, declared, deduced.weak };
                continue;
            }
            Binding& current = prev->second;
            // A named function never overrides another field's binding, in either order.
            if (current.weak != deduced.weak)
            {
                if (current.weak) current = { type, declared, false };
                continue;
            }
            if (current.declared && declared && current.type != type)
            {
                LogErrorContext(site, std::format("cannot deduce the type arguments of generic type '{}' "
                    "from these fields: no field deduces every type parameter from them; write them "
                    "explicitly, for example {}", base, example));
                return {};
            }
            if (!current.declared && declared) current = { type, true };
            else if (!current.declared && !declared && current.type != type
                && LiteralDefaultBits(current.type) < LiteralDefaultBits(type))
                current.type = type;
        }

        std::vector<std::string> typeArgs;
        for (const auto& name : typeParams)
        {
            auto found = bound.find(name);
            if (found == bound.end())
            {
                RejectMissingNativeTemplateTypeArgs(site, base, typeParams);
                return {};
            }
            typeArgs.push_back(found->second.type);
        }
        std::string mangled = MangleGenericInstance(*compiler, base, typeArgs);
        QueueGenericInstantiation(base, typeArgs, mangled, site);
        NeedPendingInstance(mangled);
        LLVMBackend::BuilderStateGuard savedState(compiler);
        ProcessPendingInstantiations();
        return mangled;
}

std::string MainListener::TryInferAndInstantiateFromFuncPtrCandidate(
        const std::string& funcName, size_t candidateIndex,
        const LLVMBackend::TypeAndValue& destSig, std::string& refusal)
{
        auto templateIt = genericFunctionTemplates.find(funcName);
        if (templateIt == genericFunctionTemplates.end()
            || candidateIndex >= templateIt->second.size()) return {};
        const std::string candidateKey =
            GenericTemplateState::GenericFunctionCandidateKey(funcName, candidateIndex);
        auto* funcCtx = compilerLLVM->MaterializeGenericFunction(funcName, candidateIndex);
        if (funcCtx == nullptr) return {};
        auto typeParamsIt = genericFunctionTypeParams.find(candidateKey);
        if (typeParamsIt == genericFunctionTypeParams.end() && candidateIndex == 0)
            typeParamsIt = genericFunctionTypeParams.find(funcName);
        if (typeParamsIt == genericFunctionTypeParams.end()) return {};
        const auto& typeParams = typeParamsIt->second;
        if (typeParams.empty()) return {};

        LLVMBackend::TypeAndValue destReturn;
        std::vector<LLVMBackend::TypeAndValue> destParams;
        compilerLLVM->UnpackFuncPtrSignature(destSig, destReturn, destParams);
        if (destSig.FuncPtrReturnConstMask >= 0)
            destReturn.ConstMask = static_cast<uint32_t>(destSig.FuncPtrReturnConstMask);
        for (size_t i = 0; i < destParams.size() && i < destSig.Rare.get().FuncPtrParams.size(); ++i)
            if (destSig.Rare.get().FuncPtrParams[i].ConstMask >= 0)
                destParams[i].ConstMask = static_cast<uint32_t>(destSig.Rare.get().FuncPtrParams[i].ConstMask);
            else if (destSig.Rare.get().FuncPtrParams[i].IsPointeeConst)
                destParams[i].ConstMask = 1;
        auto* paramList = funcCtx->parameterTypeList();
        auto paramDecls = paramList != nullptr && paramList->parameterList() != nullptr
            ? paramList->parameterList()->parameterDeclaration()
            : std::vector<CFlatParser::ParameterDeclarationContext*>{};
        if (paramDecls.size() != destParams.size()) return {};

        std::unordered_map<std::string, std::string> inferred;
        bool conflict = false;
        auto deduce = [&](const LLVMBackend::TypeAndValue& pattern,
                          const LLVMBackend::TypeAndValue& actual) {
            auto typeParam = std::find(typeParams.begin(), typeParams.end(), pattern.TypeName);
            if (typeParam == typeParams.end()) return;

            const int patternDepth = pattern.Pointer
                ? std::max(pattern.PointerDepth, 1) : 0;
            const int actualDepth = actual.Pointer
                ? std::max(actual.PointerDepth, 1) : 0;
            const bool patternPointeeConst = (pattern.ConstMask & 1u) != 0;
            if (actualDepth < patternDepth)
            {
                conflict = true;
                return;
            }
            std::string argType = actual.TypeName;
            const int remainingDepth = actualDepth - patternDepth;
            argType += std::string(remainingDepth, '*');
            if ((actual.ConstMask & 1u) != 0 && !patternPointeeConst)
                argType = remainingDepth == 0
                    ? "(const " + argType + ")"
                    : JoinConstTypeArgument(argType, 1);
            if (argType.empty())
            {
                conflict = true;
                return;
            }
            auto [it, inserted] = inferred.emplace(pattern.TypeName, argType);
            if (!inserted && it->second != argType) conflict = true;
        };

        LLVMBackend::DeclTypeAndValue returnPattern = getFunctionReturnType(funcCtx);
        if (funcCtx->declarationSpecifiers() != nullptr)
            for (auto* spec : funcCtx->declarationSpecifiers()->declarationSpecifier())
            {
                auto* typeSpec = spec->typeSpecifier();
                auto* genericType = typeSpec != nullptr ? typeSpec->genericIdentifier() : nullptr;
                if (genericType == nullptr || genericType->Identifier() == nullptr) continue;
                const std::string name = genericType->Identifier()->getText();
                if (std::find(typeParams.begin(), typeParams.end(), name) == typeParams.end()) continue;
                returnPattern = {};
                returnPattern.TypeName = name;
                returnPattern.Pointer = spec->pointer() != nullptr;
                returnPattern.PointerDepth = PointerDepthOf(spec->pointer());
                break;
            }
        deduce(returnPattern, destReturn);
        for (size_t i = 0; i < paramDecls.size(); ++i)
        {
            auto paramPattern = ParseDeclarationSpecifiers(
                paramDecls[i]->declarationSpecifiers());
            deduce(paramPattern, destParams[i]);
        }

        if (conflict)
        {
            refusal = std::format(
                "cannot deduce generic function '{}' from destination '{}': conflicting or incompatible type deductions",
                funcName, compilerLLVM->FuncPtrSpellingOf(destSig));
            return {};
        }
        if (inferred.size() != typeParams.size())
        {
            std::vector<std::string> missing;
            for (const auto& param : typeParams)
                if (inferred.find(param) == inferred.end()) missing.push_back(param);
            std::string names;
            for (size_t i = 0; i < missing.size(); ++i)
            {
                if (i != 0) names += ", ";
                names += missing[i];
            }
            refusal = std::format(
                "cannot deduce generic function '{}' from destination '{}': no deduction for template parameter(s) {}",
                funcName, compilerLLVM->FuncPtrSpellingOf(destSig), names);
            return {};
        }

        std::vector<std::string> typeArgs;
        typeArgs.reserve(typeArgs.size() + typeParams.size());
        for (const auto& param : typeParams)
            typeArgs.push_back(inferred.at(param));
        return InstantiateGenericFunction(funcName, typeArgs, candidateIndex);
}

// Original source text of a rule, so `const T*` keeps its spaces (getText() glues tokens).
static std::string GenericFunctionCandidateSourceText(antlr4::ParserRuleContext* ctx)
{
        if (ctx == nullptr || ctx->getStart() == nullptr || ctx->getStop() == nullptr
            || ctx->getStop()->getStopIndex() < ctx->getStart()->getStartIndex())
            return ctx != nullptr ? ctx->getText() : std::string();
        return ctx->getStart()->getInputStream()->getText(antlr4::misc::Interval(
            ctx->getStart()->getStartIndex(), ctx->getStop()->getStopIndex()));
}

static std::string GenericFunctionCandidateDescription(
        const std::string& baseName, CFlatParser::FunctionDefinitionContext* context)
{
        if (context == nullptr) return baseName;
        std::string description = baseName;
        if (context->genericTypeParameters() != nullptr)
            description += GenericFunctionCandidateSourceText(context->genericTypeParameters());
        description += "(";
        if (context->parameterTypeList() != nullptr
            && context->parameterTypeList()->parameterList() != nullptr)
        {
            auto parameters = context->parameterTypeList()->parameterList()->parameterDeclaration();
            for (size_t i = 0; i < parameters.size(); ++i)
            {
                if (i != 0) description += ", ";
                description += GenericFunctionCandidateSourceText(parameters[i]->declarationSpecifiers());
            }
        }
        description += ")";
        return description;
}

bool MainListener::TryBindCxxFunctionTemplateValue(antlr4::ParserRuleContext* site,
        const std::string& templateName, const std::vector<std::string>& explicitArgs,
        const std::string& displayName, const std::string& sourceName,
        std::string& registeredName, const LLVMBackend::TypeAndValue* expected)
{
        registeredName.clear();
        LLVMBackend::TypeAndValue destination = expected != nullptr ? *expected : declExpectedType;
        if (destination.Rare.get().FuncPtrReturnTypeName.empty() && !destination.Pointer)
            if (const auto* encoded = compilerLLVM->GetEncodedClosureType(destination.TypeName))
                destination = *encoded;
        std::string error;
        if (compilerLLVM->RequestCxxFunctionTemplateValue(templateName, explicitArgs, destination,
                                                          sourceName, registeredName, error))
            return true;
        // Relayed clang text keeps its "clang: " prefix (ruling 2026-09-27).
        if (!error.empty())
            LogErrorContext(site, std::format(
                "C++ function template '{}' has no specialization of the function type it is "
                "bound to: {}{}", displayName, error.starts_with("clang: ") ? "" : "clang: ", error));
        return false;
}

std::string MainListener::TryInferAndInstantiateFromFuncPtr(const std::string& funcName,
        const LLVMBackend::TypeAndValue& destSig, std::string& refusal,
        const std::vector<size_t>* allowedCandidateIndices)
{
        auto templates = genericFunctionTemplates.find(funcName);
        if (templates == genericFunctionTemplates.end()) return {};
        struct Candidate
        {
            size_t index;
            std::string mangled;
            CFlatParser::FunctionDefinitionContext* context;
        };
        std::vector<Candidate> viable;
        std::vector<std::string> refusals;
        std::vector<std::string> considered;
        for (size_t index = 0; index < templates->second.size(); ++index)
        {
            if (allowedCandidateIndices != nullptr
                && std::find(allowedCandidateIndices->begin(), allowedCandidateIndices->end(), index)
                    == allowedCandidateIndices->end())
                continue;
            auto* context = compilerLLVM->MaterializeGenericFunction(funcName, index);
            if (context == nullptr) continue;
            considered.push_back(GenericFunctionCandidateDescription(funcName, context));
            std::string candidateRefusal;
            std::string mangled = TryInferAndInstantiateFromFuncPtrCandidate(
                funcName, index, destSig, candidateRefusal);
            if (mangled.empty())
            {
                if (!candidateRefusal.empty()) refusals.push_back(candidateRefusal);
                continue;
            }
            auto instantiated = compilerLLVM->functionTable.find(
                compilerLLVM->ResolveQualifiedName(mangled));
            if (instantiated == compilerLLVM->functionTable.end()) continue;
            const bool bindable = std::any_of(instantiated->second.begin(),
                instantiated->second.end(), [&](const auto& symbol) {
                    return !symbol.IsMethod
                        && compilerLLVM->DescribeFuncPtrBindMismatch(mangled,
                            compilerLLVM->FuncPtrSigOfSymbol(symbol), destSig,
                            /*compareReturnOwnership*/ true).empty();
                });
            if (bindable)
                viable.push_back({ index, std::move(mangled), context });
        }
        if (viable.empty())
        {
            std::string candidates;
            for (size_t i = 0; i < considered.size(); ++i)
                candidates += (i == 0 ? "'" : " and '") + considered[i] + "'";
            refusal = std::format("no viable generic function value '{}' for destination '{}': candidates {}",
                funcName, compilerLLVM->FuncPtrSpellingOf(destSig), candidates);
            if (!refusals.empty()) refusal += "; " + refusals.front();
            return {};
        }
        std::vector<bool> dominated(viable.size(), false);
        for (size_t i = 0; i < viable.size(); ++i)
            for (size_t j = 0; j < viable.size(); ++j)
                if (i != j && !dominated[j]
                    && GenericFunctionTemplateMoreSpecialized(viable[i].context,
                        viable[j].context, compilerLLVM))
                    dominated[j] = true;
        std::vector<const Candidate*> best;
        for (size_t i = 0; i < viable.size(); ++i)
            if (!dominated[i]) best.push_back(&viable[i]);
        if (best.size() > 1)
        {
            std::string names;
            for (size_t i = 0; i < best.size(); ++i)
            {
                if (i != 0) names += " and ";
                names += "'" + GenericFunctionCandidateDescription(funcName,
                    best[i]->context) + "'";
            }
            refusal = std::format(
                "ambiguous generic function value '{}' for destination '{}': candidates {}",
                funcName, compilerLLVM->FuncPtrSpellingOf(destSig), names);
            return {};
        }
        return best.front()->mangled;
    }

std::vector<size_t> MainListener::DeduceGenericFunctionCallbackCandidates(
    const std::string& funcName,
    const std::vector<LLVMBackend::TypeAndValue>& callbackCandidates)
{
    std::vector<size_t> deduced;
    for (size_t i = 0; i < callbackCandidates.size(); ++i)
    {
        const auto& callbackSignature = callbackCandidates[i];
        std::string refusal;
        const std::string mangled = TryInferAndInstantiateFromFuncPtr(
            funcName, callbackSignature, refusal);
        if (mangled.empty()) continue;

        auto instantiated = compilerLLVM->functionTable.find(
            compilerLLVM->ResolveQualifiedName(mangled));
        if (instantiated == compilerLLVM->functionTable.end()) continue;
        const bool bindable = std::any_of(instantiated->second.begin(),
            instantiated->second.end(), [&](const auto& symbol) {
                return !symbol.IsMethod
                    && compilerLLVM->DescribeFuncPtrBindMismatch(mangled,
                        compilerLLVM->FuncPtrSigOfSymbol(symbol), callbackSignature).empty();
            });
        if (bindable) deduced.push_back(i);
    }
    return deduced;
}

LLVMBackend::TypeAndValue MainListener::BuildFuncPtrAliasType(CFlatParser::FunctionPointerSpecifierContext* fpSpec) {
        LLVMBackend::TypeAndValue tv;
        tv.IsFunctionPointer = true;
        // `function` = thin C ptr ("__c_fn_ptr"); `Lambda` = fat ("__closure_fat_ptr"). IsThinFnPtr() derives from this.
        tv.TypeName = (fpSpec->Function() != nullptr) ? "__c_fn_ptr" : "__closure_fat_ptr";
        if (fpSpec->typeSpecifier() != nullptr)
        {
            // Resolve generic signature types (gap b) so `using Cb = Lambda<list<string>()>` stores
            // the mangled "list$string" and queues the instantiation.
            bool retPtr = fpSpec->pointer() != nullptr;
            int retStars = PointerDepthOf(fpSpec->pointer());
            ValidateConstAfterPointerStar(fpSpec->pointer(),
                SpelledTypeNameBase(fpSpec->typeSpecifier(), fpSpec->multiWordTypeSuffix()));
            auto* returnQualifier = fpSpec->functionReturnQualifier();
            std::string returnQualifierText;
            if (returnQualifier != nullptr)
            {
                returnQualifierText = returnQualifier->getText();
                if (returnQualifierText != "move" && returnQualifierText != "alias")
                    LogErrorContext(returnQualifier, "function return qualifier must be 'move' or 'alias'");
            }
            const bool aliasReturn = returnQualifierText == "alias";
            uint32_t retConst = 0;
            std::string retAliasSpelling;
            std::string retName = ResolveSigComponentConstCodegen(
                fpSpec->typeSpecifier(), retPtr, retStars, retConst,
                fpSpec->multiWordTypeSuffix(), aliasReturn, &retAliasSpelling);
            if (!retName.empty() || tv.Rare.engaged()) tv.Rare.mut().FuncPtrReturnTypeName = std::move(retName);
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
            std::string resolvedReturnKey = SigComponentResolvedKey(tv.Rare.get().FuncPtrReturnTypeName);
            if (!resolvedReturnKey.empty() || tv.Rare.engaged())
                tv.Rare.mut().FuncPtrReturnResolvedKey = std::move(resolvedReturnKey);
            if (fpSpec->functionPointerParamList() != nullptr)
                for (auto* param : fpSpec->functionPointerParamList()->functionPointerParam())
                {
                    LLVMBackend::TypeAndValue::FuncPtrParam p;
                    if (auto suffixError = FunctionTypeArraySuffixError(param);
                        !suffixError.empty())
                        LogErrorContext(param, suffixError);
                    const bool pIsArrayView = param->arrayTypeSuffix() != nullptr;
                    bool pPtr = param->pointer() != nullptr || pIsArrayView;
                    int pStars = PointerDepthOf(param->pointer()) + (pIsArrayView ? 1 : 0);
                    ValidateConstAfterPointerStar(param->pointer(),
                        SpelledTypeNameBase(param->typeSpecifier(), param->multiWordTypeSuffix()));
                    uint32_t pConst = 0;
                    p.TypeName = ResolveSigComponentConstCodegen(
                        param->typeSpecifier(), pPtr, pStars, pConst, param->multiWordTypeSuffix(),
                            false, &p.AliasSpelling);
                    if (!pPtr)
                        if (const auto* nested = compilerLLVM->GetEncodedClosureType(p.TypeName))
                            p.FunctionTypeSignature =
                                std::make_shared<LLVMBackend::TypeAndValue>(*nested);
                    p.PointerDepth = ReconcilePointerDepth(pPtr, pStars);
                    p.ConstMask = pConst;
                    p.Pointer  = pPtr;
                    p.IsArrayView = pIsArrayView;
                    p.IsMove   = param->Move() != nullptr;
                    std::string cxxUniqueError;
                    CanonicalizeUniqueSigComponent(compilerLLVM, p.TypeName, p.Pointer,
                        p.PointerDepth, &cxxUniqueError);
                    if (!cxxUniqueError.empty()) Compiler(param)->LogError(cxxUniqueError);
                    p.ResolvedTypeKey = SigComponentResolvedKey(p.TypeName);
                    MarkSubstitutedPointeeConst(p, param->typeSpecifier(), param->multiWordTypeSuffix(), pStars);
                    tv.Rare.mut().FuncPtrParams.push_back(p);
                }
        }
        return tv;
    }

void MainListener::QueueInstantiateGenericType(CFlatParser::DeclarationSpecifiersContext* declSpec) {
        for (auto declSpecItem : declSpec->declarationSpecifier())
        {
            auto typeSpec = declSpecItem->typeSpecifier();
            if (!typeSpec) continue;

            // Tuple type sugar: (T1, T2) -> tuple<T1, T2>
            if (typeSpec->tupleTypeSpecifier() != nullptr)
            {
                auto* tts = typeSpec->tupleTypeSpecifier();
                // Pack-only form (T...) resolved during instantiation - skip queuing here
                if (tts->tupleTypePackEntry() != nullptr)
                    break;
                std::vector<std::string> typeArgs;
                auto elementContext = TupleTypeElementContext(tts);
                for (auto* entry : tts->tupleTypeEntry())
                {
                    PrimitiveTypeError argError;
                    typeArgs.push_back(ResolveTupleTypeElementArgName(
                        elementContext, entry, &argError));
                    if (HasPrimitiveTypeError(argError))
                        LogErrorContext(entry, LocalizePrimitiveTypeError(Compiler(declSpec), argError));
                }
                ResolveEnumTypeArguments(typeArgs);
                std::string mangledName = MangledGenericName("tuple", typeArgs);
                tupleTypeArgs[mangledName] = typeArgs;
                if (genericTemplateSignatureDepth_ > 0) ReportUnknownSignatureTupleElements(tts);
                if (!instantiatedGenerics.count(mangledName) && genericTemplateSignatureDepth_ == 0)
                {
                    QueuePendingInstantiation("tuple", typeArgs, mangledName);
                    instantiatedGenerics.insert(mangledName);
                }
                break;
            }

            std::string baseName;
            auto* genParams = GenericSpecOf(typeSpec, baseName);
            if (genParams == nullptr)
                continue;

            // This is a generic type instantiation
            std::vector<std::string> typeArgs;
            // Resolve via ResolveTypeArgEntry so active type-parameter substitutions are
            // applied (e.g. channel<T> -> channel__int inside an instantiated generic body).
            // Without this, the literal "T" is queued (channel__T), which later fails to
            // instantiate with "unknown type 'T'". No-op for already-concrete args.
            for (auto* entry : genParams->typeParameterList()->typeParameterEntry())
                typeArgs.push_back(ResolveTypeArgEntry(entry));
            ResolveEnumTypeArguments(typeArgs);
            // Instantiation PRE-SCAN: opportunistic, so a refused pattern is reported by the
            // declaration path instead, inside whatever scope the spelling actually sits in.
            const std::string spelledBase = baseName;
            baseName = ResolveGenericTemplateSpellingAtScope(
                Compiler(), spelledBase, typeArgs,
                structScopeStack.empty() ? std::string{} : structScopeStack.back(),
                genParams, spelledBase, false);
            if (baseName.empty()) continue;
            Compiler()->CompleteCxxTemplateTypeArgs(baseName, typeArgs);

            std::string mangledName = Compiler()->IsGenericBaseAlias(spelledBase)
                && !Compiler()->HasCxxAliasTemplate(spelledBase)
                ? MangleGenericInstance(*Compiler(), baseName, typeArgs)
                : MangledGenericName(baseName, typeArgs, genParams);

            // Queue the instantiation instead of doing it immediately
            const bool pointerOnly = IsPointerOnlyTypeUse(typeSpec);
            if (!instantiatedGenerics.count(mangledName))
            {
                QueuePendingInstantiation(baseName, typeArgs, mangledName, genParams, pointerOnly);
                instantiatedGenerics.insert(mangledName);
                if (layoutPending_) BuildPendingInterfaces();
            }
            else if (!pointerOnly)
                PromotePointerOnlyInstantiation(mangledName);
            NoteInstanceRequest(baseName, typeArgs, mangledName, genParams, pointerOnly);
            break;
        }
    }

std::string MainListener::MangledGenericName(const std::string& baseName,
    const std::vector<std::string>& typeArgs, antlr4::tree::ParseTree* useSite) {
        std::vector<std::string> resolvedArgs = typeArgs;
        ResolveEnumTypeArguments(resolvedArgs);
        auto* compiler = Compiler();
        const std::string scope = structScopeStack.empty() ? std::string{} : structScopeStack.back();
        const std::string resolvedBase = ResolveGenericTemplateBaseAtScope(
            compiler, baseName, scope, useSite, baseName);
        if (resolvedBase.empty()) return {};
        return MangleGenericInstance(*compiler, resolvedBase, resolvedArgs);
    }

void MainListener::ResolveEnumTypeArguments(std::vector<std::string>& typeArgs)
{
        for (auto& arg : typeArgs)
            ResolveEnumTypeArgumentBase(arg, [this](const std::string& base) {
                return Compiler()->ResolveEnumTypeName(base);
            });
}

const std::unordered_set<std::string>& MainListener::FunctionLocalEnumNames(
    CFlatParser::FunctionDefinitionContext* function)
{
        auto [it, inserted] = functionLocalEnumNamesCache_.try_emplace(function);
        if (inserted) it->second = CollectFunctionLocalEnumNames(function, GetTokens());
        return it->second;
}

bool MainListener::QueueAndProcessLocalEnumInstantiation(
    CFlatParser::GenericTypeParametersContext* params,
    const std::string& baseName, const std::vector<std::string>& typeArgs,
    const std::string& mangledName, antlr4::ParserRuleContext* site)
{
        bool hasLocalEnumName = false;
        for (antlr4::tree::ParseTree* parent = site; parent != nullptr; parent = parent->parent)
            if (auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(parent))
            {
                hasLocalEnumName = GenericArgumentsNameFunctionLocalEnum(
                    params, &FunctionLocalEnumNames(function));
                break;
            }
        if (!hasLocalEnumName
            && !GenericArgumentsUseRegisteredLocalEnum(params, Compiler(site), &activeTypeSubstitutions))
            return false;
        QueueGenericInstantiation(baseName, typeArgs, mangledName, site);
        NeedPendingInstance(mangledName);
        LLVMBackend::BuilderStateGuard savedState(Compiler(site));
        ProcessPendingInstantiations();
        return true;
}

bool MainListener::IsPointerOnlyTypeUse(antlr4::tree::ParseTree* typeSpecNode)
{
        auto* specItem = typeSpecNode != nullptr
            ? RuleAs<CFlatParser::DeclarationSpecifierContext>(typeSpecNode->parent) : nullptr;
        return specItem != nullptr && specItem->pointer() != nullptr
            && specItem->arrayTypeSuffix() == nullptr && specItem->Question() == nullptr;
}

bool MainListener::PendingWaitsOnStructBody(const GenericTemplateState::PendingInstantiation& pending)
{
        auto& c = *Compiler();
        if (!pending.pointerOnly) return false;
        if (!genericStructTemplates.count(pending.templateName) && !genericClassTemplates.count(pending.templateName))
            return false;
        for (const auto& arg : pending.typeArgs)
        {
            // Its body is still being parsed (a nested flush inside it): fields exist, but the
            // destructor and methods do not, so a pointer-only user of it must wait.
            if (c.gts.structsBeingDefined.count(arg) != 0) return true;
            bool cflatBodyCanComplete = c.gts.scannedTypeNames.count(arg) != 0
                && c.gts.scannedInterfaceNames.count(arg) == 0;
            if (!cflatBodyCanComplete)
            {
                TypeSpelling spelling;
                if (DemangleType(c, arg, spelling))
                    cflatBodyCanComplete = genericStructTemplates.count(spelling.base) != 0
                        || genericClassTemplates.count(spelling.base) != 0;
            }
            // C++ and interop shells have no completion hook here, so do not wait on them.
            if (!cflatBodyCanComplete) continue;
            auto it = c.dataStructures.find(arg);
            if (it != c.dataStructures.end() && it->second.StructType && it->second.StructType->isOpaque())
                return true;
        }
        return false;
}

void MainListener::PrepareDeferredCoreUniqueLayout(
    const GenericTemplateState::PendingInstantiation& pending)
{
        auto* compiler = Compiler();
        if (!compiler->IsCoreUniqueTemplate(pending.templateName) || pending.typeArgs.empty()) return;
        auto dependencyProbe = pending;
        dependencyProbe.pointerOnly = true;
        if (!PendingWaitsOnStructBody(dependencyProbe)) return;

        auto it = compiler->dataStructures.find(pending.mangledName);
        if (it == compiler->dataStructures.end() || it->second.StructType == nullptr)
        {
            compiler->CreateStructType(pending.mangledName, {});
            it = compiler->dataStructures.find(pending.mangledName);
        }
        if (it == compiler->dataStructures.end() || it->second.StructType == nullptr) return;
        if (it->second.StructType->isOpaque())
        {
            LLVMBackend::DeclTypeAndValue pointerField;
            pointerField.TypeName = pending.typeArgs[0];
            pointerField.VariableName = "_p";
            pointerField.Pointer = true;
            compiler->CreateStructType(pending.mangledName, { pointerField });
        }

        LLVMBackend::TypeAndValue returnType{ .TypeName = pending.mangledName };
        if (compiler->GetFunction(pending.mangledName) == nullptr)
            compiler->CreateFunctionDeclaration(pending.mangledName, returnType, {});

        const std::string destructorName = "~" + pending.mangledName;
        auto* destructor = compiler->GetFunction(destructorName);
        if (destructor == nullptr)
        {
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = pending.mangledName;
            thisParam.VariableName = pending.mangledName + "__";
            thisParam.Pointer = true;
            compiler->CreateFunctionDeclaration(destructorName, voidReturn, { thisParam });
            destructor = compiler->GetFunction(destructorName);
        }
        if (destructor != nullptr) compiler->RegisterDestructor(pending.mangledName, destructor);
}

void MainListener::PromotePointerOnlyInstantiation(const std::string& mangledName)
{
        for (auto& pending : pendingInstantiations)
            if (pending.mangledName == mangledName)
            {
                pending.pointerOnly = false;
                // A signature needs its layout only.
                if (signaturesOnly_) continue;
                // A body built for a pending layout names it.
                if (pending.heldLevel != 0 && !layoutPending_) pending.neededNow = anyNeededNow_ = true;
                // A field of an instance being built whole: its members follow that instance's layout.
                else if (!layoutOnly_) pending.heldLevel = 0;
            }
}

void MainListener::DrainWaitingPointerInstance(const std::string& mangledName)
{
        if (layoutPending_ || signaturesOnly_)
        {
            LayOutPendingInstance(mangledName);
            return;
        }
        bool waiting = false;
        // A member access through the record needs its layout now, even when it only waits for the outer drain.
        for (auto& pending : pendingInstantiations)
            if (pending.mangledName == mangledName && pending.pointerOnly
                && (PendingWaitsOnStructBody(pending) || (runningInstanceDrains_ > 0 && InDeepInstanceRecursion())))
            {
                pending.pointerOnly = false;
                waiting = true;
            }
        if (!waiting)
        {
            if (layoutsOnDemand_) LayOutPendingInstance(mangledName);
            return;
        }
        // Mid-expression: keep the caller's builder position (same guard as the tuple and array sites).
        LLVMBackend::BuilderStateGuard savedState(Compiler());
        ProcessPendingInstantiations();
}

void MainListener::QueuePendingInstantiation(const std::string& templateName,
    const std::vector<std::string>& typeArgs, const std::string& mangledName,
    antlr4::ParserRuleContext* site, bool pointerOnly)
{
        const bool cflatTemplate = genericStructTemplates.count(templateName) != 0
            || genericClassTemplates.count(templateName) != 0
            || genericInterfaceTemplates.count(templateName) != 0;
        if (cflatTemplate && HasLongDoubleTypeArgument(typeArgs)
            && !compilerLLVM->IsCInteropLongDoubleSupported())
        {
            const std::string message = compilerLLVM->CInteropLongDoubleRefusal();
            if (site != nullptr) LogErrorContext(site, message);
            else compilerLLVM->LogError(message);
            return;
        }
        PendingInstantiation record{ templateName, typeArgs, mangledName };
        record.pointerOnly = pointerOnly;
        // Counted against the bodies active where this instance is queued; the drain restores the chain.
        record.chain = GenericTemplateState::Extend(activeTypeChain_, templateName, typeArgs);
        const auto& active = compilerLLVM->gts.activeInstantiationOrigin;
        if (active.valid)
        {
            // Queued from inside a template body: the user never wrote this site, so keep
            // pointing at the outer argument they did write.
            record.originFile = active.file;
            record.originLine = active.line;
            record.originColumn = active.column;
        }
        else if (site != nullptr)
        {
            record.originFile = sourceFileName;
            record.originLine = site->getStart()->getLine();
            record.originColumn = site->getStart()->getCharPositionInLine();
            record.site = site;
        }
        PrepareDeferredCoreUniqueLayout(record);
        interfacesQueued_ = interfacesQueued_ || IsKindOnlyRecord(record);
        if (genericInterfaceTemplates.count(templateName) != 0) compilerLLVM->interfaceKinds_.insert(mangledName);
        pendingInstantiations.push_back(std::move(record));
    }

std::unordered_map<std::string, size_t> MainListener::MarkPendingInstantiations() const
{
        std::unordered_map<std::string, size_t> counts;
        for (const auto& pending : pendingInstantiations)
            ++counts[pending.mangledName];
        return counts;
}

void MainListener::DropPendingInstantiationsSince(const std::unordered_map<std::string, size_t>& mark)
{
        // A swallowed diagnostic already answered what the scope queued; a record left queued
        // drains later and reports that same error again.
        std::unordered_map<std::string, size_t> keptCount;
        std::vector<PendingInstantiation> kept;
        std::vector<std::string> dropped;
        for (auto& pending : pendingInstantiations)
        {
            auto counted = mark.find(pending.mangledName);
            if (counted != mark.end() && keptCount[pending.mangledName] < counted->second)
            {
                ++keptCount[pending.mangledName];
                kept.push_back(std::move(pending));
            }
            else
                dropped.push_back(pending.mangledName);
        }
        pendingInstantiations = std::move(kept);
        // Clear the mark only when no record of that name stays queued.
        for (const auto& name : dropped)
            if (keptCount.count(name) == 0)
            {
                instantiatedGenerics.erase(name);
                compilerLLVM->interfaceKinds_.erase(name);
            }
}

// An interface instance (native or WinRT): it has no layout of its own, but a field that names it is
// stored by its kind.
bool MainListener::IsKindOnlyRecord(const PendingInstantiation& record)
{
        return genericStructTemplates.count(record.templateName) == 0
            && genericClassTemplates.count(record.templateName) == 0;
}

void MainListener::BuildPendingInterfaces()
{
        // Their kinds are known; the interface being built comes first.
        while (interfacesQueued_ && !signaturesOnly_)
        {
            auto record = std::find_if(pendingInstantiations.begin(), pendingInstantiations.end(),
                [&](const auto& pending) { return !pending.staticsOnly && IsKindOnlyRecord(pending); });
            if (record == pendingInstantiations.end())
            {
                interfacesQueued_ = false;
                return;
            }
            auto pending = std::move(*record);
            pendingInstantiations.erase(record);
            auto savedSubstitutions = activeTypeSubstitutions;
            LLVMBackend::BuilderStateGuard savedState(Compiler());
            InstantiatePendingRecord(std::move(pending), false);
            activeTypeSubstitutions = savedSubstitutions;
        }
}

void MainListener::NeedPendingInstance(const std::string& mangledName)
{
        if (signaturesOnly_)
        {
            LayOutPendingInstance(mangledName);
            return;
        }
        if (!layoutPending_) return;
        for (auto& pending : pendingInstantiations)
            if (pending.mangledName == mangledName && !pending.staticsOnly)
            {
                pending.neededNow = anyNeededNow_ = true;
                pending.pointerOnly = false;
            }
}

void MainListener::BuildOwnerForPendingLayout(const std::string& mangledName)
{
        if (!layoutPending_ || pendingInstantiations.empty()) return;
        NeedPendingInstance(mangledName);
        LLVMBackend::BuilderStateGuard savedState(Compiler());
        ProcessPendingInstantiations();
}

bool MainListener::LayOutPendingInstance(const std::string& mangledName)
{
        auto* compiler = Compiler();
        if (auto data = compiler->dataStructures.find(mangledName); data != compiler->dataStructures.end()
            && data->second.StructType != nullptr && !data->second.StructType->isOpaque()) return true;
        auto found = std::find_if(pendingInstantiations.begin(), pendingInstantiations.end(),
            [&](const auto& pending) { return pending.mangledName == mangledName && !pending.staticsOnly; });
        if (found == pendingInstantiations.end()) return false;
        const PendingInstantiation record = *found;
        // An interface has no layout of its own; its parent may be the one being built.
        if (genericInterfaceTemplates.count(record.templateName) != 0)
        {
            BuildPendingInterfaces();
            return true;
        }
        // Being laid out already: a by-value cycle.
        if (compiler->gts.structsBeingDefined.count(mangledName) != 0) return false;
        const bool isStruct = genericStructTemplates.count(record.templateName) != 0;
        auto savedSubstitutions = activeTypeSubstitutions;
        LLVMBackend::BuilderStateGuard savedState(compiler);
        auto* structCtx = isStruct ? compiler->MaterializeGenericStruct(record.templateName) : nullptr;
        // A [cpp] struct is built whole: its layout comes from the C++ class generated for it.
        const bool generated = structCtx != nullptr && IsGeneratedCppStruct(structCtx);
        if (generated || compiler->IsGenericInterfaceTemplateName(record.templateName))
        {
            llvm::SaveAndRestore onlyThis(layoutPending_, true);
            llvm::SaveAndRestore whole(signaturesOnly_, false);
            NeedPendingInstance(mangledName);
            ProcessPendingInstantiations();
        }
        else
        {
            llvm::SaveAndRestore noOwner(aheadRequestOwner_, {});
            InstantiatePendingRecord(record, true);
        }
        activeTypeSubstitutions = savedSubstitutions;
        return true;
}

// False when an instance laid out alone holds a member whose own definition is still open: it stays opaque,
// since its padding would be computed without that member's size.
bool MainListener::LayOutByValueMembers(const std::vector<LLVMBackend::DeclTypeAndValue>& fields)
{
        if (pendingInstantiations.empty()) return true;
        const auto& beingDefined = compilerLLVM->gts.structsBeingDefined;
        for (const auto& field : fields)
        {
            const std::string& name = field.TypeName;
            if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsFunctionPointer) continue;
            LayOutPendingInstance(name);
            if (!layoutOnly_ || compilerLLVM->HasInterface(name)) continue;
            auto data = compilerLLVM->dataStructures.find(name);
            if (data != compilerLLVM->dataStructures.end() && data->second.StructType != nullptr
                && !data->second.StructType->isOpaque()) continue;
            const size_t dot = name.rfind('.');
            if (beingDefined.count(name) != 0
                || (dot != std::string::npos && beingDefined.count(name.substr(0, dot)) != 0)
                || std::any_of(pendingInstantiations.begin(), pendingInstantiations.end(),
                    [&](const auto& pending) { return pending.mangledName == name; })) return false;
        }
        return true;
}

// Marks the queued instances a static's initializer uses, other than for their size; true if any.
bool MainListener::StaticsNeedPendingInstances(const SharedStaticMembers& statics)
{
        if (statics.Members.empty() || pendingInstantiations.empty()) return false;
        std::vector<std::string> requested;
        llvm::SaveAndRestore record(requestedInstances_, &requested);
        std::function<void(antlr4::tree::ParseTree*)> aliases = [&](antlr4::tree::ParseTree* node)
        {
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
            {
                if (terminal->getSymbol()->getType() != CFlatParser::Identifier) return;
                const std::string name = terminal->getText();
                if (std::string target = Compiler()->ResolveTypeAlias(name); target != name && !IsSizeOperand(node))
                    requested.push_back(std::move(target));
                return;
            }
            for (auto* child : node->children) aliases(child);
        };
        for (auto* decl : statics.Declarations)
            if (auto* list = decl->initDeclaratorList())
                for (auto* init : list->initDeclarator())
                    if (init->initializer() != nullptr)
                    {
                        ScanAndQueueGenericTypeUses(init->initializer(), true, nullptr, false, false, true);
                        aliases(init->initializer());
                    }
        bool any = false;
        for (auto& pending : pendingInstantiations)
            if (!pending.staticsOnly
                && std::find(requested.begin(), requested.end(), pending.mangledName) != requested.end())
            {
                pending.neededNow = anyNeededNow_ = any = true;
                pending.pointerOnly = false;
            }
        return any;
}

void MainListener::ProcessPendingInstantiations() {
        // Signatures need names and layouts only: NeedPendingInstance made them.
        if (signaturesOnly_) return;
        // An instance whose layout is pending: only what that layout needs is built.
        if (layoutPending_)
        {
            anyNeededNow_ = anyNeededNow_ && std::any_of(pendingInstantiations.begin(),
                pendingInstantiations.end(), [](const auto& pending) { return pending.neededNow; });
            if (!anyNeededNow_) return;
        }
        NoteAheadDrain();
        // Inside an instance body a pointer needs no layout: its record waits for the outer drain loop,
        // so a chain of pointer fields (R<K-1>* inside R<K>) does not nest one drain per level.
        const bool inInstanceBody = runningInstanceDrains_ > 0 && InDeepInstanceRecursion();
        while (!pendingInstantiations.empty())
        {
            // Interface instantiations drain FIRST: a struct layout naming Container<int> in a
            // field (list<Container<int>>._data) needs interfaceTable to already hold it.
            // A pointer-only record over a struct still being defined stays queued: it drains from
            // that struct's own flush once the body exists (ParseStructDefinition, after the body).
            auto waits = [&](size_t i) {
                const auto& record = pendingInstantiations[i];
                return (!record.neededNow && (layoutPending_ || record.heldLevel != 0))
                    || (inInstanceBody && record.pointerOnly)
                    || PendingWaitsOnStructBody(record);
            };
            size_t pick = pendingInstantiations.size();
            for (size_t i = pendingInstantiations.size(); i-- > 0; )
                if (!waits(i))
                {
                    pick = i;
                    break;
                }
            if (pick == pendingInstantiations.size())
                break;
            for (size_t i = pendingInstantiations.size(); i-- > 0; )
                if (Compiler()->IsGenericInterfaceTemplateName(pendingInstantiations[i].templateName) && !waits(i))
                {
                    pick = i;
                    break;
                }
            auto pending = std::move(pendingInstantiations[pick]);
            pendingInstantiations.erase(pendingInstantiations.begin() + pick);
            if (pending.staticsOnly)
            {
                CreateAheadStatics(pending.mangledName);
                continue;
            }
            InstantiatePendingRecord(std::move(pending), false);
        }
        CompileDepthDeferredBodies();
    }

MainListener::HeldInstances::HeldInstances(MainListener& owner, bool holds)
    : listener(owner), holds(holds)
{
        if (!holds) return;
        ++listener.heldLevel_;
        for (auto& queued : listener.pendingInstantiations)
            if (queued.heldLevel == 0) queued.heldLevel = listener.heldLevel_;
}

MainListener::HeldInstances::~HeldInstances()
{
        if (!holds) return;
        for (auto& queued : listener.pendingInstantiations)
            if (queued.heldLevel == listener.heldLevel_) queued.heldLevel = 0;
        --listener.heldLevel_;
}

// Builds one record. `layoutOnly` stops after its layout: the record stays queued for its members.
void MainListener::InstantiatePendingRecord(PendingInstantiation pending, bool layoutOnly)
{
        if (!IsKindOnlyRecord(pending)) BuildPendingInterfaces();
        // Built whole for a pending layout: what waits for that layout keeps waiting.
        HeldInstances held(*this, layoutPending_ && !layoutOnly);
        llvm::SaveAndRestore pendingLayout(layoutPending_, false);
        llvm::SaveAndRestore onDemand(layoutsOnDemand_, false);
        llvm::SaveAndRestore stopAtLayout(layoutOnly_, layoutOnly);
        llvm::SaveAndRestore emitsNothing(compilerLLVM->layoutStepActive, layoutOnly);
        // Nested drains run under the enclosing body's alias frames; this record gets none of them.
        LLVMBackend::AliasStackParkGuard parkedAliases(compilerLLVM);
        struct LexicalAliasScopePopGuard
        {
            LLVMBackend* compiler;
            size_t count;
            ~LexicalAliasScopePopGuard()
            {
                while (count > 0)
                {
                    compiler->PopAliasScope();
                    --count;
                }
            }
        } lexicalAliasPop{ compilerLLVM, 0 };
        if (auto aliases = genericLexicalAliasScopes_.find(pending.templateName);
            aliases != genericLexicalAliasScopes_.end())
            for (const auto& frame : aliases->second)
            {
                compilerLLVM->PushAliasScope();
                compilerLLVM->aliasScopeStack_.back() = frame;
                ++lexicalAliasPop.count;
            }

        // Publish this record's origin for the duration of its instantiation: a body type
        // lookup that fails on a substituted array view is reported at the user's argument.
        GenericTemplateState::ActiveInstantiationOrigin origin;
        origin.valid = !pending.originFile.empty();
        origin.templateName = pending.templateName;
        origin.file = pending.originFile;
        origin.line = pending.originLine;
        origin.column = pending.originColumn;
        for (const auto& arg : pending.typeArgs)
            if (arg.size() > 2 && arg.ends_with("[]")) origin.viewArgs.push_back(arg);
        {
            const antlr4::ParserRuleContext* tmplCtx = nullptr;
            if (auto s = genericStructTemplates.find(pending.templateName); s != genericStructTemplates.end())
                tmplCtx = s->second;
            else if (auto c = genericClassTemplates.find(pending.templateName); c != genericClassTemplates.end())
                tmplCtx = c->second;
            SetTemplateBodyOrigin(compilerLLVM, tmplCtx, pending.templateName, pending.typeArgs, origin);
        }
        const std::string bodyFile = origin.bodyFile;
        ActiveOriginScope originScope(&compilerLLVM->gts.activeInstantiationOrigin, std::move(origin));
        LLVMBackend::TemplateBodyFileScope bodyFileScope(compilerLLVM, bodyFile);
        ActiveEnumSpecializationScope enumSpecializationScope(
            &compilerLLVM->activeGenericEnumSpecialization_,
            compilerLLVM->gts.instantiatedGenerics.count(pending.mangledName) != 0
                ? pending.mangledName : std::string{});
        LocalEnumScopeParkGuard localEnumScopeGuard(&compilerLLVM->activeLocalEnumScopes_);

        // Now safe to instantiate
        auto structIt = genericStructTemplates.find(pending.templateName);
        auto classIt = genericClassTemplates.find(pending.templateName);
        auto ifaceIt = genericInterfaceTemplates.find(pending.templateName);
        if (structIt == genericStructTemplates.end() && classIt == genericClassTemplates.end())
        {
            if (ifaceIt != genericInterfaceTemplates.end())
            {
                // It's a generic interface - instantiate it (pack-aware)
                std::unordered_map<std::string, std::string> ifaceSubst;
                std::unordered_map<std::string, std::vector<std::string>> ifacePackSubst;
                const auto& ifaceTypeParams = genericInterfaceTypeParams[pending.templateName];
                const auto& ifaceValueParams = genericInterfaceValueParams[pending.templateName];
                auto packIdxIt = genericInterfacePackIndex.find(pending.templateName);
                size_t packIdx = (packIdxIt != genericInterfacePackIndex.end()) ? packIdxIt->second : std::string::npos;
                std::unordered_map<std::string, std::string> ifaceValueSubst;
                if (packIdx == std::string::npos)
                {
                    for (size_t i = 0; i < ifaceTypeParams.size() && i < pending.typeArgs.size(); i++)
                    {
                        if (i < ifaceValueParams.size() && !ifaceValueParams[i].empty())
                            ifaceValueSubst[ifaceTypeParams[i]] = pending.typeArgs[i];
                        else ifaceSubst[ifaceTypeParams[i]] = pending.typeArgs[i];
                    }
                    if (!ValidateGenericArgumentKinds(pending.templateName,
                                                       ifaceTypeParams, ifaceValueParams, pending.typeArgs))
                        return;
                }
                else
                {
                    for (size_t i = 0; i < packIdx && i < pending.typeArgs.size(); i++)
                        ifaceSubst[ifaceTypeParams[i]] = pending.typeArgs[i];
                    ifacePackSubst[ifaceTypeParams[packIdx]] =
                        std::vector<std::string>(pending.typeArgs.begin() + packIdx, pending.typeArgs.end());
                }
                InstantiateGenericInterface(pending.templateName, pending.mangledName,
                    ifaceSubst, ifacePackSubst, ifaceValueSubst);
            }
            else if (compilerLLVM->InstantiateWinrtGenericInterface(
                         pending.templateName, pending.typeArgs, pending.mangledName))
            {
                // Resolved as an imported parameterized WinRT interface (IVector<int>, ...):
                // a concrete COM vtable + thin pointer + derived PIID were synthesized.
            }
            else if (Compiler()->IsVerbose())
            {
                std::cout << "[verbose]   skip instantiation '" << pending.mangledName
                          << "': template '" << pending.templateName << "' not found\n";
            }
            return;
        }

        if (Compiler()->IsVerbose())
            std::cout << "[verbose]   instantiate generic: " << pending.mangledName << "\n";

        const auto& typeParams = genericStructTypeParams[pending.templateName];
        const auto& valueParams = genericStructValueParams[pending.templateName];
        const size_t providedTypeArgCount = pending.typeArgs.size();
        // Omitted TRAILING value arguments come from the declared defaults. The mangled name
        // was canonicalized the same way (a spelled default is stripped), so the filled list
        // and the name always describe the same instantiation.
        if (!FillGenericValueDefaults(*Compiler(), pending.templateName,
                                      typeParams.size(), pending.typeArgs)
            && (TemplateHasGenericDefaults(*Compiler(), pending.templateName)
                || pending.typeArgs.size() < typeParams.size()))
        {
            std::vector<std::string> parameterNames;
            if (providedTypeArgCount == 0 && pending.site != nullptr
                && NativeTemplateNeedsTypeArgs(pending.templateName, parameterNames))
                RejectMissingNativeTemplateTypeArgs(pending.site, pending.templateName, parameterNames);
            const std::string message = std::format(
                "generic '{}' expects {} type argument(s), but {} were provided and the "
                "remaining parameter(s) have no default",
                pending.templateName, typeParams.size(), pending.typeArgs.size());
            if (pending.site != nullptr) LogErrorContext(pending.site, message);
            else Compiler()->LogError(message);
            return;
        }

        // Materialize the template context (lazy-parses cached source on first use),
        // then verify where-clause constraints before instantiating.
        bool isStruct = structIt != genericStructTemplates.end();
        auto* structCtx = isStruct ? compilerLLVM->MaterializeGenericStruct(pending.templateName) : nullptr;
        auto* classCtx  = isStruct ? nullptr : compilerLLVM->MaterializeGenericClass(pending.templateName);
        auto* ctxForError = isStruct
            ? (antlr4::ParserRuleContext*)structCtx
            : (antlr4::ParserRuleContext*)classCtx;
        if (!ctxForError) return;
        // A `where` clause asks the size and interfaces of its arguments: lay the queued ones out.
        auto* whereClause = isStruct ? structCtx->whereClause() : classCtx->whereClause();
        if (whereClause != nullptr)
            for (const auto& arg : pending.typeArgs) LayOutPendingInstance(arg);
        const auto& constraintMap = isStruct
            ? genericStructConstraints : genericClassConstraints;
        if (!CheckConstraints(pending.templateName, typeParams, pending.typeArgs, constraintMap, ctxForError))
            return;
        if (!ValidateGenericArgumentKinds(pending.templateName, typeParams,
                                           valueParams, pending.typeArgs))
            return;

        // A chain that names itself through pointers or value arguments (R<R<T>>* inside R<T>)
        // never ends: refuse it at the limit, naming the generic, instead of expanding forever.
        // Localized diagnostics take no source context; the deferred site is the generic's own.
        if (!Compiler()->CheckGenericNestingLimit(pending.chain, GenericTemplateState::kMaxGrownTypes))
            return;
        // The body's own queues (nested in ParseStructDefinition below) extend this chain.
        llvm::SaveAndRestore typeChainScope(activeTypeChain_, pending.chain);
        llvm::SaveAndRestore deadArmDrain(inUntakenArm_, false);  // a body drained here is not an untaken arm

        // Set up type substitutions for this instantiation
        auto savedSubst = activeTypeSubstitutions;
        auto savedValueSubst = activeValueSubstitutions;
        auto savedPackSubst = activePackSubstitutions;
        GenericValueMacroScope valueMacros(compilerLLVM);
        valueMacros.Park(savedValueSubst);
        activeTypeSubstitutions = TypeSubstitutionMap{};
        activeValueSubstitutions.clear();
        activePackSubstitutions.clear();
        const size_t ownerDot = pending.mangledName.rfind('.');
        if (ownerDot != std::string::npos)
            BindGenericOwnerSubstitutions(pending.mangledName.substr(0, ownerDot), valueMacros);

        auto packMapIt = genericStructPackIndex.find(pending.templateName);
        size_t packIdx = (packMapIt != genericStructPackIndex.end()) ? packMapIt->second : std::string::npos;

        // Keep the owner chain, then install this record's parameters over it.
        for (const auto& tp : typeParams) valueMacros.Park(tp);
        for (const auto& tp : typeParams)
        {
            activeTypeSubstitutions.erase(tp);
            activeValueSubstitutions.erase(tp);
            activePackSubstitutions.erase(tp);
        }
        if (packIdx == std::string::npos)
        {
            // Non-variadic: 1:1 mapping
            for (size_t i = 0; i < typeParams.size() && i < pending.typeArgs.size(); i++)
            {
                if (i < valueParams.size() && !valueParams[i].empty())
                {
                    activeValueSubstitutions[typeParams[i]] = pending.typeArgs[i];
                    valueMacros.Bind(typeParams[i], pending.typeArgs[i], valueParams[i]);
                }
                else activeTypeSubstitutions.Bind(typeParams[i], pending.typeArgs[i]);
            }
        }
        else
        {
            // Fixed params before the pack
            for (size_t i = 0; i < packIdx && i < pending.typeArgs.size(); i++)
                activeTypeSubstitutions.Bind(typeParams[i], pending.typeArgs[i]);
            // Pack param absorbs remaining type args
            activePackSubstitutions[typeParams[packIdx]] =
                std::vector<std::string>(pending.typeArgs.begin() + packIdx, pending.typeArgs.end());
        }

        {
            // A failed clause logs an error, which throws: the outer substitutions come back either way.
            auto unwind = llvm::make_scope_exit([&] {
                activeTypeSubstitutions = savedSubst;
                activeValueSubstitutions = savedValueSubst;
                activePackSubstitutions = savedPackSubst;
                valueMacros.Restore();
            });
            if (!CheckValueConstraints(pending.templateName, whereClause, typeParams, valueParams,
                                       pending.typeArgs))
                return;
            unwind.release();
        }

        compilerLLVM->gts.genericAggregateInstances[pending.mangledName] = {
            pending.templateName, pending.typeArgs };

        try
        {
            TemplateNamespaceScope nsScope(compilerLLVM, pending.templateName);
            if (auto parent = aggregateParentScopes_.find(pending.templateName);
                parent != aggregateParentScopes_.end())
                aggregateParentScopes_[pending.mangledName] = parent->second;
            const antlr4::ParserRuleContext* templateDefinition = isStruct
                ? static_cast<const antlr4::ParserRuleContext*>(structCtx)
                : static_cast<const antlr4::ParserRuleContext*>(classCtx);
            llvm::SaveAndRestore runningDrain(runningInstanceDrains_, runningInstanceDrains_ + 1);
            LLVMBackend::ActiveAggregateInstanceScope instanceScope(*compilerLLVM, templateDefinition,
                pending.mangledName);
            auto failedBodies = failedAggregateMethodBodies_.find(pending.mangledName);
            if (failedBodies != failedAggregateMethodBodies_.end())
            {
                while (!failedBodies->second.empty())
                {
                    auto* method = failedBodies->second.front();
                    ParseFunctionDefinition(method, pending.mangledName);
                    failedBodies->second.erase(failedBodies->second.begin());
                }
                failedAggregateMethodBodies_.erase(failedBodies);
            }
            else if (isStruct)
                ParseStructDefinition(structCtx, pending.mangledName);
            else
                ParseClassDefinition(classCtx, pending.mangledName);
        }
        catch (const ExpectedErrorReceived&)
        {
            if (!layoutOnly) instantiatedGenerics.erase(pending.mangledName);
            auto partial = compilerLLVM->dataStructures.find(pending.mangledName);
            if (partial == compilerLLVM->dataStructures.end()
                || partial->second.StructType == nullptr || partial->second.StructType->isOpaque())
            {
                compilerLLVM->gts.genericAggregateInstances.erase(pending.mangledName);
                failedAggregateMethodBodies_.erase(pending.mangledName);
            }
            activeTypeSubstitutions = savedSubst;
            activeValueSubstitutions = savedValueSubst;
            activePackSubstitutions = savedPackSubst;
            valueMacros.Restore();
            throw;
        }

        activeTypeSubstitutions = savedSubst;
        activeValueSubstitutions = savedValueSubst;
        activePackSubstitutions = savedPackSubst;
        valueMacros.Restore();
}

// Runs as soon as the layout is set: a member's full-destructor wrapper reads the user destructor when
// first built, and is cached with whatever it finds. So 'delete' inside a static method can call it, and
// a member that constructs an instance of its own type (e.g. dictionary.copy() building a local
// dictionary) forces .dtorfull with the user destructor already resolved. The scanner only
// forward-declares the TEMPLATE's `~name`; a concrete instantiation's `~name__T` is declared here -
// otherwise .dtorfull bakes a null user-dtor and leaks everything the destructor would have freed.
void MainListener::PreRegisterDestructor(const std::string& structName)
{
        auto* compiler = Compiler();
        llvm::Function* dtorFn = compiler->GetFunction("~" + structName);
        if (dtorFn == nullptr)
        {
            LLVMBackend::DeclTypeAndValue thisParam;
            thisParam.TypeName = structName;
            thisParam.VariableName = structName + "__";
            thisParam.Pointer = true;
            LLVMBackend::TypeAndValue voidReturn{ .TypeName = "void" };
            compiler->CreateFunctionDeclaration("~" + structName, voidReturn, { thisParam });
            dtorFn = compiler->GetFunction("~" + structName);
        }
        if (dtorFn != nullptr) compiler->RegisterDestructor(structName, dtorFn);
}

// A defaulted comparison has no body: each use is synthesized from these flags. Known with the
// layout; ParseFunctionDefinition validates the declaration.
void MainListener::NoteDefaultedComparisons(
        const std::vector<CFlatParser::FunctionDefinitionContext*>& functions, const std::string& structName) {
        auto* compiler = Compiler();
        for (auto* func : functions)
        {
            if (func->Default() == nullptr) continue;
            const std::string name = getFunctionName(func, compiler);
            auto& structure = compiler->dataStructures[structName];
            if (name == "operator==") structure.HasDefaultedEquality = true;
            if (name != "operator<=>") continue;
            structure.HasDefaultedSpaceship = true;
            structure.DefaultedSpaceshipCategory = StdOrderingCategoryOf(
                compiler->ResolveTypeAlias(getFunctionReturnType(func).TypeName));
        }
    }

void MainListener::PreDeclareInstantiationMembers(
        LLVMBackend* compiler,
        const std::vector<CFlatParser::FunctionDefinitionContext*>& functionList,
        const std::string& baseName,
        const std::string& structName,
        const LLVMBackend::TypeAndValue& returnType,
        bool staticOnly,
        bool skipStatic) {
        // Default-argument wrappers are declared when other code may come before the constructor's own
        // body: what the next drain builds, or a definition that completes a type argument.
        const bool mayBeCalledFirst = !pendingInstantiations.empty()
            || std::any_of(activeTypeSubstitutions.begin(), activeTypeSubstitutions.end(),
                [&](const auto& substitution)
                {
                    auto data = compiler->dataStructures.find(substitution.second);
                    return compiler->gts.structsBeingDefined.count(substitution.second) != 0
                        || (data != compiler->dataStructures.end() && data->second.StructType != nullptr
                            && data->second.StructType->isOpaque());
                });
        // Half the members are declared: an instance a signature names is only laid out.
        llvm::SaveAndRestore resolving(signaturesOnly_, true);
        for (auto func : NonConstMembersFirst(functionList))
        {
            if (func->genericTypeParameters() != nullptr) continue;
            if (IsReturnBlockFunction(func))
            {
                // Inlined by name at each call: known with the layout, as a static method is.
                if (staticOnly && isFunctionStatic(func))
                    compiler->RegisterReturnBlock(structName + "." + getFunctionName(func, compiler),
                        ReturnBlockBody(func), ParseParameterTypeList(func->parameterTypeList()),
                        getFunctionReturnType(func));
                continue;
            }
            if (func->Default() != nullptr) continue;  // no body: NoteDefaultedComparisons

            std::string funcName = getFunctionName(func, compiler);
            const bool isStaticFunc = isFunctionStatic(func);
            if ((staticOnly && (!FunctionDeclaresReturnType(func) || !isStaticFunc))
                || (skipStatic && isStaticFunc))
                continue;

            // Constructor overload - pre-declare without this* parameter.
            // A zero-arg ctor has a null parameterTypeList; ParseParameterTypeList
            // returns empty for null, so do not gate the ctor branch on it.
            if (!FunctionDeclaresReturnType(func) && funcName == baseName)
            {
                auto* declParamList = func->parameterTypeList();
                auto declParams = this->ParseParameterTypeList(declParamList);
                bool declVarargs = declParamList && declParamList->Ellipsis() != nullptr;
                std::vector<LLVMBackend::TypeAndValue> ctorAllParams(declParams.begin(), declParams.end());
                // Sink inference on the monomorphized ctor params - this is where a generic-class
                // instantiation registers its FunctionSymbol, so ParseFunctionDefinition (which
                // sees alreadyDeclared) cannot set the flag later. The if-const evaluator lets a
                // move inside a live if-const branch mark the param a sink for this instantiation.
                ApplyOwningSinkInference(compiler, func, ctorAllParams, SinkIfConstEvaluator());
                compiler->CreateFunctionDeclaration(structName, returnType, ctorAllParams, false, declVarargs);
                size_t cutoff = 0;
                while (cutoff < declParams.size() && declParams[cutoff].DefaultValue == nullptr) ++cutoff;
                for (; mayBeCalledFirst && cutoff < declParams.size(); ++cutoff)
                    compiler->CreateFunctionDeclaration(structName, returnType,
                        { ctorAllParams.begin(), ctorAllParams.begin() + cutoff });
                continue;
            }

            // `operator string` takes `this`, as its definition does.
            bool isOperatorFunc = (funcName == "operator new"
                                || funcName == "operator delete"
                                || funcName == "operator bool");
            bool isStaticLike = isOperatorFunc || isStaticFunc;
            std::string declName = isStaticLike ? (structName + "." + funcName) : funcName;

            auto declReturnType = this->getFunctionReturnType(func);
            auto* declParamList = func->parameterTypeList();
            auto declParams = this->ParseParameterTypeList(declParamList);
            bool declVarargs = declParamList && declParamList->Ellipsis() != nullptr;

            if (!isStaticLike)
            {
                LLVMBackend::DeclTypeAndValue thisParam;
                thisParam.TypeName = structName;
                thisParam.VariableName = structName + "__";
                thisParam.Pointer = true;
                if (func->trailingConst() != nullptr) thisParam.ConstMask = 1;  // `this` is (const S)*
                declParams.insert(declParams.begin(), thisParam);
            }

            std::vector<LLVMBackend::TypeAndValue> declAllParams(declParams.begin(), declParams.end());
            // Owning-value move-sink inference on the monomorphized method params: a
            // generic-class instantiation registers its FunctionSymbol HERE, so the flag must be
            // set now (ParseFunctionDefinition sees alreadyDeclared and does not re-register). The
            // if-const evaluator lets a move inside a live if-const branch mark the param a sink.
            // One evaluator for both scans: nothing between them can change a decided condition.
            const auto ifConst = SinkIfConstEvaluator();
            ApplyOwningSinkInference(compiler, func, declAllParams, ifConst, declReturnType.IsAlias);
            if (!isStaticLike)
                RecordReceiverScan(compiler, func, declName, declReturnType, declAllParams, declVarargs, ifConst);
            bool declReturnsOwned = ComputeReturnsOwned(declReturnType, func, declAllParams);
            compiler->CreateFunctionDeclaration(declName, declReturnType, declAllParams, declReturnType.external, declVarargs, declReturnsOwned, !isStaticLike);
            if (!declReturnType.external && declReturnType.Pointer)
                if (auto it = compiler->functionTable.find(declName); it != compiler->functionTable.end())
                {
                    const auto returnIfConst = SinkIfConstEvaluator();
                    SetPointerBorrowReturnSummaries(it->second, declAllParams,
                        ReturnsOnlyModuleGlobals(func, declAllParams, returnIfConst),
                        ReturnsParameterBorrow(func, declAllParams, returnIfConst),
                        ReturnsSingleParameterIndex(func, declAllParams, returnIfConst),
                        ReturnsInferredOwned(func, declAllParams, returnIfConst,
                            [&](const std::string& callee) { return FunctionNameIsExternC(compiler->functionTable, callee); }),
                        ReturnsInferredOwned(func, declAllParams, returnIfConst));
                }

            // Generic instantiations bypass ForwardRefScanner, so declare default wrappers now.
            int firstDefault = -1;
            for (int i = 0; i < static_cast<int>(declParams.size()); ++i)
                if (declParams[i].DefaultValue != nullptr)
                {
                    firstDefault = i;
                    break;
                }
            for (int cutoff = firstDefault; firstDefault >= 0
                && cutoff < static_cast<int>(declAllParams.size()); ++cutoff)
            {
                std::vector<LLVMBackend::TypeAndValue> wrapperParams(
                    declAllParams.begin(), declAllParams.begin() + cutoff);
                compiler->CreateFunctionDeclaration(declName, declReturnType,
                    wrapperParams, false, false, false, !isStaticLike);
            }
        }
    }

bool MainListener::EnsureArenaChannelInstantiated(LLVMBackend* compiler) {
        // ForwardRefScanner may have registered an opaque shell (flagged in instantiatedGenerics) before
        // the full body is available; force re-queuing here so sizeof() is valid when the ctor needs it.
        auto isSized = [&]() {
            const std::string channelType = ArenaChannelTypeName(*compiler);
            auto it = compiler->dataStructures.find(channelType);
            return it != compiler->dataStructures.end() && it->second.StructType
                && it->second.StructType->isSized();
        };
        if (isSized()) return true;
        if (!genericClassTemplates.count("arena_channel")) return false;
        const std::string channelType = ArenaChannelTypeName(*compiler);
        QueuePendingInstantiation("arena_channel", {"IMessage"}, channelType);
        instantiatedGenerics.insert(channelType);
        ProcessPendingInstantiations();
        return isSized();
    }
