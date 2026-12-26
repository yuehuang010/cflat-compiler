#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/Instrumentation/AddressSanitizer.h>
#include <llvm/Object/COFF.h>
#include <llvm/Object/Binary.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/COFFImportFile.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/TimeProfiler.h>
#include <llvm/Support/JSON.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticHandler.h>
#pragma warning(pop)
#include <antlr4-runtime.h>

#include "platform/GeneratedParser.h"
#include "LLVMBackend.h"
#include "TypeMangling.h"
#include "MainListener.h"
#include "GrammarTreeListener.h"
#include <filesystem>
#include <optional>
#include <algorithm>
#include <cctype>
#include <map>
#include <set>

#if defined(__APPLE__)
// Step 3 (macOS self-contained link): harvest libSystem's exported symbols from
// the live dyld shared cache to synthesize a linker stub, so -o needs no SDK.
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <cstring>
#include <sys/sysctl.h>
#endif

// ---- Definitions moved out of LLVMBackend.h (ControlFlowAndFunctions) ----

bool LLVMBackend::IsNativeValueConstructor(
    const std::string& functionName, const TypeAndValue& returnType,
    const std::vector<TypeAndValue>& arguments)
{
    if (functionName != returnType.TypeName || returnType.Pointer || returnType.IsAlias
        || !IsDataStructure(functionName) || programTable.contains(functionName)
        || IsCppStructName(functionName))
        return false;
    // A nested type only propagates this ABI when its ctor actually stores a this-closure.
    if (!StructStoresClosureField(functionName) && !IsInPlaceConstructedStruct(functionName))
        return false;
    return arguments.empty() || arguments.front().VariableName != functionName + "__"
        || !arguments.front().Pointer;
}

bool LLVMBackend::StructStoresClosureField(const std::string& typeName) const
{
    auto found = dataStructures.find(typeName);
    if (found == dataStructures.end()) return false;
    const auto& fields = found->second.StructFields;
    return std::any_of(fields.begin(), fields.end(), [this](const TypeAndValue& field) {
        if (field.TypeName == "__closure_fat_ptr" || IsFatEncodedClosureType(field.TypeName))
            return true;
        if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsAlias)
            return false;
        return !ThisClosureStoringType(field.TypeName).empty();
    });
}

bool LLVMBackend::IsInPlaceConstructedStruct(const std::string& typeName, bool* pending) const
{
    if (ReturnsViaInPlaceSret(typeName)) return false;
    auto found = dataStructures.find(typeName);
    if (found == dataStructures.end()) return false;
    if (found->second.InPlaceConstruct) return true;
    if (found->second.InPlaceDecided) return false;
    // A generic instance takes its answer from the template, so the first declaration of the
    // instance (scanner, queue, deferred unique shell) already has the in-place ABI.
    auto templateNeedsInPlace = [&](const std::string& name) {
        const std::string base(MangledBase(name));
        // core unique<T> stays by-value: in-place would zero-store an uninitialized local and change
        // the 'never assigned' diagnostic (err_iface_field_missing.cb).
        if (base == name || IsCoreUniqueTemplate(base)) return false;
        auto* templateCtx = const_cast<LLVMBackend*>(this)->MaterializeGenericStruct(base);
        return templateCtx != nullptr && TemplateStructNeedsInPlace(templateCtx);
    };
    const auto* self = found->second.StructType;
    const bool selfComplete = self != nullptr && !self->isOpaque();
    if (templateNeedsInPlace(typeName) && selfComplete)
    {
        auto& cached = const_cast<StructData&>(found->second);
        cached.InPlaceDecided = true;
        cached.InPlaceConstruct = true;
        return true;
    }
    std::unordered_set<std::string> seen;
    bool incomplete = false;
    bool unbuiltInstance = false;
    std::function<bool(const std::string&)> walk;
    std::function<bool(const std::string&)> walkTemplate = [&](const std::string& base) {
        if (IsCoreUniqueTemplate(base) || !seen.insert(base + "<>").second) return false;
        auto scanned = scannedTemplates_.find(base);
        if (scanned == scannedTemplates_.end())
        {
            // A template loaded from the --init cache was not scanned.
            auto* templateCtx = const_cast<LLVMBackend*>(this)->MaterializeGenericStruct(base);
            return templateCtx != nullptr && TemplateStructNeedsInPlace(templateCtx);
        }
        const auto& types = scanned->second.ValueTypes;
        return scanned->second.NeedsInPlace || std::any_of(types.begin(), types.end(),
            [&](const std::string& type) { return walk(type) || walkTemplate(type); });
    };
    walk = [&](const std::string& spelled) {
        const std::string name = ResolveTypeAlias(spelled);
        if (!seen.insert(name).second) return false;
        auto it = dataStructures.find(name);
        if (it == dataStructures.end() || it->second.IsUnion) return false;
        // A [cpp] struct keeps its C++ ABI; a plain struct holding one still builds it in its slot.
        const bool cppStruct = IsCppStructName(name);
        if (cppStruct ? name == typeName : IsCxxRecord(name)) return false;
        if (it->second.InPlaceConstruct) return true;
        if (name != typeName && templateNeedsInPlace(name)) return true;
        auto byValue = [&](const TypeAndValue& field) {
            return !field.Pointer && !field.ElemPointer && !field.IsArrayView && !field.IsAlias
                && !field.IsInterface && !field.IsFunctionPointer && walk(field.TypeName);
        };
        const auto* type = it->second.StructType;
        if (type != nullptr && !type->isOpaque())
            return std::any_of(it->second.StructFields.begin(), it->second.StructFields.end(), byValue);
        // A type declared later is still a shell: read its members as the scan recorded them.
        auto scanned = scannedAggregates_.find(name);
        if (scanned == scannedAggregates_.end())
        {
            // An unbuilt generic instance can still turn out to need the slot: its ctor waits.
            incomplete = true;
            if (MangledBase(name) != name) unbuiltInstance = true;
            return false;
        }
        if (scanned->second.NeedsInPlace) return true;
        // Templates may not be registered yet, so the walk reads what the layout prepass saw.
        if (std::any_of(scanned->second.GenericValueBases.begin(),
                        scanned->second.GenericValueBases.end(), walkTemplate))
            return true;
        // A scanned member is spelled as written: `Late` inside `ns` names `ns.Late`.
        auto scopedByValue = [&](TypeAndValue field) {
            for (std::string scope = name; !scope.empty();)
            {
                const std::string candidate = scope + "." + field.TypeName;
                if (dataStructures.count(candidate) != 0 || ResolveTypeAlias(candidate) != candidate)
                {
                    field.TypeName = candidate;
                    break;
                }
                const auto dot = scope.rfind('.');
                scope.resize(dot == std::string::npos ? 0 : dot);
            }
            return byValue(field);
        };
        return std::any_of(scanned->second.Members.begin(), scanned->second.Members.end(), scopedByValue);
    };
    const bool inPlace = walk(typeName);
    /*
     * A shell's fields are not known yet: answer for now. Once the type and every member type it
     * reaches are known, the ctor ABI is fixed (the synthesized ctor is emitted with the
     * definition), so the answer is frozen there and cached by --init.
     */
    if (!inPlace && pending != nullptr) *pending = unbuiltInstance;
    if (!inPlace && (!selfComplete || incomplete)) return false;
    auto& cached = const_cast<StructData&>(found->second);
    cached.InPlaceDecided = true;
    cached.InPlaceConstruct = inPlace;
    return inPlace;
}

bool LLVMBackend::CppStructHoldsInPlaceField(const std::string& typeName) const
{
    if (!IsCppStructName(typeName)) return false;
    auto found = dataStructures.find(typeName);
    if (found == dataStructures.end() || found->second.IsUnion) return false;
    const auto& fields = found->second.StructFields;
    return std::any_of(fields.begin(), fields.end(), [this](const TypeAndValue& field) {
        return !field.Pointer && !field.ElemPointer && !field.IsArrayView && !field.IsAlias
            && !field.IsInterface && !field.IsFunctionPointer
            && (IsInPlaceConstructedStruct(field.TypeName)
                || CppStructHoldsInPlaceField(field.TypeName));
    });
}

// A complete struct by value whose ABI still waits on a member generic instance not yet built.
llvm::StructType* LLVMBackend::InPlacePendingAggregate(
    const TypeAndValue& returnType, const std::vector<TypeAndValue>& arguments)
{
    auto pendingStruct = [this](const TypeAndValue& type) -> llvm::StructType* {
        if (type.Pointer || type.IsAlias || type.IsArrayView || type.IsInterface
            || type.IsFunctionPointer)
            return nullptr;
        auto found = dataStructures.find(ResolveTypeAlias(type.TypeName));
        if (found == dataStructures.end()) return nullptr;
        auto* structType = found->second.StructType;
        if (structType == nullptr || structType->isOpaque() || structType->isSized()) return nullptr;
        bool pending = false;
        IsInPlaceConstructedStruct(found->first, &pending);
        return pending ? structType : nullptr;
    };
    if (auto* found = pendingStruct(returnType)) return found;
    for (const auto& argument : arguments)
        if (auto* found = pendingStruct(argument)) return found;
    return nullptr;
}

LLVMBackend::AbiRecipe LLVMBackend::NativeValueConstructorRecipe(
    const TypeAndValue& returnType, const std::vector<TypeAndValue>& parameters)
{
    // By-value C++-holder params keep their indirect slots; only the return becomes sret.
    AbiRecipe recipe = ComputeCxxReturnAbiRecipe(returnType, parameters);
    auto data = GetDataStructure(returnType.TypeName);
    recipe.retSlot.kind = AbiSlot::SRetReturn;
    recipe.retSlot.structTy = data.StructType;
    // The helper preserves scanned alignment for opaque prototypes without querying their layout.
    recipe.retSlot.align = GetEffectiveAlignmentForType(returnType.TypeName, data.StructType);
    recipe.paramSlots.resize(parameters.size());
    recipe.hasLowering = true;
    return recipe;
}

void LLVMBackend::DumpState() const
{
        std::cout << std::format("  File: {}\n", sourceFileName.empty() ? "<unknown>" : sourceFileName);
        std::cout << std::format("  Location: {}:{}\n", currentLine, currentColumn);

        if (currentFunction)
        {
            const std::string rawFunction = currentFunction->getName().str();
            std::cout << std::format("  Function: {} ({})\n",
                                     SpellFunctionSymbol(*this, rawFunction), rawFunction);
        }
        else
            std::cout << "  Function: <none>\n";

        std::cout << std::format("  Scope depth: {}\n", stackNamedVariable.size());
        if (!stackNamedVariable.empty())
        {
            const auto& top = stackNamedVariable.back();
            std::cout << "  Top scope locals:";
            for (const auto& [name, _] : top.namedVariable)
                std::cout << " " << name;
            std::cout << "\n";
        }

        std::cout << std::format("  Structs registered: {}\n", dataStructures.size());
        for (const auto& [name, _] : dataStructures)
        {
            TypeAndValue type;
            type.TypeName = name;
            std::cout << std::format("    {} ({})\n", SpellType(*this, type), name);
        }
        std::cout << std::format("  Functions registered: {}\n", functionTable.size());
        for (const auto& [name, overloads] : functionTable)
            for (const auto& overload : overloads)
            {
                const std::string rawFunction = overload.UniqueName.empty()
                    ? name : overload.UniqueName;
                std::cout << std::format("    {} ({})\n",
                                         SpellFunctionSymbol(*this, rawFunction), rawFunction);
            }
    }

void LLVMBackend::InitDebugInfo(const std::string& filename, const std::string& directory)
{
        diBuilder = std::make_unique<llvm::DIBuilder>(*module);
        module->addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
        // Target is *-pc-windows-msvc: emit CodeView so lld-link can produce a PDB.
        // DWARF would be ignored by VS / WinDbg / cppvsdbg on Windows.
        if (targetWindows_)
            module->addModuleFlag(llvm::Module::Warning, "CodeView", 1);
        diFile = diBuilder->createFile(filename, directory);
        compileUnit = diBuilder->createCompileUnit(llvm::dwarf::DW_LANG_C99, diFile, "cflat", false, "", 0);
        // Seed cache so the primary translation unit's path resolves to the same
        // DIFile node that the compile unit references (avoids duplicates).
        if (!currentSourceFilePath_.empty())
            diFileCache_[currentSourceFilePath_] = diFile;
    }

void LLVMBackend::FinalizeDebugInfo()
{
        if (!diBuilder) return;
        // Emit DI for all globals now that struct types are fully laid out.
        for (auto& p : pendingGlobalDI_)
        {
            auto* diType = GetDIType(p.typeValue);
            std::string displayName = p.typeValue.VariableName;
            const std::string enumKey = ResolveEnumTypeName(p.typeValue.TypeName);
            if (!enumKey.empty() && IsGenericLocalEnumKey(enumKey))
            {
                const size_t memberDot = displayName.rfind('.');
                const size_t enumDot = enumKey.rfind('.');
                if (memberDot != std::string::npos && enumDot != std::string::npos
                    && displayName.starts_with(enumKey + "."))
                    displayName = enumKey.substr(enumDot + 1) + displayName.substr(memberDot);
            }
            auto* diGVE = diBuilder->createGlobalVariableExpression(
                p.scope != nullptr ? p.scope : compileUnit,
                displayName, p.gVar->getName(),
                p.file, p.line, diType,
                p.isLocalToUnit, /*isDefined*/ true);
            p.gVar->addDebugInfo(diGVE);
        }
        pendingGlobalDI_.clear();
        diBuilder->finalize();
    }

void LLVMBackend::SetCurrentDebugLocation(size_t line, size_t col)
{
        if (!currentSubprogram || !diBuilder) return;
        builder->SetCurrentDebugLocation(llvm::DILocation::get(*context, (unsigned)line, (unsigned)col, currentSubprogram));
    }

void LLVMBackend::ClearCurrentSubprogram()
{
        currentSubprogram = nullptr;
        builder->SetCurrentDebugLocation(llvm::DebugLoc());
    }

void LLVMBackend::AbortFunctionBlocks(size_t targetDepth, llvm::Function* onlyFunction)
{
        auto abortBlocks = [&](llvm::Function& fn) {
            for (auto& bb : fn)
                if (!cflat_llvm::GetTerminatorOrNull(&bb))
                {
                    builder->SetInsertPoint(&bb);
                    builder->CreateUnreachable();
                }
        };
        if (onlyFunction != nullptr)
            abortBlocks(*onlyFunction);
        else
            for (auto& fn : *module)
                abortBlocks(fn);
        while (stackNamedVariable.size() > targetDepth)
        {
            RestoreScopedOwnedRebinds(stackNamedVariable.back());
            stackNamedVariable.pop_back();
        }
    }

LLVMBackend::BuilderState LLVMBackend::SaveBuilderState()
{
        BuilderState s{ builder->saveIP(), currentFunction, currentSubprogram, builder->getCurrentDebugLocation(),
                        currentFunctionReturnsOwned, currentFunctionReturnIsArrayView, currentFunctionReturnTypeName,
                        currentFunctionReturnTV, currentFunctionAbiRecipe };
        s.aliasDomain = aliasDomain_;
        s.aliasScopes = std::move(aliasScopes_);
        s.viewScopeByOrigin = std::move(viewScopeByOrigin_);
        aliasDomain_ = nullptr;
        aliasScopes_.clear();
        viewScopeByOrigin_.clear();
        // Park the outer function's pending owned temps in the saved state and start the
        // nested emission with empty lists (see the BuilderState field comment).
        s.pendingStringTemps  = std::move(pendingOwnedStringTemps);
        s.pendingClosureTemps = std::move(pendingOwnedClosureTemps);
        s.pendingStructTemps  = std::move(pendingOwnedStructTemps);
        s.operandSources = std::move(operandSources_);
        s.pendingPtrTemps     = std::move(pendingOwnedPtrTemps);
        s.ownedReturnTemps    = std::move(ownedReturnTemps_);
        s.ownedReturnReleaseTemps = std::move(ownedReturnReleaseTemps_);
        s.ownedNewTemps       = std::move(ownedNewTemps_);
        s.nullConditionalTempResults = std::move(nullConditionalTempResults_);
        s.valueElementTypeNames = std::move(valueElementTypeNames_);
        s.fatInterfaceValueTypeNames = std::move(fatInterfaceValueTypeNames_);
        s.viewJoinTypes = std::move(viewJoinTypes_);
        s.interfaceBoxRecords = std::move(interfaceBoxRecords_);
        s.nullCoalesceJoins   = std::move(nullCoalesceJoins_);
        s.rrefSpillValues     = std::move(rrefSpillValues_);
        s.joinArmOccurrences  = std::move(joinArmOccurrences_);
        s.codeValues          = std::move(codeValues_);
        s.dataValues          = std::move(dataValues_);
        s.codeValueDataCasts  = std::move(codeValueDataCasts_);
        s.owningTempUniqueFields = std::move(owningTempUniqueFields_);
        s.owningTempRawPointerFields = std::move(owningTempRawPointerFields_);
        s.owningTempRawPointerFieldAddresses = std::move(owningTempRawPointerFieldAddresses_);
        s.owningTempRawPointerFieldOwners = std::move(owningTempRawPointerFieldOwners_);
        s.launderedTempUniqueFields = std::move(launderedTempUniqueFields_);
        s.pendingLaunderTempUniqueFields = std::move(pendingLaunderTempUniqueFields_);
        s.dataValueCodeCasts  = std::move(dataValueCodeCasts_);
        s.savedCastOccurrence = currentCastOccurrence_;
        currentCastOccurrence_ = 0;
        s.movedOutPtrValues   = std::move(movedOutPtrValues_);
        s.movedOutSourceSlots = std::move(movedOutSourceSlots_);
        s.movedBorrowedPtrValues = std::move(movedBorrowedPtrValues_);
        s.borrowedAddressValues = std::move(borrowedAddressValues_);
        s.slotReadMayBorrowValues = std::move(slotReadMayBorrowValues_);
        s.movedBorrowedThroughFieldValues = std::move(movedBorrowedThroughFieldValues_);
        s.nonOwningStructJoins = std::move(nonOwningStructJoins_);
        s.uniqueFieldReadValues = std::move(uniqueFieldReadValues_);
        s.uniqueFieldReadJoins = std::move(uniqueFieldReadJoins_);
        s.aliasValues = std::move(aliasValues_);
        s.aliasTransferResults = std::move(aliasTransferResults_);
        s.aliasReturnTempSlots = std::move(aliasReturnTempSlots_);
        s.tempFieldValues = std::move(tempFieldValues_);
        s.tempSubscriptValues = std::move(tempSubscriptValues_);
        s.globalAssignBorrowOrigin = globalAssignBorrowOrigin_;
        s.globalAssignBorrowedAddress = globalAssignBorrowedAddress_;
        s.globalAssignMayBorrowedAddress = globalAssignMayBorrowedAddress_;
        // Mark the function we are leaving mid-body INCOMPLETE for the escape analysis
        // (see FunctionBodyIsComplete); RestoreBuilderState pops it back off.
        if (currentFunction != nullptr) suspendedFunctions_.push_back(currentFunction);
        pendingOwnedStringTemps.clear();
        pendingOwnedClosureTemps.clear();
        pendingOwnedStructTemps.clear();
        pendingOwnedPtrTemps.clear();
        ownedReturnTemps_.clear();
        ownedReturnReleaseTemps_.clear();
        ownedNewTemps_.clear();
        nullConditionalTempResults_.clear();
        valueElementTypeNames_.clear();
        fatInterfaceValueTypeNames_.clear();
        viewJoinTypes_.clear();
        interfaceBoxRecords_.clear();
        nullCoalesceJoins_.clear();
        rrefSpillValues_.clear();
        joinArmOccurrences_.clear();
        codeValues_.clear();
        dataValues_.clear();
        codeValueDataCasts_.clear();
        owningTempUniqueFields_.clear();
        owningTempRawPointerFields_.clear();
        owningTempRawPointerFieldAddresses_.clear();
        owningTempRawPointerFieldOwners_.clear();
        launderedTempUniqueFields_.clear();
        pendingLaunderTempUniqueFields_.clear();
        dataValueCodeCasts_.clear();
        movedOutPtrValues_.clear();
        movedOutSourceSlots_.clear();
        movedBorrowedPtrValues_.clear();
        borrowedAddressValues_.clear();
        slotReadMayBorrowValues_.clear();
        movedBorrowedThroughFieldValues_.clear();
        nonOwningStructJoins_.clear();
        uniqueFieldReadValues_.clear();
        uniqueFieldReadJoins_.clear();
        aliasValues_.clear();
        aliasTransferResults_.clear();
        aliasReturnTempSlots_.clear();
        tempFieldValues_.clear();
        tempSubscriptValues_.clear();
        return s;
    }

void LLVMBackend::RestoreBuilderState(const BuilderState& state)
{
        builder->restoreIP(state.ip);
        // Pop the suspend marker SaveBuilderState pushed for this frame (see suspendedFunctions_).
        if (!suspendedFunctions_.empty() && suspendedFunctions_.back() == state.function)
            suspendedFunctions_.pop_back();
        currentFunction = state.function;
        currentSubprogram = state.subprogram;
        builder->SetCurrentDebugLocation(state.debugLoc);
        currentFunctionReturnsOwned = state.returnsOwned;
        currentFunctionReturnIsArrayView = state.returnIsArrayView;
        currentFunctionReturnTypeName = state.returnTypeName;
        currentFunctionReturnTV  = state.returnTV;
        currentFunctionAbiRecipe = state.abiRecipe;
        aliasDomain_             = state.aliasDomain;
        aliasScopes_             = state.aliasScopes;
        viewScopeByOrigin_       = state.viewScopeByOrigin;
        pendingOwnedStringTemps  = state.pendingStringTemps;
        pendingOwnedClosureTemps = state.pendingClosureTemps;
        pendingOwnedStructTemps  = state.pendingStructTemps;
        operandSources_          = state.operandSources;
        pendingOwnedPtrTemps     = state.pendingPtrTemps;
        ownedReturnTemps_        = state.ownedReturnTemps;
        ownedReturnReleaseTemps_ = state.ownedReturnReleaseTemps;
        ownedNewTemps_           = state.ownedNewTemps;
        nullConditionalTempResults_ = state.nullConditionalTempResults;
        valueElementTypeNames_   = state.valueElementTypeNames;
        fatInterfaceValueTypeNames_ = state.fatInterfaceValueTypeNames;
        viewJoinTypes_ = state.viewJoinTypes;
        interfaceBoxRecords_    = state.interfaceBoxRecords;
        nullCoalesceJoins_      = state.nullCoalesceJoins;
        rrefSpillValues_        = state.rrefSpillValues;
        joinArmOccurrences_     = state.joinArmOccurrences;
        codeValues_             = state.codeValues;
        dataValues_             = state.dataValues;
        codeValueDataCasts_     = state.codeValueDataCasts;
        owningTempUniqueFields_ = state.owningTempUniqueFields;
        owningTempRawPointerFields_ = state.owningTempRawPointerFields;
        owningTempRawPointerFieldAddresses_ = state.owningTempRawPointerFieldAddresses;
        owningTempRawPointerFieldOwners_ = state.owningTempRawPointerFieldOwners;
        launderedTempUniqueFields_ = state.launderedTempUniqueFields;
        pendingLaunderTempUniqueFields_ = state.pendingLaunderTempUniqueFields;
        dataValueCodeCasts_     = state.dataValueCodeCasts;
        currentCastOccurrence_  = state.savedCastOccurrence;
        movedOutPtrValues_       = state.movedOutPtrValues;
        movedOutSourceSlots_     = state.movedOutSourceSlots;
        movedBorrowedPtrValues_  = state.movedBorrowedPtrValues;
        borrowedAddressValues_   = state.borrowedAddressValues;
        slotReadMayBorrowValues_ = state.slotReadMayBorrowValues;
        movedBorrowedThroughFieldValues_ = state.movedBorrowedThroughFieldValues;
        nonOwningStructJoins_    = state.nonOwningStructJoins;
        uniqueFieldReadValues_   = state.uniqueFieldReadValues;
        uniqueFieldReadJoins_    = state.uniqueFieldReadJoins;
        aliasValues_             = state.aliasValues;
        aliasTransferResults_    = state.aliasTransferResults;
        aliasReturnTempSlots_    = state.aliasReturnTempSlots;
        tempFieldValues_         = state.tempFieldValues;
        tempSubscriptValues_      = state.tempSubscriptValues;
        globalAssignBorrowOrigin_       = state.globalAssignBorrowOrigin;
        globalAssignBorrowedAddress_    = state.globalAssignBorrowedAddress;
        globalAssignMayBorrowedAddress_ = state.globalAssignMayBorrowedAddress;
    }

bool LLVMBackend::IsWinrtProjectedType(const std::string& name) const
{
        return winrtThinInterfaces_.count(name) != 0 || winrtValueStructs_.count(name) != 0
            || IsWinrtFullName(name);
    }

bool LLVMBackend::RelativePathEscapesUp(const std::filesystem::path& rel)
{
        return rel.string().rfind("..", 0) == 0;
    }

std::filesystem::path LLVMBackend::DefSitePath(const std::string& site)
{
        auto openParen = site.rfind('(');
        if (openParen == std::string::npos) return {};
        return std::filesystem::path(site.substr(0, openParen));
    }

std::string LLVMBackend::InstalledCoreRelative(const std::filesystem::path& p) const
{
        if (runtimeDir.empty()) return {};
        std::error_code ec;
        auto coreDir = std::filesystem::weakly_canonical(std::filesystem::path(runtimeDir) / "core", ec);
        if (ec) return {};
        auto rel = p.lexically_relative(coreDir);
        if (rel.empty() || RelativePathEscapesUp(rel)) return {};
        return rel.string();
    }

std::string LLVMBackend::TailBelowCoreDir(const std::filesystem::path& p)
{
        std::vector<std::filesystem::path> parts(p.begin(), p.end());
        for (size_t k = parts.size(); k-- > 0;)
        {
            if (k + 1 >= parts.size() || parts[k].string() != "core") continue;
            std::filesystem::path tail;
            for (size_t j = k + 1; j < parts.size(); ++j) tail /= parts[j];
            return tail.string();
        }
        return {};
    }

bool LLVMBackend::IsSameCoreFileDefSite(const std::string& siteA, const std::string& siteB) const
{
        auto pathA = DefSitePath(siteA), pathB = DefSitePath(siteB);
        if (pathA.empty() || pathB.empty()) return false;

        std::string installedA = InstalledCoreRelative(pathA), installedB = InstalledCoreRelative(pathB);
        if (installedA.empty() == installedB.empty()) return false;

        const std::string& installedRel = installedA.empty() ? installedB : installedA;
        const std::filesystem::path& other = installedA.empty() ? pathA : pathB;
        std::string otherTail = TailBelowCoreDir(other);
        return !otherTail.empty() && otherTail == installedRel;
    }

bool LLVMBackend::TrackAggregateDefinitionSite(const std::string& name, const std::string& site,
                                               bool isGenericTemplate)
{
        if (name.empty() || site.empty()) return false;
        const std::string rejectedKey = name + "\n" + site;
        if (rejectedAggregateDefSites_.count(rejectedKey) != 0) return false;

        auto previous = aggregateDefSites_.find(name);
        if (previous != aggregateDefSites_.end())
        {
            if (previous->second == site || IsSameCoreFileDefSite(previous->second, site)) return false;
            const bool previousWasCore = coreAggregateDefs_.count(name) != 0;
            // A user type beside a core one keeps master's handling: a warm --init cache never
            // recorded the core site, so refusing here would differ between cold and warm compiles.
            if (previousWasCore && !currentSourceIsCore_)
            {
                if (isGenericTemplate)
                {
                    previous->second = site;
                    coreAggregateDefs_.erase(name);
                }
                return false;
            }
            if (!previousWasCore && currentSourceIsCore_) return false;
            rejectedAggregateDefSites_.insert(rejectedKey);
            return true;
        }
        aggregateDefSites_.emplace(name, site);
        if (currentSourceIsCore_) coreAggregateDefs_.insert(name);
        return false;
    }

std::string LLVMBackend::ShortenDefSiteForDisplay(const std::string& site, bool isCore) const
{
        auto openParen = site.rfind('(');
        if (openParen == std::string::npos) return site;
        std::filesystem::path p(site.substr(0, openParen));
        std::string suffix = site.substr(openParen);

        if (isCore)
        {
            std::string rel = InstalledCoreRelative(p);
            if (!rel.empty())
                return (std::filesystem::path("core") / rel).string() + suffix;
        }

        std::error_code ec;
        auto rel = std::filesystem::relative(p, ec);
        if (!ec && !rel.empty() && !RelativePathEscapesUp(rel))
            return rel.string() + suffix;
        return p.filename().string() + suffix;
    }

std::string LLVMBackend::ShortenImportPathForDisplay(const std::string& path) const
{
        std::filesystem::path p(path);
        std::error_code ec;
        auto rel = std::filesystem::relative(p, ec);
        if (!ec && !rel.empty() && !RelativePathEscapesUp(rel))
            return rel.string();
        return p.filename().string();
    }

std::string LLVMBackend::SpellExistingLinkageSignature(const std::string& mangledName,
                                                       llvm::Function* existing) const
{
        for (const auto& [key, syms] : functionTable)
            for (const auto& sym : syms)
                if (sym.External && sym.UniqueName == mangledName)
                    return SpellDeclaredSignature(sym.ReturnType, sym.Parameters, sym.Variadic);

        // No CFlat declaration owns the symbol (a compiler-emitted runtime helper). Print the
        // lowered type rather than invent a spelling - it is a type, not a user-facing name.
        std::string lowered;
        llvm::raw_string_ostream stream(lowered);
        if (existing != nullptr) existing->getFunctionType()->print(stream);
        return lowered.empty() ? std::string("<unknown>") : lowered;
    }

bool LLVMBackend::IsCoreFileIoLinkageName(const std::string& linkageName)
{
        static constexpr std::string_view names[] = {
            "fopen", "fclose", "fread", "fwrite", "fgets", "feof", "fseek", "ftell"
        };
        for (std::string_view name : names)
            if (name == linkageName) return true;
        return false;
    }

llvm::BasicBlock* LLVMBackend::CreateBasicBlock(const std::string& name, llvm::Function* fn)
{
        // A constant fold's blocks belong to its throwaway function, not to the function around it.
        if (fn == nullptr)
            fn = InsideConstantFold() ? constantFoldFunction_ : currentFunction;

        return llvm::BasicBlock::Create(*context, name, fn);
    }

void LLVMBackend::SwitchToBlock(llvm::BasicBlock* block)
{
        builder->SetInsertPoint(block);
    }

llvm::UncondBrInst* LLVMBackend::CreateJump(llvm::BasicBlock* block)
{
        if (block && IsInsertBlockLive())
            return builder->CreateBr(block);
        return nullptr;
    }

llvm::Type* LLVMBackend::GetFunctionReturnType(const std::string& functionName) const
{
        auto it = functionTable.find(functionName);
        if (it == functionTable.end() || it->second.empty())
            return nullptr;
        return GetFunctionReturnABIType(it->second.front().ReturnType);
    }

LLVMBackend::TypeAndValue LLVMBackend::GetFunctionReturnTypeInfo(const std::string& functionName) const
{
        auto it = functionTable.find(functionName);
        if (it == functionTable.end() || it->second.empty())
            return {};
        return it->second.front().ReturnType;
    }

std::string LLVMBackend::CreateAnonFunctionName()
{
        return "__lambda_" + std::to_string(lambdaCounter++);
    }

LLVMBackend::TypeAndValue LLVMBackend::MakeFuncPtrTypeAndValue(const std::string& functionName) const
{
        auto it = functionTable.find(functionName);
        if (it == functionTable.end() || it->second.empty())
            return {};

        // Prefer non-method overloads so that a plain function name isn't
        // shadowed by a struct method registered under the same key.
        const FunctionSymbol* chosen = &it->second.front();
        for (const auto& sym : it->second)
        {
            if (!sym.IsMethod) { chosen = &sym; break; }
        }

        TypeAndValue tv;
        tv.IsFunctionPointer = true;
        if (!chosen->ReturnType.TypeName.empty() || tv.Rare.engaged())
            tv.Rare.mut().FuncPtrReturnTypeName = chosen->ReturnType.TypeName;
        tv.FuncPtrReturnPointer = chosen->ReturnType.Pointer;
        tv.FuncPtrReturnOwned = chosen->ReturnType.IsMove;
        tv.FuncPtrReturnAlias = chosen->ReturnType.IsAlias;
        tv.FuncPtrVariadic = chosen->Variadic;
        tv.FuncPtrReturnPointerDepth = chosen->ReturnType.ValuePointerDepth();
        // Pointee const is part of the function type, a C++ function's included.
        tv.FuncPtrReturnConstMask = chosen->ReturnType.FunctionReturnConstMask();
        for (const auto& p : chosen->Parameters)
        {
            TypeAndValue::FuncPtrParam fp;
            fp.TypeName = p.TypeName;
            fp.Pointer = p.Pointer;
            fp.IsArrayView = p.IsArrayView;
            fp.AllocAlignValue = p.AllocAlignValue;
            fp.IsMove = p.IsMove;
            // Same as the Lookup twin: an inferred sink belongs to the function's signature.
            fp.IsOwningSink = p.IsOwningSink;
            fp.IsConsumeInferredSink = p.IsConsumeInferredSink;
            fp.IsReturnInferredSink = p.IsReturnInferredSink;
            fp.IsWriteInferredSink = p.IsWriteInferredSink;
            fp.IsRvalueRef = p.IsRvalueRef;
            fp.PointerDepth = p.ValuePointerDepth();
            fp.ConstMask = p.FunctionParamConstMask();
            fp.IsCxxRefToPointer = p.IsCxxRefToPointer;
            if (fp.IsCxxRefToPointer && p.CxxConstRef())
                fp.ConstMask |= static_cast<int64_t>(TypeAndValue::ConstBitAt(fp.PointerDepth));
            fp.IsPointeeConst = (fp.ConstMask & 1) != 0;
            fp.IsAlias = ParameterIsAliasByPointer(p);
            if (chosen->IsCxx) fp.SetCxxReferentFromParameter(p);
            tv.Rare.mut().FuncPtrParams.push_back(fp);
        }
        return tv;
    }

// A call through a function value returns its type's pointee const (`function<(const char)*()>`).
void LLVMBackend::ApplyFuncPtrReturnConst(const TypeAndValue& funcPtrType, TypeAndValue& retTV)
{
        if (funcPtrType.FuncPtrReturnConstMask < 0
            && (!funcPtrType.FuncPtrReturnAlias || !funcPtrType.FuncPtrReturnPointer)) return;
        retTV.PointerDepth = std::max(funcPtrType.FuncPtrReturnPointerDepth,
                                      funcPtrType.FuncPtrReturnPointer ? 1 : 0);
        retTV.ElemPointer = retTV.PointerDepth >= 2;
        if (funcPtrType.FuncPtrReturnConstMask >= 0)
            retTV.ConstMask = static_cast<uint32_t>(funcPtrType.FuncPtrReturnConstMask);
        if (funcPtrType.FuncPtrReturnAlias && funcPtrType.FuncPtrReturnConstMask > 0)
            retTV.MarkCxxRef();
    }

void LLVMBackend::CheckIndirectCallArgShape(llvm::Value* arg, llvm::Type* destTy, size_t index,
                                   const std::string& paramTypeName)
{
        if (arg == nullptr || destTy == nullptr) return;
        auto* stringTy = llvm::StructType::getTypeByName(*context, "string");
        if (arg->getType() == stringTy && destTy->isPointerTy()
            && (paramTypeName == "char" || paramTypeName == "i8"))
        {
            LogErrorMessage(
                "cannot pass '{}' to the '{}' parameter {} through a function value: a "
                "'{}' is a {} value, not a '{}'. Pass the buffer explicitly with '{}'.",
                { "string", "char*", std::to_string(index + 1), "string", "{ptr,len}",
                  "char*", ".data()" });
            return;
        }
        if (!arg->getType()->isPointerTy() || destTy->isPointerTy()) return;

        // An unnamed slot gets the shorter message: naming a type it does not have, or advising a
        // '*' spelling of it, would be advice the caller cannot follow.
        std::string shown = SpellType(*this, TypeAndValue{ .TypeName = paramTypeName });
        const bool writable = !shown.empty();
        if (shown.empty())
        {
            LogErrorMessage(
                "call through a function value: cannot pass a pointer as argument {} - that "
                "parameter is a by-value slot and there is no implicit dereference. Write '*' at "
                "the call site to pass the pointee.", { std::to_string(index + 1) });
            return;
        }
        // Same rule as the virtual site: a nested instantiation renders ambiguously, so it keeps
        // the raw name and loses the advice clause.
        std::string advice = writable
            ? std::format(", or declare the parameter as '{}*'", shown) : std::string();
        LogRawError(std::format(
            "call through a function value: cannot pass a pointer as argument {} - parameter {} is "
            "the by-value type '{}' and there is no implicit dereference. Write '*' at the call "
            "site to pass the pointee{}.",
            index + 1, index + 1, shown, advice));
    }

// Argument signedness for an indirect call: a u32 literal/expression must zero-extend
// into a wider parameter, exactly as the direct-call path does.
static bool IndirectArgIsUnsigned(const std::vector<LLVMBackend::NamedVariable>* argNVs, size_t i)
{
        return argNVs != nullptr && i < argNVs->size()
            && (*argNVs)[i].TypeAndValue.IsUnsignedInteger() != -1;
    }

static unsigned IndirectArgArithWidth(const std::vector<LLVMBackend::NamedVariable>* argNVs, size_t i)
{
        return argNVs != nullptr && i < argNVs->size() ? (*argNVs)[i].ArithNarrowWidth : 0;
    }

llvm::Value* LLVMBackend::CreateIndirectCall(const TypeAndValue& funcPtrType, llvm::Value* funcPtr,
                                             std::vector<llvm::Value*> args,
                                             const std::vector<NamedVariable>* argNVs,
                                             const std::vector<llvm::Value*>* rawArrayCounts,
                                             const llvm::Function* retentionTarget,
                                             bool checkUnknownTempLifetime,
                                             const llvm::Value* targetStorage)
{
        // A by-value argument whose type has no layout yet may own: the module end decides.
        for (llvm::Value* value : args)
            MarkOpaqueReturnBorrow(value);
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        lastCxxRetTemp_ = nullptr;
        lastCxxRetValue_ = nullptr;
        lastLoweredRetTemp_ = nullptr;
        lastLoweredRetValue_ = nullptr;
        // Converting-constructor plan part B: a by-value native struct parameter of the function
        // type takes another type's argument as the spelled `T(u)` (one signature, no ranking).
        std::vector<NamedVariable> convertedArgNVs;
        if (argNVs != nullptr)
            for (size_t i = 0; i < argNVs->size() && i < args.size()
                 && i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
            {
                const TypeAndValue param = FuncPtrParamAsTypeAndValue(funcPtrType.Rare.get().FuncPtrParams[i], i);
                // A named argument may arrive by storage; the probe reads the loaded value passed here.
                NamedVariable source = (*argNVs)[i];
                if (source.Primary == nullptr) source.Primary = args[i];
                if (!NativeConvertingCtorArgument(source, param))
                {
                    // A scalar no constructor takes never binds a native struct slot; a pointer keeps
                    // the by-value slot diagnostic below.
                    bool pointerSource = false;
                    const std::string spelled
                        = UnconvertibleNativeStructSource(source, args[i], param, &pointerSource);
                    if (!spelled.empty() && !pointerSource)
                    {
                        LogErrorMessage(
                            "cannot pass argument {} of type '{}' to parameter {} of type '{}' "
                            "through a function value: no constructor of '{}' takes it under the "
                            "call rules", { std::to_string(i + 1), spelled, std::to_string(i + 1),
                            SpellType(*this, param), SpellType(*this, param) });
                    }
                    continue;
                }
                if (convertedArgNVs.empty()) convertedArgNVs = *argNVs;
                convertedArgNVs[i] = std::move(source);
                if (ConvertThroughNativeConvertingCtor(convertedArgNVs[i], param)
                    != CxxConvertingCtorResult::Converted)
                    return nullptr;
                args[i] = convertedArgNVs[i].Primary;
            }
        if (!convertedArgNVs.empty()) argNVs = &convertedArgNVs;
        // A function value binds its parameters as a call does: a proven non-char pointer never reads as text.
        if (argNVs != nullptr)
            for (size_t i = 0; i < argNVs->size() && i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
            {
                TypeAndValue shown;
                if (IsNonCharPointerValueIntoString((*argNVs)[i],
                        FuncPtrParamAsTypeAndValue(funcPtrType.Rare.get().FuncPtrParams[i], i), &shown, true))
                {
                    LogError(NonCharPointerIntoStringText(shown));
                    return nullptr;
                }
            }
        // The callee is any bindable function, so its count requirement is the union over them.
        if (argNVs != nullptr)
            RequireKnownFuncPtrViewArguments(funcPtrType, *argNVs);
        const llvm::Function* ownershipTarget = nullptr;
        TypeAndValue indirectReturn;
        std::vector<TypeAndValue> indirectParams;
        UnpackFuncPtrSignature(funcPtrType, indirectReturn, indirectParams);
        // The callee is unknown: a result that may hold a pointer or interface may borrow from any
        // argument, so its temps stay (today's behaviour); a void / scalar / pointer-free result releases.
        const bool resultMayBorrow = indirectReturn.Pointer || indirectReturn.IsAlias
            || indirectReturn.IsInterface
            || (indirectReturn.TypeName != "void" && TypeHoldsPointer(GetType(indirectReturn)));
        if (checkUnknownTempLifetime)
        {
            std::vector<TypeAndValue> params;
            params.reserve(funcPtrType.Rare.get().FuncPtrParams.size());
            for (size_t i = 0; i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
                params.push_back(FuncPtrParamAsTypeAndValue(funcPtrType.Rare.get().FuncPtrParams[i], i));
            bool needsTargetSetProof = false;
            std::vector<bool> owningTempArgs(args.size(), false);
            for (size_t i = 0; i < args.size() && i < params.size(); ++i)
            {
                const TypeAndValue& param = params[i];
                const bool owningSink = param.IsMove || param.IsUnique || param.IsInterfaceSink
                    || (OwningSinkConsumesConcrete(param)
                        && (param.Pointer || IsOwningValueOrClosureType(param.TypeName)));
                owningTempArgs[i] = args[i] != nullptr && args[i]->getType()->isPointerTy()
                    && ValueContainsOwningPtrTemp(args[i]);
                if (owningTempArgs[i] && !owningSink)
                    needsTargetSetProof = true;
            }
            if (targetStorage != nullptr && needsTargetSetProof && retentionTarget == nullptr)
                retentionTarget = FunctionPointerNonRetainingTargetFromStorage(
                    targetStorage, args, params, owningTempArgs);
            CheckUnprovenOwningPtrTempArgs(retentionTarget, args, params, false);
            if (targetStorage != nullptr && needsTargetSetProof)
            {
                DeferredFunctionPointerTargetCall pending;
                pending.Storage = targetStorage;
                pending.InitialTarget = retentionTarget;
                pending.Args = args;
                pending.Params = std::move(params);
                pending.OwningTempArgs = std::move(owningTempArgs);
                pending.File = sourceFileName;
                pending.Line = currentLine;
                pending.Column = currentColumn;
                if (!expectedError.empty() && expectedError != fileScopeExpectedError_)
                    pending.Owner = activeExpectScope_;
                deferredFunctionPointerTargetCalls_.push_back(std::move(pending));
            }
            if (retentionTarget != nullptr && !retentionTarget->isDeclaration()
                && FunctionBodyIsComplete(retentionTarget))
                ownershipTarget = retentionTarget;
            // A proven non-retaining target set: an owned pointer temp in a non-sink slot is released
            // at the end of the full expression (C++ temporary rule), unless the result may borrow,
            // or some target takes it by a sink parameter (that target owns it).
            if (ownershipTarget != nullptr && !resultMayBorrow)
                for (size_t i = 0; i < args.size() && i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
                {
                    const TypeAndValue param = FuncPtrParamAsTypeAndValue(funcPtrType.Rare.get().FuncPtrParams[i], i);
                    const bool sinkSlot = param.IsMove || param.IsUnique || param.IsInterfaceSink
                        || (OwningSinkConsumesConcrete(param)
                            && (param.Pointer || IsOwningValueOrClosureType(param.TypeName)));
                    if (!sinkSlot && args[i] != nullptr && IsOwningPtrTempValue(args[i]))
                        RegisterFunctionValueReleaseGate(args[i], targetStorage, static_cast<unsigned>(i));
                }
        }
        if (argNVs != nullptr)
        {
            for (size_t i = 0; i < argNVs->size() && i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
            {
                const auto& fp = funcPtrType.Rare.get().FuncPtrParams[i];
                if (fp.Pointer || fp.IsAlias || IsCxxRecord(fp.TypeName)) continue;
                TypeAndValue param = FuncPtrParamAsTypeAndValue(fp, i);
                bool aliasSlotParam = i < indirectParams.size()
                    && ParamIsAliasReturnSlot(indirectReturn, indirectParams[i]);
                bool paramTakesOwnership = fp.IsMove
                    || (aliasSlotParam && !IsCopyableType(fp.TypeName))
                    || IsCoreUniqueType(fp.TypeName)
                    || (OwningSinkConsumesConcrete(param)
                        && (fp.TypeName == "string" || IsOwningValueType(fp.TypeName)));
                // A borrowing slot: no target destroys an rvalue temp, so it ends with the full
                // expression - brace and call-produced temps alike, as on the direct path.
                if (!paramTakesOwnership)
                {
                    // An in-place prvalue is owned by its caller slot (registered at the argument site).
                    // A unique owner lent as an interface was registered when its pointer was read.
                    const TypeAndValue& argType = (*argNVs)[i].TypeAndValue;
                    const bool lentOwner = param.IsFatInterfaceValue() && !argType.Pointer
                        && IsCoreUniqueType(argType.TypeName);
                    if (!ParameterUsesInPlaceStorage(param) && !lentOwner)
                        RegisterBorrowedByValueArgTemp((*argNVs)[i], param);
                    // Owned interface temp in a plain borrow slot: released at statement end unless the
                    // result may borrow from it or a target of the function value owns it.
                    if (param.IsFatInterfaceValue() && !argType.Pointer && (*argNVs)[i].Storage == nullptr
                        && IsCoreUniqueType(argType.TypeName))
                        RegisterLentOwnerKeepGate(args[i], targetStorage, static_cast<unsigned>(i));
                    if (!resultMayBorrow && targetStorage != nullptr)
                        RegisterBorrowedInterfaceArgTemp((*argNVs)[i], param, nullptr, static_cast<unsigned>(i),
                                                         targetStorage);
                }
            }
        }
        // Pointer references were checked at their referent depth by FuncPtrArgDepthMismatch.
        // #6 through a function value: its recorded parameter pointee const, else the interop
        // flag (then every level is read-only).
        for (size_t i = 0; i < args.size() && i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
        {
            const auto& param = funcPtrType.Rare.get().FuncPtrParams[i];
            // A C++ class pointer parameter judges only the pointee const on the class's type
            // (a const C++ result, or a local that inherited it).
            const bool cxxClassParam = IsCxxRecord(param.TypeName);
            if (!param.Pointer || param.IsAlias || param.IsRvalueRef) continue;
            TypeAndValue target;
            target.TypeName = param.TypeName;
            target.Pointer = true;
            target.PointerDepth = param.PointerDepth > 0 ? param.PointerDepth : 1;
            target.ElemPointer = target.PointerDepth >= 2;
            if (param.ConstMask >= 0)
                target.ConstMask = static_cast<uint32_t>(param.ConstMask);
            else if (param.IsPointeeConst)
                target.ConstMask = TypeAndValue::ConstBitsBelow(target.ValuePointerDepth());
            const TypeAndValue source = argNVs != nullptr && i < argNVs->size()
                ? (*argNVs)[i].TypeAndValue : TypeAndValue{};
            std::string from, to;
            if (ConversionDiscardsConst(args[i], source, target, from, to, false, cxxClassParam))
                LogError(std::format(
                    "cannot pass argument {} ('{}') to parameter '{}' ('{}'): the conversion "
                    "discards const", i + 1, from, i + 1, to));
        }
        auto prepareCxxSret = [&](const TypeAndValue& retTV)
            -> std::pair<llvm::Type*, llvm::Value*> {
            if (retTV.Pointer || retTV.IsAlias
                || !ReturnsViaSretAbi(retTV.TypeName))
                return { nullptr, nullptr };
            auto* structTy = GetType(retTV);
            if (structTy == nullptr || !structTy->isStructTy()) return { nullptr, nullptr };
            llvm::Value* dest = nullptr;
            const bool pendingCallSiteMatches = pendingCxxSretTargetDest_ == nullptr
                || pendingCxxSretDest_ != pendingCxxSretTargetDest_
                || pendingCxxSretCallSite_ == pendingCallSite_;
            if (pendingCxxSretDest_ != nullptr && pendingCxxSretTypeName_ == retTV.TypeName
                && pendingCallSiteMatches)
            {
                dest = pendingCxxSretDest_;
                pendingCxxSretDest_ = nullptr;
                pendingCxxSretTypeName_.clear();
                if (pendingCxxSretTargetDest_ == dest)
                {
                    pendingCxxSretTargetDest_ = nullptr;
                    pendingCxxSretCallSite_ = nullptr;
                }
            }
            else
            {
                const uint64_t align = module->getDataLayout().getABITypeAlign(structTy).value();
                dest = AllocaAtEntry(structTy, nullptr, "cxx.indirect.rettemp", align);
                // A classified CFlat-only result keeps by-value ownership (see the direct call).
                if (IsCFlatSretValue(retTV.TypeName))
                {
                    lastLoweredRetTemp_ = dest;
                    // A native in-place result is adopted by its declaration like a ctor result.
                    if (ReturnsViaNativeSret(retTV.TypeName)) lastLoweredInPlaceRetTemp_ = dest;
                }
                else
                {
                    RegisterOwnedStructTemp(dest, retTV.TypeName);
                    lastCxxRetTemp_ = dest;
                }
            }
            return { structTy, dest };
        };
        // A by-value return whose type is still opaque: revisit once it completes.
        auto recordOpaqueReturn = [&](llvm::CallBase* call, llvm::Value* slot) {
            if (call == nullptr || funcPtrType.FuncPtrReturnPointer
                || funcPtrType.FuncPtrReturnAlias)
                return;
            // Already returned through a slot whose type has no layout: its destructor is unknown.
            if (auto* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(slot))
            {
                if (auto* st = llvm::dyn_cast<llvm::StructType>(alloca->getAllocatedType());
                    st != nullptr && st->isOpaque())
                    opaqueReturnDiscardSites_.push_back({ llvm::WeakTrackingVH(call), alloca,
                        funcPtrType.Rare.get().FuncPtrReturnTypeName, funcPtrType.VariableName,
                        false, false, false, false, sourceFileName, currentLine, currentColumn });
                return;
            }
            if (auto* st = llvm::dyn_cast<llvm::StructType>(call->getType());
                st != nullptr && st->isOpaque())
            {
                opaqueReturnIndirectCalls_.push_back(
                    { llvm::WeakTrackingVH(call), funcPtrType.Rare.get().FuncPtrReturnTypeName });
                RecordOpaqueReturnCall(call, funcPtrType.Rare.get().FuncPtrReturnTypeName,
                                       funcPtrType.VariableName);
            }
        };
        auto markBorrowedPointerReturn = [&](llvm::Value* result, const TypeAndValue& returnType) {
            // T522: an interface result is a borrow too unless the signature says `move`.
            const bool fatResult = result != nullptr && GetFatPtrType() != nullptr
                && result->getType() == GetFatPtrType();
            if ((!returnType.Pointer && !fatResult) || returnType.IsMove) return;
            if (auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(result))
                call->setMetadata("cflat.borrowed-pointer-return", llvm::MDNode::get(*context, {}));
        };
        auto publishIndirectSretValue = [&](const TypeAndValue& retTV, llvm::Value* value) {
            if (IsCFlatSretValue(retTV.TypeName))
            {
                lastLoweredRetValue_ = value;
                nullConditionalTempResults_.push_back(value);
            }
            else
                lastCxxRetValue_ = value;
        };
        TypeAndValue cxxRecipeRet;
        std::vector<TypeAndValue> cxxRecipeParams;
        UnpackFuncPtrSignature(funcPtrType, cxxRecipeRet, cxxRecipeParams);
        if (std::string resolved = ResolveTypeAlias(cxxRecipeRet.TypeName);
            resolved.find('*') == std::string::npos)
            cxxRecipeRet.TypeName = std::move(resolved);
        const AbiRecipe cxxIndirectRecipe = ComputeCxxReturnAbiRecipe(
            cxxRecipeRet, cxxRecipeParams);
        std::optional<AbiRecipe> variadicCallRecipe;
        if (funcPtrType.FuncPtrVariadic && argNVs != nullptr
            && args.size() > funcPtrType.Rare.get().FuncPtrParams.size()
            && argNVs->size() > funcPtrType.Rare.get().FuncPtrParams.size())
        {
            size_t firstCxxAggregate = static_cast<size_t>(-1);
            std::string aggregateName;
            for (size_t i = funcPtrType.Rare.get().FuncPtrParams.size(); i < argNVs->size(); ++i)
            {
                aggregateName = AggregateVariadicArgumentType((*argNVs)[i]);
                if (!aggregateName.empty() && IsCxxRecord(aggregateName))
                {
                    firstCxxAggregate = i;
                    break;
                }
            }
            if (firstCxxAggregate != static_cast<size_t>(-1))
            {
                cflat_cinterop::RawAbi callAbi;
                std::string requestError;
                if (RequestCxxVariadicCallAbi(funcPtrType, *argNVs, callAbi, requestError))
                {
                    std::vector<TypeAndValue> callParams = cxxRecipeParams;
                    for (size_t i = funcPtrType.Rare.get().FuncPtrParams.size(); i < argNVs->size(); ++i)
                    {
                        TypeAndValue type = (*argNVs)[i].TypeAndValue;
                        if (type.TypeName.empty() && (*argNVs)[i].Primary != nullptr)
                        {
                            llvm::Type* valueType = (*argNVs)[i].Primary->getType();
                            if (valueType->isIntegerTy(1)) type.TypeName = "bool";
                            else if (auto* integer = llvm::dyn_cast<llvm::IntegerType>(valueType))
                            {
                                const unsigned width = integer->getBitWidth();
                                type.TypeName = width <= 32 ? "int" : width <= 64 ? "i64" : "i128";
                            }
                            else if (valueType->isFloatTy()) type.TypeName = "float";
                            else if (valueType->isDoubleTy()) type.TypeName = "double";
                            else if (auto* record = llvm::dyn_cast<llvm::StructType>(valueType))
                                type.TypeName = record->getName().str();
                        }
                        callParams.push_back(std::move(type));
                    }
                    std::string mismatch;
                    CxxAbiPlanScope abiPlan(*this, &callAbi, &mismatch);
                    AbiRecipe recipe;
                    if (BuildAbiRecipeFromClangPlan(
                            funcPtrType.VariableName, callAbi, cxxRecipeRet, callParams, recipe))
                        variadicCallRecipe = std::move(recipe);
                }
                if (!variadicCallRecipe.has_value())
                {
                    const NamedVariable& arg = (*argNVs)[firstCxxAggregate];
                    if (arg.SourceExpressionContext != nullptr
                        && arg.SourceExpressionContext->getStart() != nullptr)
                    {
                        auto* start = arg.SourceExpressionContext->getStart();
                        SetSourceLocation(start->getLine(), start->getCharPositionInLine());
                    }
                    else if (arg.IdentifierLine > 0)
                        SetSourceLocation(static_cast<size_t>(arg.IdentifierLine),
                                          static_cast<size_t>(arg.IdentifierColumn));
                    const std::string functionName = funcPtrType.VariableName.empty()
                        ? "function value" : funcPtrType.VariableName;
                    LogError(std::format(
                        "cannot pass aggregate value of type '{}' to the variadic '...' slot of C "
                        "function pointer '{}'; pass a pointer or a scalar instead",
                        DisplayCxxClassName(aggregateName), functionName));
                    return nullptr;
                }
            }
        }
        // cConvention: this call goes through a thin pointer lowered with clang's recipe.
        auto materializeCxxIndirectArgs = [&](const std::vector<TypeAndValue::FuncPtrParam>& params,
                                              std::vector<llvm::Value*>& prepared, bool cConvention) {
            if (cxxIndirectRecipe.paramSlots.size() < params.size()) return;
            for (size_t i = 0; i < params.size(); ++i)
            {
                const auto& slot = cxxIndirectRecipe.paramSlots[i];
                if (slot.kind != AbiSlot::ByVal) continue;
                if (argNVs == nullptr || i >= argNVs->size())
                {
                    LogError(std::format(
                        "cannot pass C++ class '{}' through a function value: the argument must "
                        "have addressable storage so its copy or move constructor can run",
                        DisplayCxxClassName(params[i].TypeName)));
                    continue;
                }
                const auto& argument = (*argNVs)[i];
                llvm::Value* sourceStorage = argument.Storage;
                llvm::AllocaInst* readySlot = argument.RarePtrs.get().CxxEarlyCopySlot;
                // A lowered holder prvalue already lives in its sret slot; pass that slot as the
                // by-value parameter instead of moving it through a second temporary.
                if (sourceStorage == nullptr && argument.Primary != nullptr
                    && !IsForeignNontrivialCxxClass(params[i].TypeName)
                    && HasForeignNontrivialCxxField(params[i].TypeName))
                    if (auto* resultSlot = LoweredSretTempOf(argument.Primary, slot.structTy))
                    {
                        sourceStorage = resultSlot;
                        readySlot = resultSlot;
                    }
                if (sourceStorage == nullptr)
                {
                    LogError(std::format(
                        "cannot pass C++ class '{}' through a function value: the argument must "
                        "have addressable storage so its copy or move constructor can run",
                        DisplayCxxClassName(params[i].TypeName)));
                    continue;
                }
                // Under clang's convention a prvalue temp IS the parameter: the callee destroys it.
                if (cConvention && IsRegisterPassedCxxClass(params[i].TypeName)
                    && llvm::isa<llvm::AllocaInst>(sourceStorage)
                    && llvm::cast<llvm::AllocaInst>(sourceStorage)->getAllocatedType() == slot.structTy
                    && std::any_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                        [&](const PendingOwnedStructTemp& t) { return t.Alloca == sourceStorage; }))
                {
                    ReleaseOwnedStructTempInPlace(sourceStorage);
                    if (prepared.size() < params.size()) prepared.resize(params.size(), nullptr);
                    prepared[i] = sourceStorage;
                    continue;
                }
                // TERNARY3: an argument copied at its position (before later arguments) is the parameter.
                if (auto* early = readySlot; early != nullptr
                    && sourceStorage == early && early->getAllocatedType() == slot.structTy)
                {
                    if ((!IsForeignNontrivialCxxClass(params[i].TypeName)
                            && HasForeignNontrivialCxxField(params[i].TypeName))
                        || IsCxxParamDestroyedInCallee(params[i].TypeName))
                        UnregisterOwnedStructTemp(early);
                    if (prepared.size() < params.size()) prepared.resize(params.size(), nullptr);
                    prepared[i] = early;
                    continue;
                }
                auto* temp = AllocaAtEntry(slot.structTy, nullptr, "cxx.indirect.argtemp", slot.align);
                const bool useMove = params[i].IsMove
                    || (IsForeignNontrivialCxxClass(params[i].TypeName)
                        && OwningSinkConsumesConcrete(FuncPtrParamAsTypeAndValue(params[i], i)))
                    || argument.IsExplicitMove
                    || argument.CxxParamLastUse || argument.IsRvalue;
                if (!EmitCxxByValueParamConstruct(params[i].TypeName, temp,
                                                   sourceStorage, useMove,
                                                   "into a by-value function parameter",
                                                   CxxConstReceiverKind(argument) != 0))
                    continue;
                if (argument.IsExplicitMove
                    && IsCxxUniquePtrPointee(CxxUniquePtrPointee(params[i].TypeName))
                    && !argument.IsElementAccess
                    && argument.FieldName.empty())
                {
                    auto* sourceType = GetType(TypeAndValue{ .TypeName = params[i].TypeName });
                    builder->CreateStore(llvm::Constant::getNullValue(sourceType),
                                         sourceStorage);
                }
                const bool cflatHolder = !IsForeignNontrivialCxxClass(params[i].TypeName)
                    && HasForeignNontrivialCxxField(params[i].TypeName);
                if (!cflatHolder && !IsCxxParamDestroyedInCallee(params[i].TypeName))
                    RegisterOwnedStructTemp(temp, params[i].TypeName);
                if (argument.CxxParamLastUse
                    && !HasForeignNontrivialCxxField(params[i].TypeName)
                    && !argument.IsElementAccess
                    && argument.FieldName.empty())
                {
                    const std::string sourceName = argument.CallerName.empty()
                        ? argument.TypeAndValue.VariableName : argument.CallerName.get();
                    MarkVariableMoved(sourceName);
                }
                if (prepared.size() < params.size()) prepared.resize(params.size(), nullptr);
                prepared[i] = temp;
            }
        };

        // Thin `function<T>`: a bare C function pointer. Direct call, no env, exact C signature.
        if (funcPtrType.IsThinFnPtr())
        {
            TypeAndValue retTV;
            retTV.TypeName = cxxRecipeRet.TypeName;
            if (funcPtrType.Rare.engaged() || retTV.Rare.engaged())
                retTV.Rare.mut().FuncPtrReturnAliasSpelling = funcPtrType.Rare.get().FuncPtrReturnAliasSpelling;
            retTV.FuncPtrReturnHasStrippedInnerDimensions =
                funcPtrType.FuncPtrReturnHasStrippedInnerDimensions;
            retTV.Pointer  = funcPtrType.FuncPtrReturnPointer;
            retTV.IsMove   = funcPtrType.FuncPtrReturnOwned;
            retTV.IsAlias  = funcPtrType.FuncPtrReturnAlias;
            ApplyFuncPtrReturnConst(funcPtrType, retTV);
            auto cxxSret = prepareCxxSret(retTV);
            const bool cxxSretReturn = cxxSret.first != nullptr;
            const AbiRecipe& cxxSretRecipe = cxxIndirectRecipe;
            // Native aggregates or register-passed classes: the C ABI of the signature (AAPCS /
            // Win64 per target) for args AND return, as a C caller would. Shared: LowerAbiArgs.
            AbiRecipe thinCRecipe;
            const bool thinCAbi = ThinFnPtrUsesCAbi(cxxRecipeRet, cxxRecipeParams, thinCRecipe);
            std::vector<llvm::Type*> paramTypes;
            if (cxxSretReturn) paramTypes.push_back(cflat_llvm::PointerTo(cxxSret.first));
            for (size_t i = 0; i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
            {
                const auto& p = funcPtrType.Rare.get().FuncPtrParams[i];
                TypeAndValue pTV = FuncPtrParamAsTypeAndValue(p, i);
                // An alias closure param takes its caller slot by address, as the callee declares it.
                // The C ABI (thinCAbi) passes an in-place param by value, as a C caller does.
                paramTypes.push_back((ParameterIsAliasByPointer(pTV)
                    || (!thinCAbi && ParameterUsesInPlaceStorage(pTV))
                    || (!p.Pointer && (IsForeignNontrivialCxxClass(p.TypeName)
                        || HasForeignNontrivialCxxField(p.TypeName))))
                    ? cflat_llvm::PointerTo(GetType(pTV)) : GetType(pTV));
                if (ParameterCarriesRawArrayCount(pTV))
                    paramTypes.push_back(builder->getInt64Ty());
            }
            if (ReturnCarriesRawArrayCount(retTV))
                paramTypes.push_back(cflat_llvm::PointerTo(builder->getInt64Ty()));
            // Scalar variadic tails use default promotions; C++ aggregates use the call-site recipe
            // below to match Clang's target ABI.
            std::vector<llvm::Value*> variadicTail;
            if (funcPtrType.FuncPtrVariadic)
                for (size_t t = funcPtrType.Rare.get().FuncPtrParams.size(); t < args.size(); ++t)
                    variadicTail.push_back(PromoteVariadicArgument(args[t]));
            AbiRecipe variadicTailRecipe;
            std::vector<llvm::Value*> loweredVariadicTail;
            if (variadicCallRecipe.has_value())
            {
                const size_t fixedCount = funcPtrType.Rare.get().FuncPtrParams.size();
                variadicTailRecipe.fromClang = true;
                variadicTailRecipe.paramSlots.assign(
                    variadicCallRecipe->paramSlots.begin() + fixedCount,
                    variadicCallRecipe->paramSlots.end());
                LowerAbiArgs(variadicTailRecipe, variadicTail, nullptr, nullptr,
                             loweredVariadicTail);
            }
            auto* retTy   = cxxSretReturn ? builder->getVoidTy() : GetFunctionReturnABIType(retTV);
            std::vector<TypeAndValue> thinCallParams = cxxRecipeParams;
            // The return type is the lowered one; the parameter list is re-derived from the
            // lowered values at the call (raw array counts ride behind their argument).
            const bool variadicSig = funcPtrType.FuncPtrVariadic;
            auto* cFnTy   = thinCAbi
                ? BuildExternFunctionType(cxxRecipeRet, thinCallParams, variadicSig, thinCRecipe)
                : llvm::FunctionType::get(retTy, paramTypes, variadicSig);
            auto* fnPtr   = builder->CreateBitCast(funcPtr, cflat_llvm::PointerTo(cFnTy), "cfn_ptr");
            std::vector<llvm::Value*> abiArgs;
            unsigned variadicTailParamOffset = 0;
            std::vector<std::pair<unsigned, TypeAndValue>> extParams;
            // Under thinCAbi the thin recipe owns the return: cxxSret is only its destination.
            if (cxxSretReturn && !thinCAbi) abiArgs.push_back(cxxSret.second);
            std::vector<llvm::Value*> cxxIndirectArgs;
            materializeCxxIndirectArgs(funcPtrType.Rare.get().FuncPtrParams, cxxIndirectArgs, thinCAbi);
            size_t typeIndex = cxxSretReturn ? 1 : 0;
            for (size_t i = 0; i < args.size() && i < funcPtrType.Rare.get().FuncPtrParams.size(); i++)
            {
                auto* destTy = paramTypes[typeIndex++];
                if (i < cxxIndirectArgs.size() && cxxIndirectArgs[i] != nullptr)
                {
                    llvm::Value* prepared = cxxIndirectArgs[i];
                    TypeAndValue pTV = FuncPtrParamAsTypeAndValue(funcPtrType.Rare.get().FuncPtrParams[i], i);
                    // A slot clang passes in registers takes the object's value, not its address.
                    if (thinCAbi && i < thinCRecipe.paramSlots.size()
                        && thinCRecipe.paramSlots[i].kind != AbiSlot::ByVal
                        && thinCRecipe.paramSlots[i].kind != AbiSlot::Ignore)
                        prepared = builder->CreateLoad(GetType(pTV), prepared, "cxx.reg.arg");
                    abiArgs.push_back(prepared);
                    if (ParameterCarriesRawArrayCount(pTV))
                    {
                        llvm::Value* count = rawArrayCounts != nullptr && i < rawArrayCounts->size()
                            ? (*rawArrayCounts)[i] : nullptr;
                        if (count == nullptr && argNVs != nullptr && i < argNVs->size())
                            count = RawArrayCountArgument((*argNVs)[i]);
                        abiArgs.push_back(count != nullptr ? count : builder->getInt64(-1));
                        ++typeIndex;
                    }
                    continue;
                }
                auto* strTy  = llvm::StructType::getTypeByName(*context, "string");
                TypeAndValue pTV = FuncPtrParamAsTypeAndValue(
                    funcPtrType.Rare.get().FuncPtrParams[i], i);
                if (strTy && destTy == strTy && args[i]->getType()->isPointerTy())
                    args[i] = WrapStringLiteralAsString(args[i]);
                else if (!ParameterUsesInPlaceStorage(pTV))
                    args[i] = ConvertIntegerCallArgument(args[i], destTy,
                        IndirectArgIsUnsigned(argNVs, i),
                        SpellType(*this, TypeAndValue{ .TypeName = funcPtrType.Rare.get().FuncPtrParams[i].TypeName }),
                        std::format("parameter {} of a call through a function value", i + 1),
                        IndirectArgArithWidth(argNVs, i),
                        argNVs != nullptr && i < argNVs->size()
                            && IntegerLiteralFitsParameter((*argNVs)[i], ScalarArgumentReferent(
                                FuncPtrParamAsTypeAndValue(funcPtrType.Rare.get().FuncPtrParams[i], i))));
                if (ParameterUsesInPlaceStorage(pTV) && args[i] != nullptr
                    && args[i]->getType()->isStructTy())
                {
                    llvm::Value* sourceSlot = argNVs != nullptr && i < argNVs->size()
                        ? (*argNVs)[i].Storage : nullptr;
                    if (sourceSlot == nullptr && argNVs != nullptr && i < argNVs->size())
                        if (auto* load = llvm::dyn_cast<llvm::LoadInst>((*argNVs)[i].Primary))
                            sourceSlot = load->getPointerOperand();
                    const bool prvalueArgument = argNVs != nullptr && i < argNVs->size()
                        && ((*argNVs)[i].IsCFlatBraceInitTemp
                            || (*argNVs)[i].TernaryTempAlreadyRegistered
                            || ((*argNVs)[i].Primary != nullptr
                                && IsProducedTempValue((*argNVs)[i].Primary)));
                    if (prvalueArgument && sourceSlot != nullptr
                        && sourceSlot->getType()->isPointerTy())
                    {
                        const bool alreadyTracked = std::any_of(pendingOwnedStructTemps.begin(),
                            pendingOwnedStructTemps.end(), [&](const PendingOwnedStructTemp& temp) {
                                return temp.Alloca == sourceSlot;
                            });
                        if (auto* ctorLoad = llvm::dyn_cast_or_null<llvm::LoadInst>((*argNVs)[i].Primary))
                            MarkNativeCtorResultPassedInPlace(ctorLoad);
                        if (OwningSinkConsumesConcrete(pTV) && IsOwningValueType(pTV.TypeName))
                            ReleaseOwnedStructTempInPlace(sourceSlot);
                        else if (!alreadyTracked)
                            RegisterOwnedArgumentTemp(sourceSlot, pTV.TypeName, (*argNVs)[i].Primary);
                        args[i] = sourceSlot;
                    }
                    else
                    {
                        auto* slot = AllocaAtEntry(args[i]->getType(), nullptr, "inplace.fnarg");
                        RaiseAllocaAlignment(slot, GetEffectiveAlignmentForType(
                            pTV.TypeName, args[i]->getType()));
                        builder->CreateStore(args[i], slot);
                        args[i] = slot;
                        if (argNVs != nullptr && i < argNVs->size() && !OwningSinkConsumesConcrete(pTV))
                            RegisterBorrowedByValueArgTemp((*argNVs)[i], pTV);
                    }
                }
                // The C ABI passes the in-place value by value; the caller's slot (registered above)
                // is still destroyed by the caller after the call, as the callee only borrows it.
                if (thinCAbi && ParameterUsesInPlaceStorage(pTV) && args[i] != nullptr
                    && args[i]->getType()->isPointerTy())
                    args[i] = builder->CreateLoad(GetType(pTV), args[i], "inplace.byval");
                CheckIndirectCallArgShape(args[i], destTy, i, funcPtrType.Rare.get().FuncPtrParams[i].TypeName);
                abiArgs.push_back(args[i]);
                extParams.emplace_back((unsigned)(abiArgs.size() - 1), pTV);
                if (ParameterCarriesRawArrayCount(pTV))
                {
                    llvm::Value* count = rawArrayCounts != nullptr && i < rawArrayCounts->size()
                        ? (*rawArrayCounts)[i] : nullptr;
                    if (count == nullptr)
                        count = argNVs != nullptr && i < argNVs->size()
                            ? RawArrayCountArgument((*argNVs)[i]) : builder->getInt64(-1);
                    abiArgs.push_back(count);
                    typeIndex++;
                }
            }
            llvm::Value* rawReturnCountSlot = nullptr;
            if (ReturnCarriesRawArrayCount(retTV))
            {
                rawReturnCountSlot = CreateRawArrayReturnCountSlot();
                abiArgs.push_back(rawReturnCountSlot);
            }
            // The C-ABI branch below lowers its own list and appends the tail after the slots.
            if (!thinCAbi)
            {
                variadicTailParamOffset = static_cast<unsigned>(abiArgs.size());
                const auto& tail = variadicCallRecipe.has_value()
                    ? loweredVariadicTail : variadicTail;
                abiArgs.insert(abiArgs.end(), tail.begin(), tail.end());
            }
            lastCallReturnType = retTV;
            lastUniqueOwningCallResult = nullptr;
            llvm::Value* thinSretSlot = nullptr;
            if (thinCAbi)
            {
                // Conversions above ran on the natural types; now lower each slot (sret first).
                std::vector<llvm::Value*> loweredArgs;
                if (thinCRecipe.retSlot.kind == AbiSlot::SRetReturn)
                {
                    // A C++ result is built directly in its destination, never copied there.
                    thinSretSlot = cxxSretReturn ? cxxSret.second
                        : AllocaAtEntry(thinCRecipe.retSlot.structTy, nullptr, "thin.sret",
                                        thinCRecipe.retSlot.align);
                    loweredArgs.push_back(thinSretSlot);
                }
                // Each counted parameter's count stays with it: LowerAbiArgs places it after the
                // slots, and the return count slot goes last (both part of the C-ABI signature).
                std::vector<llvm::Value*> argsOnly;
                std::vector<llvm::Value*> countsOnly;
                size_t k = 0;
                for (size_t i = 0; i < cxxRecipeParams.size() && k < abiArgs.size(); ++i)
                {
                    argsOnly.push_back(abiArgs[k++]);
                    llvm::Value* count = nullptr;
                    if (ParameterCarriesRawArrayCount(cxxRecipeParams[i]) && k < abiArgs.size())
                        count = abiArgs[k++];
                    countsOnly.push_back(count);
                }
                // A prepared C++ indirect temp is passed by its own address, not stored into a new slot.
                std::vector<llvm::Value*> indirectAddrs(cxxRecipeParams.size(), nullptr);
                for (size_t i = 0; i < indirectAddrs.size() && i < cxxIndirectArgs.size(); ++i)
                    indirectAddrs[i] = cxxIndirectArgs[i];
                LowerAbiArgs(thinCRecipe, argsOnly, &indirectAddrs, &countsOnly, loweredArgs);
                if (thinCRecipe.retCountParam)
                    loweredArgs.push_back(rawReturnCountSlot);
                else
                    rawReturnCountSlot = nullptr;
                // Only the declared slots type the function; the variadic tail follows them.
                std::vector<llvm::Type*> loweredTys;
                loweredTys.reserve(loweredArgs.size());
                for (auto* v : loweredArgs) loweredTys.push_back(v->getType());
                variadicTailParamOffset = static_cast<unsigned>(loweredArgs.size());
                const auto& tail = variadicCallRecipe.has_value()
                    ? loweredVariadicTail : variadicTail;
                loweredArgs.insert(loweredArgs.end(), tail.begin(), tail.end());
                cFnTy = llvm::FunctionType::get(cFnTy->getReturnType(), loweredTys, variadicSig);
                abiArgs = std::move(loweredArgs);
            }
            PreserveRetainedJoinArmTempsBeforeCall(ownershipTarget, abiArgs);
            auto* result = CreateCallOrInvoke(cFnTy, fnPtr, abiArgs, /*mayUnwind=*/true);
            markBorrowedPointerReturn(result, retTV);
            // thin function<> = bare C pointer: the callee may be clang -O2 C code (see the helper).
            if (auto* callBase = llvm::dyn_cast_or_null<llvm::CallBase>(result))
            {
                if (variadicCallRecipe.has_value())
                    ApplyAbiCallAttributes(callBase, variadicTailRecipe,
                                           variadicTailParamOffset, false);
                if (thinCAbi)
                {
                    ApplyAbiCallAttributes(callBase, thinCRecipe);
                    // C callers extend narrow integer arguments (AAPCS / Darwin): the DECLARED
                    // parameter type decides signext/zeroext, at each lowered Direct index.
                    std::vector<std::pair<unsigned, TypeAndValue>> loweredExt;
                    unsigned lowIdx = thinSretSlot != nullptr ? 1u : 0u;
                    for (size_t i = 0; i < thinCRecipe.paramSlots.size() && i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
                    {
                        const AbiSlot& s = thinCRecipe.paramSlots[i];
                        if (s.kind == AbiSlot::Direct)
                        {
                            TypeAndValue declared;
                            declared.TypeName = funcPtrType.Rare.get().FuncPtrParams[i].TypeName;
                            declared.Pointer = funcPtrType.Rare.get().FuncPtrParams[i].Pointer;
                            loweredExt.emplace_back(lowIdx, declared);
                        }
                        lowIdx += SlotLLVMParamCount(s);
                    }
                    ApplyNarrowIntExtCallAttrs(callBase, loweredExt, &retTV);
                }
                else
                {
                    // No C-ABI thunk is guaranteed here; keep only the natural parameter attrs.
                    ApplyNarrowIntExtCallAttrs(callBase, extParams, nullptr);
                }
            }
            // No body to prove the callee borrows: keep `?:` / `??` arm temps it may retain.
            DropRetainedJoinArmPtrTemps(result, ownershipTarget);
            // A C-ABI call already carries its own thinCRecipe attributes; the C++ recipe would
            // put byval/align on slots that are register-passed here.
            if (cxxSretRecipe.hasLowering && !thinCAbi)
                ApplyAbiCallAttributes(result, cxxSretRecipe);
            llvm::Value* value = nullptr;
            const bool thinRegisterReturn = thinCAbi && thinSretSlot == nullptr;
            if (cxxSretReturn)
            {
                // An empty result has no register: the destination object holds no bytes.
                if (thinRegisterReturn && thinCRecipe.retSlot.kind != AbiSlot::Ignore)
                    builder->CreateStore(DecodeAbiRegisterReturn(thinCRecipe, result), cxxSret.second);
                value = builder->CreateLoad(cxxSret.first, cxxSret.second);
            }
            else if (thinCAbi && thinSretSlot != nullptr)
                value = builder->CreateLoad(thinCRecipe.retSlot.structTy, thinSretSlot);
            else if (thinCAbi)
                value = retTy->isVoidTy() ? nullptr : DecodeAbiRegisterReturn(thinCRecipe, result);
            else
                value = retTy->isVoidTy() ? nullptr : result;
            if (cxxSretReturn) publishIndirectSretValue(retTV, value);
            recordOpaqueReturn(result, cxxSretReturn ? cxxSret.second : nullptr);
            RegisterRawArrayCallResult(value, rawReturnCountSlot,
                                       retTV.AllocAlignValue, retTV.IsArrayView, retTV.IsMove,
                                       retTV.PointerDepth > 1 && !retTV.IsArrayView);
            return value;
        }

        // Extract fn ptr (field 0) and env ptr (field 1) from the closure fat struct.
        auto* fnPtrI8 = builder->CreateExtractValue(funcPtr, {0u}, "fn_i8");
        auto* envPtr  = builder->CreateExtractValue(funcPtr, {1u}, "env_ptr");

        fnPtrI8 = CheckedClosureCode(fnPtrI8, funcPtrType);
        // Strip the OWNED tag (low bit) off the env - an owning heap env carries the tag (lambda
        // Option A) but the invoker expects a clean pointer. Borrowed/null env is unchanged.
        {
            auto* envInt = builder->CreatePtrToInt(envPtr, builder->getInt64Ty());
            auto* masked = builder->CreateAnd(envInt, builder->getInt64(~(uint64_t)1));
            envPtr = builder->CreateIntToPtr(masked, i8PtrTy, "env_untagged");
        }

        // Build invoker function type: (user_params..., i8* env) -> RetType (env-last ABI).
        std::vector<llvm::Type*> paramTypes;
        for (size_t i = 0; i < funcPtrType.Rare.get().FuncPtrParams.size(); ++i)
        {
            const auto& p = funcPtrType.Rare.get().FuncPtrParams[i];
            TypeAndValue pTV = FuncPtrParamAsTypeAndValue(p, i);
            const bool byAddress = ParameterIsAliasByPointer(pTV)
                || ParameterUsesInPlaceStorage(pTV)
                || (!p.Pointer && (IsForeignNontrivialCxxClass(p.TypeName)
                    || HasForeignNontrivialCxxField(p.TypeName)));
            paramTypes.push_back(byAddress
                ? cflat_llvm::PointerTo(GetType(pTV)) : GetType(pTV));
            if (ParameterCarriesRawArrayCount(pTV))
                paramTypes.push_back(builder->getInt64Ty());
        }
        paramTypes.push_back(i8PtrTy); // env (trailing)
        TypeAndValue retTV;
        retTV.TypeName = cxxRecipeRet.TypeName;
        if (funcPtrType.Rare.engaged() || retTV.Rare.engaged())
            retTV.Rare.mut().FuncPtrReturnAliasSpelling = funcPtrType.Rare.get().FuncPtrReturnAliasSpelling;
        retTV.FuncPtrReturnHasStrippedInnerDimensions =
            funcPtrType.FuncPtrReturnHasStrippedInnerDimensions;
        retTV.Pointer  = funcPtrType.FuncPtrReturnPointer;
        retTV.IsMove   = funcPtrType.FuncPtrReturnOwned;
        retTV.IsAlias  = funcPtrType.FuncPtrReturnAlias;
        ApplyFuncPtrReturnConst(funcPtrType, retTV);
        auto cxxSret = prepareCxxSret(retTV);
        const bool cxxSretReturn = cxxSret.first != nullptr;
        const AbiRecipe& cxxSretRecipe = cxxIndirectRecipe;
        if (cxxSretReturn) paramTypes.insert(paramTypes.begin(),
            cflat_llvm::PointerTo(cxxSret.first));
        if (ReturnCarriesRawArrayCount(retTV))
            paramTypes.push_back(cflat_llvm::PointerTo(builder->getInt64Ty()));
        auto* retTy     = cxxSretReturn ? builder->getVoidTy() : GetFunctionReturnABIType(retTV);
        auto* invokerTy = llvm::FunctionType::get(retTy, paramTypes, false);
        auto* fnPtr     = builder->CreateBitCast(fnPtrI8, cflat_llvm::PointerTo(invokerTy), "fn_ptr");

        // Upconvert user args to match declared param types (the trailing slot is env, skip it).
        // String literals arrive as i8* - wrap them into %string{ptr,len} when the
        // param expects a string value type.
        std::vector<llvm::Value*> userArgs;
        std::vector<llvm::Value*> cxxIndirectArgs;
        materializeCxxIndirectArgs(funcPtrType.Rare.get().FuncPtrParams, cxxIndirectArgs, false);
        size_t typeIndex = cxxSretReturn ? 1 : 0;
        for (size_t i = 0; i < args.size() && i < funcPtrType.Rare.get().FuncPtrParams.size(); i++)
        {
            auto* destTy = paramTypes[typeIndex++];
            if (i < cxxIndirectArgs.size() && cxxIndirectArgs[i] != nullptr)
            {
                userArgs.push_back(cxxIndirectArgs[i]);
                TypeAndValue pTV = FuncPtrParamAsTypeAndValue(funcPtrType.Rare.get().FuncPtrParams[i], i);
                if (ParameterCarriesRawArrayCount(pTV))
                {
                    llvm::Value* count = rawArrayCounts != nullptr && i < rawArrayCounts->size()
                        ? (*rawArrayCounts)[i] : nullptr;
                    if (count == nullptr && argNVs != nullptr && i < argNVs->size())
                        count = RawArrayCountArgument((*argNVs)[i]);
                    userArgs.push_back(count != nullptr ? count : builder->getInt64(-1));
                    ++typeIndex;
                }
                continue;
            }
            auto* strTy  = llvm::StructType::getTypeByName(*context, "string");
            TypeAndValue pTV = FuncPtrParamAsTypeAndValue(
                funcPtrType.Rare.get().FuncPtrParams[i], i);
            if (strTy && destTy == strTy && args[i]->getType()->isPointerTy())
                args[i] = WrapStringLiteralAsString(args[i]);
            else if (!ParameterUsesInPlaceStorage(pTV))
                args[i] = ConvertIntegerCallArgument(args[i], destTy,
                        IndirectArgIsUnsigned(argNVs, i),
                        SpellType(*this, TypeAndValue{ .TypeName = funcPtrType.Rare.get().FuncPtrParams[i].TypeName }),
                        std::format("parameter {} of a call through a function value", i + 1),
                        IndirectArgArithWidth(argNVs, i),
                        argNVs != nullptr && i < argNVs->size()
                            && IntegerLiteralFitsParameter((*argNVs)[i], ScalarArgumentReferent(
                                FuncPtrParamAsTypeAndValue(funcPtrType.Rare.get().FuncPtrParams[i], i))));
            if (ParameterUsesInPlaceStorage(pTV) && args[i] != nullptr
                && args[i]->getType()->isStructTy())
            {
                llvm::Value* sourceSlot = argNVs != nullptr && i < argNVs->size()
                    ? (*argNVs)[i].Storage : nullptr;
                if (sourceSlot == nullptr && argNVs != nullptr && i < argNVs->size())
                    if (auto* load = llvm::dyn_cast<llvm::LoadInst>((*argNVs)[i].Primary))
                        sourceSlot = load->getPointerOperand();
                const bool prvalueArgument = argNVs != nullptr && i < argNVs->size()
                    && ((*argNVs)[i].IsCFlatBraceInitTemp
                        || (*argNVs)[i].TernaryTempAlreadyRegistered
                        || ((*argNVs)[i].Primary != nullptr
                            && IsProducedTempValue((*argNVs)[i].Primary)));
                if (prvalueArgument && sourceSlot != nullptr
                    && sourceSlot->getType()->isPointerTy())
                {
                    const bool alreadyTracked = std::any_of(pendingOwnedStructTemps.begin(),
                        pendingOwnedStructTemps.end(), [&](const PendingOwnedStructTemp& temp) {
                            return temp.Alloca == sourceSlot;
                        });
                    if (auto* ctorLoad = llvm::dyn_cast_or_null<llvm::LoadInst>((*argNVs)[i].Primary))
                        MarkNativeCtorResultPassedInPlace(ctorLoad);
                    if (OwningSinkConsumesConcrete(pTV) && IsOwningValueType(pTV.TypeName))
                        ReleaseOwnedStructTempInPlace(sourceSlot);
                    else if (!alreadyTracked)
                        RegisterOwnedArgumentTemp(sourceSlot, pTV.TypeName, (*argNVs)[i].Primary);
                    args[i] = sourceSlot;
                }
                else
                {
                    auto* slot = AllocaAtEntry(args[i]->getType(), nullptr, "inplace.fnarg");
                    RaiseAllocaAlignment(slot, GetEffectiveAlignmentForType(
                        pTV.TypeName, args[i]->getType()));
                    builder->CreateStore(args[i], slot);
                    args[i] = slot;
                    if (argNVs != nullptr && i < argNVs->size() && !OwningSinkConsumesConcrete(pTV))
                        RegisterBorrowedByValueArgTemp((*argNVs)[i], pTV);
                }
            }
            CheckIndirectCallArgShape(args[i], destTy, i, funcPtrType.Rare.get().FuncPtrParams[i].TypeName);
            userArgs.push_back(args[i]);
            if (ParameterCarriesRawArrayCount(pTV))
            {
                llvm::Value* count = rawArrayCounts != nullptr && i < rawArrayCounts->size()
                    ? (*rawArrayCounts)[i] : nullptr;
                if (count == nullptr)
                    count = argNVs != nullptr && i < argNVs->size()
                        ? RawArrayCountArgument((*argNVs)[i]) : builder->getInt64(-1);
                userArgs.push_back(count);
                typeIndex++;
            }
        }

        // Append env to call args (env-last)
        std::vector<llvm::Value*> fullArgs(userArgs.begin(), userArgs.end());
        if (cxxSretReturn) fullArgs.insert(fullArgs.begin(), cxxSret.second);
        fullArgs.push_back(envPtr);

        llvm::Value* rawReturnCountSlot = nullptr;
        if (ReturnCarriesRawArrayCount(retTV))
        {
            rawReturnCountSlot = CreateRawArrayReturnCountSlot();
            fullArgs.push_back(rawReturnCountSlot);
        }

        lastCallReturnType = retTV;
        lastUniqueOwningCallResult = nullptr;
        PreserveRetainedJoinArmTempsBeforeCall(ownershipTarget, fullArgs);
        auto* result = CreateCallOrInvoke(invokerTy, fnPtr, fullArgs, /*mayUnwind=*/true);
        markBorrowedPointerReturn(result, retTV);
        DropRetainedJoinArmPtrTemps(result, ownershipTarget);
        if (cxxSretRecipe.hasLowering)
            ApplyAbiCallAttributes(result, cxxSretRecipe);
        llvm::Value* value = cxxSretReturn
            ? static_cast<llvm::Value*>(builder->CreateLoad(cxxSret.first, cxxSret.second))
            : (retTy->isVoidTy() ? nullptr : result);
        if (cxxSretReturn) publishIndirectSretValue(retTV, value);
        recordOpaqueReturn(result, cxxSretReturn ? cxxSret.second : nullptr);
        RegisterRawArrayCallResult(value, rawReturnCountSlot,
                                   retTV.AllocAlignValue, retTV.IsArrayView, retTV.IsMove,
                                   retTV.PointerDepth > 1 && !retTV.IsArrayView);
        return value;
    }

llvm::SwitchInst* LLVMBackend::CreateSwitchInst(llvm::Value* cond, llvm::BasicBlock* defaultBlock, unsigned numCases)
{
        if (!cond->getType()->isIntegerTy())
            LogErrorMessage("switch expression must be an integer type");
        return builder->CreateSwitch(cond, defaultBlock, numCases);
    }

std::string LLVMBackend::SpellIntegerType(llvm::Type* t, bool isUnsigned)
{
        unsigned bits = t->isIntegerTy() ? llvm::cast<llvm::IntegerType>(t)->getBitWidth() : 0;
        if (bits == 1) return "bool";
        return std::format("{}{}", isUnsigned ? "u" : "i", bits);
    }

llvm::APInt LLVMBackend::WidenCaseValue(llvm::ConstantInt* val, bool labelIsUnsigned, llvm::Type* switchType)
{
        // Common signed domain one bit wider than both the label and the operand (at least 65):
        // holds every signed and unsigned value of either width exactly, i128 / u128 included.
        const llvm::APInt& raw = val->getValue();
        unsigned domainBits = std::max(65u, raw.getBitWidth() + 1);
        if (auto* intTy = llvm::dyn_cast_or_null<llvm::IntegerType>(switchType))
            domainBits = std::max(domainBits, intTy->getBitWidth() + 1);
        return labelIsUnsigned ? raw.zext(domainBits) : raw.sext(domainBits);
    }

bool LLVMBackend::CaseValueFits(const llvm::APInt& wide, bool labelIsUnsigned, llvm::Type* switchType, bool switchIsUnsigned)
{
        unsigned destBits = llvm::cast<llvm::IntegerType>(switchType)->getBitWidth();
        // An unsigned label is a bit pattern: it fits when its bits fit the operand width, on a
        // signed operand too (C: 0xFFFFFFFF converts to int -1). A negative label needs a signed operand.
        if (labelIsUnsigned || switchIsUnsigned)
            return !wide.isNegative() && wide.getActiveBits() <= destBits;
        return wide.sge(llvm::APInt::getSignedMinValue(destBits).sext(wide.getBitWidth()))
            && wide.sle(llvm::APInt::getSignedMaxValue(destBits).sext(wide.getBitWidth()));
    }

llvm::ConstantInt* LLVMBackend::CoerceCaseValue(llvm::ConstantInt* val, llvm::Type* switchType, bool labelIsUnsigned)
{
        // Convert through the widened value so a narrow signed label (-129 folds to i16) is
        // sign-extended, not zero-extended, into the switch operand's width.
        auto* destTy = llvm::cast<llvm::IntegerType>(switchType);
        llvm::APInt wide = WidenCaseValue(val, labelIsUnsigned, destTy);
        return llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(destTy, wide.trunc(destTy->getBitWidth())));
    }

llvm::Function* LLVMBackend::GetOrDeclareStrcmp()
{
        if (auto* fn = module->getFunction("strcmp"))
            return fn;
        auto* i32Ty = builder->getInt32Ty();
        auto* ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* fnTy = llvm::FunctionType::get(i32Ty, { ptrTy, ptrTy }, false);
        return llvm::Function::Create(fnTy, llvm::Function::ExternalLinkage, "strcmp", module.get());
    }

std::vector<std::string> LLVMBackend::VisibleOperatorFunctionKeys(
        const std::string& operatorName, const std::string& sourceTypeName) const
{
        std::vector<std::string> keys;
        std::set<std::string> seen;
        auto add = [&](const std::string& key) {
            auto it = functionTable.find(key);
            if (it != functionTable.end() && !it->second.empty() && seen.insert(key).second)
                keys.push_back(key);
        };
        std::string ordinaryKey = operatorName;
        for (std::string scope = currentNamespace_; !scope.empty();)
        {
            const std::string key = scope + "." + operatorName;
            const auto it = functionTable.find(key);
            if (it != functionTable.end() && !it->second.empty())
            {
                ordinaryKey = key;
                break;
            }
            const size_t dot = scope.rfind('.');
            if (dot == std::string::npos) break;
            scope.resize(dot);
        }
        if (ordinaryKey == operatorName)
            add(ordinaryKey);
        const std::string resolvedSourceType = ResolveTypeAlias(sourceTypeName);
        // The namespace dot sits before any generic arguments (`N.B<M.X>`, mangled `N.B$M.X`, is in N).
        const size_t dot = resolvedSourceType.substr(0, resolvedSourceType.find_first_of("<$")).rfind('.');
        add(dot == std::string::npos
            ? operatorName
            : resolvedSourceType.substr(0, dot) + "." + operatorName);
        if (ordinaryKey != operatorName)
            add(ordinaryKey);
        return keys;
}

std::vector<LLVMBackend::FunctionSymbol> LLVMBackend::VisibleOperatorCandidates(
        const std::string& operatorName, const std::string& sourceTypeName) const
{
        std::vector<FunctionSymbol> candidates;
        std::set<std::string> seen;
        for (const auto& key : VisibleOperatorFunctionKeys(operatorName, sourceTypeName))
            for (const auto& candidate : functionTable.at(key))
                if (seen.insert(candidate.UniqueName).second)
                    candidates.push_back(candidate);
        return candidates;
}

bool LLVMBackend::HasOperatorBoolForType(llvm::Type* type) const
{
        return !OperatorBoolFunctionNameForType(type).empty();
}

std::string LLVMBackend::OperatorBoolFunctionNameForType(llvm::Type* type) const
{
        auto* st = llvm::dyn_cast_or_null<llvm::StructType>(type);
        if (st == nullptr || st->isLiteral() || !st->hasName()) return {};
        if (IsCxxRecord(st->getName().str()))
            const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(st->getName().str(),
                                                                     "operator bool");

        const std::string typeName = st->getName().str();
        auto matches = [&](const std::string& name, bool allowCxxReceiver) {
            auto it = functionTable.find(name);
            if (it == functionTable.end()) return false;
            for (const auto& candidate : it->second)
                if (candidate.Parameters.size() == 1
                    && candidate.Parameters[0].TypeName == typeName
                    && (!candidate.Parameters[0].Pointer
                        || (allowCxxReceiver && IsCxxRecord(typeName))))
                    return true;
            return false;
        };
        if (matches("operator bool", true)) return "operator bool";
        std::string memberName = typeName + ".operator bool";
        if (matches(memberName, true)) return memberName;
        for (const auto& candidate : VisibleOperatorCandidates("operator bool", typeName))
            if (candidate.Parameters.size() == 1
                && candidate.Parameters[0].TypeName == typeName
                && !candidate.Parameters[0].Pointer
                && !candidate.IsCxx && !candidate.IsMethod)
                return "operator bool";
        return {};
}

bool LLVMBackend::HasLValueQualifiedOperatorBool(llvm::StructType* type) const
{
        if (type == nullptr || type->isLiteral() || !type->hasName()) return false;
        const std::string name = OperatorBoolFunctionNameForType(type);
        if (name.empty()) return false;
        const auto it = functionTable.find(name);
        if (it == functionTable.end()) return false;
        for (const auto& candidate : it->second)
            if (candidate.IsMethod && !candidate.Parameters.empty()
                && candidate.Parameters[0].TypeName == type->getName().str()
                && candidate.CxxRefQualifier == cflat_cinterop::CxxRefQualifierLValue)
                return true;
        return false;
}

bool LLVMBackend::HasOnlyLValueQualifiedConversions(llvm::StructType* type) const
{
        if (type == nullptr || type->isLiteral() || !type->hasName()) return false;
        // Own conversions and every base's: the class's C++ record entry lists them with ref-qualifiers.
        bool any = false;
        std::vector<std::string> pending{ type->getName().str() };
        for (size_t i = 0; i < pending.size(); ++i)
        {
            const auto record = cxxRecordEntries_.find(pending[i]);
            if (record == cxxRecordEntries_.end()) continue;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion) continue;
                // A const (non-volatile) & conversion binds an xvalue. A deleted & one counts too:
                // an xvalue never reaches it, so the &-qualified refusal is the error.
                if (member.refQualifier != cflat_cinterop::CxxRefQualifierLValue
                    || (member.isConst && !member.isVolatile)) return false;
                any = true;
            }
            for (const auto& base : record->second.bases) pending.push_back(base.name);
        }
        return any;
}

/*
 * A C++ class value that was loaded from an object's storage: returns that storage, else null.
 * A conversion (`operator bool`, `operator int`) must run on the object itself - a self-pointer
 * or mutating one sees the wrong object on a bitwise copy. A prvalue reaches here loaded from
 * its own temporary, so the temporary is the receiver and keeps its single destruction.
 */
llvm::Value* LLVMBackend::StorageOfLoadedCxxObject(llvm::Value* value) const
{
        auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
            value != nullptr ? value->getType() : nullptr);
        if (st == nullptr || st->isLiteral() || !st->hasName() || !IsCxxRecord(st->getName().str()))
            return nullptr;
        auto plainLoad = [&](llvm::Value* v) -> llvm::LoadInst* {
            auto* l = llvm::dyn_cast<llvm::LoadInst>(v);
            return (l != nullptr && !l->isVolatile() && l->getType() == st) ? l : nullptr;
        };
        // `c ? a : b` (nested too) joins loads of the same class; the receiver is the joined
        // storage. Check the whole tree first so a partial match inserts nothing.
        std::function<bool(llvm::Value*, int)> joinable = [&](llvm::Value* v, int depth) {
            if (plainLoad(v) != nullptr) return true;
            if (depth == 0) return false;
            if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(v))
                return joinable(sel->getTrueValue(), depth - 1) && joinable(sel->getFalseValue(), depth - 1);
            auto* phi = llvm::dyn_cast<llvm::PHINode>(v);
            if (phi == nullptr || phi->getNumIncomingValues() < 2) return false;
            for (llvm::Value* in : phi->incoming_values())
                if (!joinable(in, depth - 1)) return false;
            return true;
        };
        std::function<llvm::Value*(llvm::Value*)> join = [&](llvm::Value* v) -> llvm::Value* {
            if (auto* load = plainLoad(v)) return load->getPointerOperand();
            if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(v))
            {
                llvm::Value* t = join(sel->getTrueValue());
                llvm::Value* f = join(sel->getFalseValue());
                return llvm::SelectInst::Create(sel->getCondition(), t, f, "cxx_recv", sel->getIterator());
            }
            auto* phi = llvm::cast<llvm::PHINode>(v);
            std::vector<llvm::Value*> ins;
            for (llvm::Value* in : phi->incoming_values()) ins.push_back(join(in));
            auto* p = llvm::PHINode::Create(ins[0]->getType(), (unsigned)ins.size(), "cxx_recv",
                                            phi->getIterator());
            for (unsigned i = 0; i < ins.size(); ++i) p->addIncoming(ins[i], phi->getIncomingBlock(i));
            return p;
        };
        constexpr int kMaxJoinDepth = 8;
        return joinable(value, kMaxJoinDepth) ? join(value) : nullptr;
    }

llvm::Value* LLVMBackend::CoerceToBoolCondition(
        llvm::Value* cond, bool allowOperatorBool, antlr4::ParserRuleContext* sourceContext)
{
        if (cond == nullptr || cond->getType()->isIntegerTy(1))
            return cond;

        if (cond->getType()->isPointerTy())
            return builder->CreateIsNotNull(cond);

        if (cond->getType()->isFloatingPointTy())
        {
            // Non-zero (and non-NaN-equal) floating point is true.
            return builder->CreateFCmpUNE(cond, llvm::ConstantFP::get(cond->getType(), 0.0), "tobool");
        }

        if (cond->getType()->isIntegerTy())
            return builder->CreateICmpNE(cond, llvm::ConstantInt::get(cond->getType(), 0), "tobool");

        // A blessed core unique<X> pointer arm is a one-slot wrapper over the raw pointer, so it
        // tests exactly as the `unique X*` spelling it desugars from.
        if (auto* st = llvm::dyn_cast<llvm::StructType>(cond->getType());
            st != nullptr && st->hasName() && st->getNumElements() == 1
            && st->getElementType(0)->isPointerTy() && IsCoreUniqueType(st->getName().str()))
            return builder->CreateIsNotNull(builder->CreateExtractValue(cond, 0));

        if (allowOperatorBool)
        {
            std::string opName = OperatorBoolFunctionNameForType(cond->getType());
            if (!opName.empty())
            {
                NamedVariable arg;
                arg.Primary = cond;
                arg.BaseType = cond->getType();
                arg.TypeAndValue.TypeName = llvm::cast<llvm::StructType>(cond->getType())->getName().str();
                arg.Storage = StorageOfLoadedCxxObject(cond);
                arg.SourceExpressionContext = sourceContext;
                auto savedReturnType = lastCallReturnType;
                bool savedReturnsOwned = lastCallReturnsOwned;
                bool savedOwningResult = lastOwningResult;
                auto result = opName == "operator bool"
                    ? CreateOverloadedConversionOperatorCall(opName, { arg }, arg.TypeAndValue.TypeName)
                    : CreateOverloadedFunctionCall(opName, { arg });
                lastCallReturnType = savedReturnType;
                lastCallReturnsOwned = savedReturnsOwned;
                lastOwningResult = savedOwningResult;
                return result;
            }
        }

        // An aggregate (a `string`, any struct) has no truth value. Diagnose it here rather than
        // handing it to CreateCondBr / CreateSelect, which fails module verification opaquely.
        // `allowOperatorBool == false` means the caller is a CONVERSION (an initializer or an
        // assignment into a bool), not a condition, so it must not borrow the condition wording.
        if (!allowOperatorBool)
            LogErrorMessage(
                "cannot convert '{}' to 'bool': it is not a scalar and declares no implicit"
                " 'operator bool'",
                { DescribeConditionType(cond->getType()) });
        else if (testingNullCoalesceLhs_)
            LogErrorMessage(
                "'??' needs a nullable left side; '{}' is never null, so '??' cannot test it",
                { DescribeConditionType(cond->getType()) });
        else
            LogErrorMessage(
                "condition must be a scalar (bool, integer, pointer or floating point), not '{}'"
                " - compare it explicitly",
                { DescribeConditionType(cond->getType()) });
        return builder->getFalse();
    }

llvm::Value* LLVMBackend::ConvertIntegerCallArgument(llvm::Value* value, llvm::Type* destType,
        bool srcIsUnsigned, const std::string& paramSpelling, const std::string& what,
        unsigned arithNarrowWidth, bool fittingLiteral)
{
        if (value == nullptr || destType == nullptr)
            return value;

        auto* srcType = value->getType();
        if (!srcType->isIntegerTy() || !destType->isIntegerTy())
            return Upconvert(value, destType, srcIsUnsigned);

        // Integer -> bool is legal at a call for constants and non-constants alike, and takes
        // the same door a cast / assignment / brace-init takes.
        if (destType->isIntegerTy(1) && !srcType->isIntegerTy(1))
            return CoerceToBoolCondition(value);

        // An int built from narrow operands (`s + 1`) reaches a narrow parameter the way C converts it:
        // the value is truncated. ClassifyScalarArgConversion admitted only these.
        if (srcType->getIntegerBitWidth() > destType->getIntegerBitWidth()
            && ((arithNarrowWidth != 0 && arithNarrowWidth <= destType->getIntegerBitWidth())
                || fittingLiteral))
            return builder->CreateTrunc(value, destType);
        // Narrowing has no implicit conversion at a call argument. Without this the mistyped
        // value reached the LLVM verifier as "Call parameter type does not match function
        // signature!" with no diagnostic of our own.
        if (srcType->getIntegerBitWidth() > destType->getIntegerBitWidth())
        {
            const std::string shown = paramSpelling.empty() ? std::string("a narrower integer")
                                                            : paramSpelling;
            LogErrorMessage(
                "cannot pass a {}-bit integer to {}: implicit integer narrowing to '{}' is not "
                "allowed at a call argument - cast it explicitly with '({})'",
                { std::to_string(srcType->getIntegerBitWidth()), what, shown, shown });
        }

        return Upconvert(value, destType, srcIsUnsigned);
    }

std::string LLVMBackend::DescribeConditionType(llvm::Type* t) const
{
        if (auto* st = llvm::dyn_cast<llvm::StructType>(t))
        {
            // The fat-pointer lowerings are compiler-internal names the user never wrote -
            // name the KIND instead of leaking '__iface_fat_ptr' / '__closure_fat_ptr'.
            if (!st->hasName()) return "struct";
            if (st->getName() == "__iface_fat_ptr")   return "interface value";
            if (st->getName() == "__closure_fat_ptr") return "closure value";
            // Per the invertible-mangling ruling every user-facing surface demangles: a C++
            // specialization reaches here as its raw '$' identity, unreadable as written.
            TypeAndValue named;
            named.TypeName = st->getName().str();
            std::string spelled = SpellType(*this, named);
            return spelled.empty() ? named.TypeName : spelled;
        }
        if (t->isArrayTy())  return "array";
        if (t->isVectorTy()) return "vector";
        if (t->isVoidTy()) return "void";
        return "unknown";
    }

llvm::CondBrInst* LLVMBackend::CreateConditionJump(llvm::Value* cond, llvm::BasicBlock* trueBlock, llvm::BasicBlock* falseBlock)
{
        cond = CoerceToBoolCondition(cond);

        auto branchInst = builder->CreateCondBr(cond, trueBlock, falseBlock);
        builder->SetInsertPoint(trueBlock);
        return branchInst;
    }

llvm::PHINode* LLVMBackend::CreatePHINode(const std::string& name, int reserve)
{
        return builder->CreatePHI(builder->getInt1Ty(), reserve, name);
    }

llvm::Value* LLVMBackend::CreateSelect(llvm::Value* cond, llvm::Value* falseValue, llvm::Value* trueValue)
{
        return builder->CreateSelect(cond, trueValue, falseValue);
    }

llvm::UncondBrInst* LLVMBackend::CreateBlockBreak(llvm::BasicBlock* resumeBlock, bool exitBlockStack)
{
        if (exitBlockStack)
        {
            // Bare-semicolon form: expect_error("msg"); - if the expected error never fired before this scope exits, report failure.
            // A deferred #8 owned by it decides it at module end instead.
            // A sink in a loop in this scope is decided before the verdict, as in the braced form.
            if (!expectedError.empty() && expectedErrorScopeDepth == stackNamedVariable.size())
                ResolveProvenBorrowSinks(true);
            if (!expectedError.empty() && expectedErrorScopeDepth == stackNamedVariable.size()
                && (expectedErrorScopeFunction_ == nullptr || expectedErrorScopeFunction_ == currentFunction)
                && !DeferExpectationVerdict())
            {
                std::cout << std::format("FAIL: expected error '{}' did not occur\n", expectedError);
                expectedError.clear();
                expectedErrorScopeDepth = SIZE_MAX;
                FailCompilation("expected error did not occur");
            }
            EmitDestructorsForScope(stackNamedVariable.back());
            RestoreScopedOwnedRebinds(stackNamedVariable.back());
            RecordEndedOwners(stackNamedVariable.back());
            stackNamedVariable.pop_back();
        }

        if (resumeBlock)
        {
            if (IsInsertBlockLive())
                return builder->CreateBr(resumeBlock);
        }

        return nullptr;
    }

void LLVMBackend::InitializeBlock(llvm::BasicBlock* block, bool enterBlockStack, llvm::BasicBlock* continueBlock, llvm::BasicBlock* resumeBlock, llvm::BasicBlock* elseBlock)
{
        if (enterBlockStack)
        {
            auto& stack = stackNamedVariable.emplace_back();
            stack.continueBlock = continueBlock;
            stack.resumeBlock = resumeBlock;
            stack.elseBlock = elseBlock;
        }

        if (block)
        {
            builder->SetInsertPoint(block);
        }
    }

bool LLVMBackend::IsByValueStructTV(const TypeAndValue& tv) const
{
        if (tv.Pointer) return false;
        if (tv.IsInterface || tv.IsFunctionPointer) return false;
        if (tv.TypeName.empty()) return false;
        auto it = dataStructures.find(tv.TypeName);
        if (it == dataStructures.end()) return false;
        auto* st = it->second.StructType;
        return st != nullptr && !st->isOpaque();
    }

void LLVMBackend::CollectScalarFields(llvm::Type* ty, uint64_t base, const llvm::DataLayout& dl,
                             std::vector<std::pair<uint64_t, llvm::Type*>>& out) const
{
        if (auto* st = llvm::dyn_cast<llvm::StructType>(ty))
        {
            // An imported class laid out as opaque storage: clang's own leaves.
            if (auto known = fpRecordLeaves_.find(st); known != fpRecordLeaves_.end())
            {
                for (const auto& [offset, type] : known->second) out.push_back({ base + offset, type });
                return;
            }
            const llvm::StructLayout* sl = dl.getStructLayout(st);
            for (unsigned i = 0; i < st->getNumElements(); ++i)
                CollectScalarFields(st->getElementType(i), base + sl->getElementOffset(i), dl, out);
        }
        else if (auto* at = llvm::dyn_cast<llvm::ArrayType>(ty))
        {
            llvm::Type* el = at->getElementType();
            uint64_t esz = dl.getTypeAllocSize(el);
            for (uint64_t i = 0; i < at->getNumElements(); ++i)
                CollectScalarFields(el, base + i * esz, dl, out);
        }
        else
        {
            out.push_back({ base, ty });
        }
    }

void LLVMBackend::RecordFpRecordLeaves(const std::string& typeName, const std::string& leaves)
{
        auto it = dataStructures.find(typeName);
        if (leaves.empty() || it == dataStructures.end() || it->second.StructType == nullptr) return;
        if (leaves == "n")
        {
            fpRecordNotPassed_.insert(it->second.StructType);
            return;
        }
        std::vector<std::pair<uint64_t, llvm::Type*>> parsed;
        for (llvm::StringRef leaf : llvm::split(leaves, ','))
        {
            uint64_t offset = 0;
            if (leaf.size() < 2 || leaf.drop_front().getAsInteger(10, offset)) return;
            parsed.push_back({ offset, leaf.front() == 'f' ? llvm::Type::getFloatTy(*context)
                                     : leaf.front() == 'd' ? llvm::Type::getDoubleTy(*context)
                                                           : llvm::Type::getInt8Ty(*context) });
        }
        fpRecordLeaves_[it->second.StructType] = std::move(parsed);
}

std::vector<llvm::Type*> LLVMBackend::ClassifySysVStruct(llvm::StructType* st) const
{
        const llvm::DataLayout& dl = module->getDataLayout();
        uint64_t size = dl.getTypeAllocSize(st);
        if (size == 0 || size > 16) return {}; // MEMORY
        unsigned nEB = (unsigned)((size + 7) / 8);

        std::vector<std::pair<uint64_t, llvm::Type*>> fields;
        CollectScalarFields(st, 0, dl, fields);

        enum Cls { NoClass, Integer, Sse };
        Cls cls[2]      = { NoClass, NoClass };
        bool hasDouble[2] = { false, false };
        int  floatLanes[2] = { 0, 0 };
        for (const auto& f : fields)
        {
            uint64_t off = f.first;
            llvm::Type* t = f.second;
            uint64_t fsz = dl.getTypeAllocSize(t);
            // A scalar straddling an eightbyte boundary only happens with packing/misalignment;
            // bail to MEMORY rather than mis-coerce.
            if (off / 8 != (off + (fsz ? fsz - 1 : 0)) / 8) return {};
            unsigned eb = (unsigned)(off / 8);
            if (eb >= 2) return {};
            bool isSse = t->isFloatTy() || t->isDoubleTy();
            if (isSse)
            {
                if (cls[eb] == NoClass) cls[eb] = Sse;
                if (t->isDoubleTy()) hasDouble[eb] = true;
                else                 floatLanes[eb]++;
            }
            else
            {
                cls[eb] = Integer; // INTEGER wins over SSE in the same eightbyte
            }
        }

        std::vector<llvm::Type*> coerce;
        for (unsigned eb = 0; eb < nEB; ++eb)
        {
            uint64_t ebBytes = std::min<uint64_t>(8, size - (uint64_t)eb * 8);
            if (cls[eb] == Sse)
            {
                if (hasDouble[eb])
                    coerce.push_back(llvm::Type::getDoubleTy(*context));
                else if (floatLanes[eb] >= 2)
                    coerce.push_back(llvm::FixedVectorType::get(llvm::Type::getFloatTy(*context), 2));
                else
                    coerce.push_back(llvm::Type::getFloatTy(*context));
            }
            else // Integer or NoClass (empty eightbyte) -> integer of the covered bytes
            {
                coerce.push_back(llvm::Type::getIntNTy(*context, (unsigned)(ebBytes * 8)));
            }
        }
        return coerce;
    }

LLVMBackend::AbiSlot LLVMBackend::MakeCoerceSlot(llvm::StructType* st, uint64_t align,
                                  const std::vector<llvm::Type*>& coerce, AbiSlot::Kind memoryKind)
{
        AbiSlot slot;
        slot.structTy = st;
        slot.align    = align;
        if (coerce.empty()) { slot.kind = memoryKind; return slot; }
        if (coerce.size() == 1) { slot.kind = AbiSlot::CoerceToInt; slot.coerceTy = coerce[0]; return slot; }
        slot.kind = AbiSlot::CoercePair; slot.coerceTy = coerce[0]; slot.coerceTy2 = coerce[1];
        return slot;
    }

LLVMBackend::AbiSlot LLVMBackend::ClassifySysVParam(llvm::StructType* st, uint64_t align)
{
        return MakeCoerceSlot(st, align, ClassifySysVStruct(st), AbiSlot::ByVal);
    }

LLVMBackend::AbiSlot LLVMBackend::ClassifySysVReturn(llvm::StructType* st, uint64_t align)
{
        return MakeCoerceSlot(st, align, ClassifySysVStruct(st), AbiSlot::SRetReturn);
    }

bool LLVMBackend::IsAArch64HFA(llvm::StructType* st, llvm::Type*& base, unsigned& count) const
{
        // clang's verdict is authoritative: a record it does not pass in FP registers is no HFA,
        // whatever its members' float leaves add up to (a zero-length array, padding).
        if (fpRecordNotPassed_.count(st) != 0) return false;
        const llvm::DataLayout& dl = module->getDataLayout();
        std::vector<std::pair<uint64_t, llvm::Type*>> fields;
        CollectScalarFields(st, 0, dl, fields);
        if (fields.empty() || fields.size() > 4) return false;
        llvm::Type* b = fields[0].second;
        if (!b->isFloatTy() && !b->isDoubleTy()) return false; // HVA (vectors) not handled
        for (const auto& f : fields)
            if (f.second != b) return false;
        // Reject padding/misalignment: a clean HFA is exactly count * sizeof(base).
        // Cast the (fixed) TypeSize values to uint64_t so the multiply is unambiguous
        // (AppleClang/libc++ rejects size_type * TypeSize otherwise).
        if ((uint64_t)dl.getTypeAllocSize(st) != fields.size() * (uint64_t)dl.getTypeAllocSize(b)) return false;
        base = b;
        count = (unsigned)fields.size();
        return true;
    }

std::vector<llvm::Type*> LLVMBackend::ClassifyAArch64Struct(llvm::StructType* st) const
{
        const llvm::DataLayout& dl = module->getDataLayout();
        uint64_t size = dl.getTypeAllocSize(st);
        if (size == 0) return {};

        llvm::Type* base = nullptr;
        unsigned hfaCount = 0;
        if (IsAArch64HFA(st, base, hfaCount))
        {
            llvm::Type* coerce = (hfaCount == 1)
                ? base
                : (llvm::Type*)llvm::ArrayType::get(base, hfaCount);
            return { coerce };
        }

        if (size > 16) return {}; // MEMORY
        if (size <= 8)
            return { llvm::Type::getIntNTy(*context, (unsigned)(size * 8)) };
        return { llvm::Type::getInt64Ty(*context),
                 llvm::Type::getIntNTy(*context, (unsigned)((size - 8) * 8)) };
    }

LLVMBackend::AbiSlot LLVMBackend::ClassifyAArch64Param(llvm::StructType* st, uint64_t align,
                                                        uint64_t effAlign)
{
        // clang's argument lowering: a non-HFA composite of <= 8 bytes is one i64 (a stack argument
        // takes one 8-byte unit whatever its size). A 16-byte composite aligned to 16 is i128 on
        // Darwin and Windows; plain AAPCS (Linux) ignores alignas here.
        std::vector<llvm::Type*> coerce = ClassifyAArch64Struct(st);
        if (coerce.size() == 1 && coerce[0]->isIntegerTy())
            coerce[0] = llvm::Type::getInt64Ty(*context);
        else if (coerce.size() == 2 && (targetMacOS_ || targetWindows_) && effAlign >= 16)
            coerce = { llvm::Type::getIntNTy(*context, 128) };
        AbiSlot slot;
        if (coerce.size() == 2)
        {
            // Keep a two-register composite as one LLVM argument. AArch64's lowering then
            // spills the whole value when fewer than two X registers remain.
            slot.kind = AbiSlot::CoerceToInt;
            slot.coerceTy = llvm::ArrayType::get(llvm::Type::getInt64Ty(*context), 2);
            slot.structTy = st;
            slot.align = align;
        }
        else
            slot = MakeCoerceSlot(st, align, coerce, AbiSlot::ByVal);
        // AAPCS64 passes a composite over 16 bytes as a bare pointer to a caller-made copy (clang:
        // `ptr noundef`); LLVM's byval would copy it onto the stack and shift every later argument.
        if (slot.kind == AbiSlot::ByVal)
            slot.indirectByVal = false;
        return slot;
    }

LLVMBackend::AbiSlot LLVMBackend::ClassifyAArch64Return(llvm::StructType* st, uint64_t align)
{
        return MakeCoerceSlot(st, align, ClassifyAArch64Struct(st), AbiSlot::SRetReturn);
    }

LLVMBackend::AbiSlot LLVMBackend::ClassifyAbiParam(const TypeAndValue& tv)
{
        AbiSlot slot;
        if (!IsByValueStructTV(tv)) return slot; // Direct
        auto* st = dataStructures.at(tv.TypeName).StructType;
        const llvm::DataLayout& dl = module->getDataLayout();
        uint64_t size  = dl.getTypeAllocSize(st);
        uint64_t align = dl.getABITypeAlign(st).value();
        if (targetArm64_)
            return ClassifyAArch64Param(st, align, GetEffectiveAlignmentForType(tv.TypeName, st));
        if (!targetWindows_)
            return ClassifySysVParam(st, align);
        if (platformValue == 64 && (size == 1 || size == 2 || size == 4 || size == 8))
        {
            slot.kind     = AbiSlot::CoerceToInt;
            slot.coerceTy = llvm::Type::getIntNTy(*context, (unsigned)(size * 8));
            slot.structTy = st;
            slot.align    = align;
        }
        else
        {
            slot.kind     = AbiSlot::ByVal;
            slot.structTy = st;
            // On Win32 cdecl the parameter slot is 4-byte aligned (the stack itself is
            // S32-aligned), so byval must report align 4 even if the struct's natural
            // alignment is larger - mirroring clang. Otherwise the callee will use
            // aligned loads against an actually-misaligned stack slot.
            slot.align    = (platformValue == 32) ? std::min<uint64_t>(align, 4) : align;
        }
        return slot;
    }

LLVMBackend::AbiSlot LLVMBackend::ClassifyAbiReturn(const TypeAndValue& tv)
{
        AbiSlot slot;
        // Alias results use the pointer return ABI even when their referent is a record.
        if (tv.IsAlias || !IsByValueStructTV(tv)) return slot; // Direct
        auto* st = dataStructures.at(tv.TypeName).StructType;
        const llvm::DataLayout& dl = module->getDataLayout();
        uint64_t size  = dl.getTypeAllocSize(st);
        uint64_t align = dl.getABITypeAlign(st).value();
        if (targetArm64_)
            return ClassifyAArch64Return(st, align);
        if (!targetWindows_)
            return ClassifySysVReturn(st, align);
        if (size == 1 || size == 2 || size == 4 || size == 8)
        {
            slot.kind     = AbiSlot::CoerceToInt;
            slot.coerceTy = llvm::Type::getIntNTy(*context, (unsigned)(size * 8));
            slot.structTy = st;
            slot.align    = align;
        }
        else
        {
            slot.kind     = AbiSlot::SRetReturn;
            slot.structTy = st;
            slot.align    = align;
        }
        return slot;
    }

LLVMBackend::AbiRecipe LLVMBackend::ComputeAbiRecipe(const TypeAndValue& retType,
                               const std::vector<TypeAndValue>& params)
{
        AbiRecipe recipe;
        recipe.retSlot = ClassifyAbiReturn(retType);
        recipe.paramSlots.reserve(params.size());
        for (const auto& p : params)
            recipe.paramSlots.push_back(ClassifyAbiParam(p));
        recipe.hasLowering = (recipe.retSlot.kind != AbiSlot::Direct);
        if (!recipe.hasLowering)
            for (const auto& s : recipe.paramSlots)
                if (s.kind != AbiSlot::Direct) { recipe.hasLowering = true; break; }
        return recipe;
    }

LLVMBackend::AbiRecipe LLVMBackend::ComputeCxxReturnAbiRecipe(
    const TypeAndValue& retType, const std::vector<TypeAndValue>& params)
{
        AbiRecipe recipe;
        const bool cxxReturn = !retType.Pointer && !retType.IsAlias && !retType.IsArrayView
            && ReturnsViaSretAbi(retType.TypeName);
        // The by-value param an 'alias' return hands back is passed as its caller's slot
        // (ParamIsAliasReturnSlot), never as a C++ by-value object the caller copies.
        auto cxxValueParam = [&](const TypeAndValue& param) {
            return !param.Pointer && !param.IsAlias && !ParamIsAliasReturnSlot(retType, param)
                && (IsForeignNontrivialCxxClass(param.TypeName) || HasForeignNontrivialCxxField(param.TypeName));
        };
        const bool cxxParam = std::any_of(params.begin(), params.end(), cxxValueParam);
        if (!cxxReturn && !cxxParam)
            return recipe;

        if (cxxReturn)
        {
            auto it = dataStructures.find(retType.TypeName);
            if (it == dataStructures.end() || it->second.StructType == nullptr) return {};
            recipe.retSlot.kind = AbiSlot::SRetReturn;
            recipe.retSlot.structTy = it->second.StructType;
            // The helper preserves scanned alignment if this native type is still opaque.
            if (ReturnsViaNativeSret(retType.TypeName))
                recipe.retSlot.align = GetEffectiveAlignmentForType(retType.TypeName,
                                                                    recipe.retSlot.structTy);
            else
            {
                if (!recipe.retSlot.structTy->isSized())
                {
                    if (!RejectUnsizedCxxLayout(recipe.retSlot.structTy))
                        LogError(std::format("cannot compute C++ ABI alignment for unsized type '{}'",
                                             SpellType(*this, retType)));
                    return {};
                }
                recipe.retSlot.align = module->getDataLayout().getABITypeAlign(
                    recipe.retSlot.structTy).value();
            }
        }
        recipe.paramSlots.resize(params.size());
        for (size_t i = 0; i < params.size(); ++i)
        {
            const auto& param = params[i];
            if (!cxxValueParam(param)) continue;
            auto it = dataStructures.find(param.TypeName);
            if (it == dataStructures.end() || it->second.StructType == nullptr) return {};
            auto& slot = recipe.paramSlots[i];
            slot.kind = AbiSlot::ByVal;
            slot.structTy = it->second.StructType;
            if (!slot.structTy->isSized())
            {
                if (!RejectUnsizedCxxLayout(slot.structTy))
                    LogError(std::format("cannot compute C++ ABI alignment for unsized type '{}'",
                                         SpellType(*this, param)));
                return {};
            }
            slot.align = module->getDataLayout().getABITypeAlign(slot.structTy).value();
            // A nontrivial C++ value parameter is a caller-owned object on Itanium. Keep the
            // pointer shape, without LLVM's byval copy, so the caller's constructor runs.
            slot.indirectByVal = false;
        }
        recipe.hasLowering = cxxReturn || cxxParam;
        return recipe;
}

namespace
{
    // Recursive-descent reader for the LLVM IR type text clang serialized. Deliberately narrow:
    // it accepts exactly the forms an ABIArgInfo coerce type can take, and returns nullptr on
    // anything else so the caller reports it instead of inventing a layout.
    struct LlvmTypeTextReader
    {
        const std::string& s;
        size_t i = 0;
        llvm::LLVMContext& ctx;
        LlvmTypeTextReader(const std::string& text, llvm::LLVMContext& c) : s(text), ctx(c) {}

        void Skip() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i; }
        bool Eat(char c) { Skip(); if (i < s.size() && s[i] == c) { ++i; return true; } return false; }
        bool Word(const char* w)
        {
            Skip();
            size_t n = std::strlen(w);
            if (s.compare(i, n, w) != 0) return false;
            size_t after = i + n;
            if (after < s.size() && (std::isalnum((unsigned char)s[after]) || s[after] == '_')) return false;
            i = after;
            return true;
        }
        bool Number(uint64_t& out)
        {
            Skip();
            size_t start = i;
            while (i < s.size() && std::isdigit((unsigned char)s[i])) ++i;
            if (start == i) return false;
            out = std::strtoull(s.substr(start, i - start).c_str(), nullptr, 10);
            return true;
        }

        llvm::Type* Parse()
        {
            Skip();
            if (i >= s.size()) return nullptr;
            if (s[i] == '[')
            {
                ++i;
                uint64_t n = 0;
                if (!Number(n) || !Word("x")) return nullptr;
                llvm::Type* e = Parse();
                if (e == nullptr || !Eat(']')) return nullptr;
                return llvm::ArrayType::get(e, n);
            }
            if (s[i] == '<')
            {
                ++i;
                Skip();
                if (i < s.size() && s[i] == '{')      // packed literal struct: <{ ... }>
                {
                    llvm::Type* st = ParseStructBody(/*packed*/ true);
                    if (st == nullptr || !Eat('>')) return nullptr;
                    return st;
                }
                uint64_t n = 0;
                if (!Number(n) || !Word("x")) return nullptr;
                llvm::Type* e = Parse();
                if (e == nullptr || !Eat('>')) return nullptr;
                return llvm::FixedVectorType::get(e, (unsigned)n);
            }
            if (s[i] == '{') return ParseStructBody(/*packed*/ false);
            if (s[i] == 'i' && i + 1 < s.size() && std::isdigit((unsigned char)s[i + 1]))
            {
                ++i;
                uint64_t bits = 0;
                if (!Number(bits) || bits == 0 || bits > 1 << 20) return nullptr;
                return llvm::IntegerType::get(ctx, (unsigned)bits);
            }
            if (Word("void"))     return llvm::Type::getVoidTy(ctx);
            if (Word("ptr"))      return llvm::PointerType::get(ctx, 0);
            if (Word("float"))    return llvm::Type::getFloatTy(ctx);
            if (Word("double"))   return llvm::Type::getDoubleTy(ctx);
            if (Word("half"))     return llvm::Type::getHalfTy(ctx);
            if (Word("bfloat"))   return llvm::Type::getBFloatTy(ctx);
            if (Word("fp128"))    return llvm::Type::getFP128Ty(ctx);
            if (Word("x86_fp80")) return llvm::Type::getX86_FP80Ty(ctx);
            return nullptr;
        }

        llvm::Type* ParseStructBody(bool packed)
        {
            if (!Eat('{')) return nullptr;
            std::vector<llvm::Type*> elems;
            Skip();
            if (i < s.size() && s[i] == '}') { ++i; return llvm::StructType::get(ctx, elems, packed); }
            for (;;)
            {
                llvm::Type* e = Parse();
                if (e == nullptr) return nullptr;
                elems.push_back(e);
                if (Eat(',')) continue;
                if (Eat('}')) break;
                return nullptr;
            }
            return llvm::StructType::get(ctx, elems, packed);
        }
    };
}

llvm::Type* LLVMBackend::ParseLlvmTypeText(const std::string& text) const
{
        if (text.empty()) return nullptr;
        LlvmTypeTextReader r(text, *context);
        llvm::Type* t = r.Parse();
        r.Skip();
        return (t != nullptr && r.i == text.size()) ? t : nullptr;
    }

bool LLVMBackend::BuildAbiRecipeFromClangPlan(const std::string& functionName,
                                              const cflat_cinterop::RawAbi& plan,
                                              const TypeAndValue& retType,
                                              const std::vector<TypeAndValue>& params,
                                              AbiRecipe& out)
{
        using RS = cflat_cinterop::RawAbiSlot;
        if (!plan.valid || plan.params.size() != params.size()) return false;

        auto refuse = [&](const char* what) {
            // Registering a C++ CLASS binds its whole member surface: an arrangement cflat cannot
            // express must become a refusal on that one member, not an error on the import.
            if (cxxAbiMismatchSink_ != nullptr)
            {
                *cxxAbiMismatchSink_ = std::format(
                    "uses a calling convention cflat cannot express yet ({}); wrap it in a "
                    "function that passes the value by pointer", what);
                return false;
            }
            LogError(std::format("C++ function '{}' uses a calling convention cflat cannot express "
                                 "yet ({}); wrap it in a function that passes the value by pointer",
                                 functionName, what));
            return false;
        };

        auto build = [&](const RS& ps, const TypeAndValue& tv, bool isReturn, AbiSlot& slot) -> bool
        {
            switch (ps.kind)
            {
            case RS::Ignore:
                if (!isReturn) { slot.kind = AbiSlot::Ignore; return true; }
                if (!tv.Pointer && tv.TypeName == "void") { slot.kind = AbiSlot::Direct; return true; }
                if (!tv.Pointer && IsCxxRecord(tv.TypeName))
                {
                    slot.kind = AbiSlot::Ignore;
                    return true;
                }
                return refuse("an ignored non-void result");

            case RS::Direct:
            case RS::Extend:
            {
                if (!ps.paddingType.empty()) return refuse("a padded direct argument");
                if (ps.directOffset != 0)    return refuse("a direct argument at a non-zero offset");
                // An `alias T` boundary IS clang's reference: pointer-shaped on both sides, so it
                // passes Direct even when T is a record. Coercing it as a by-value record would
                // reload the referenced object into a register and lose the address.
                if (ParameterIsAliasByPointer(tv)) { slot.kind = AbiSlot::Direct; return true; }
                if (!IsByValueStructTV(tv))
                {
                    // MS x64 moves a 128-bit integer through XMM0 as <2 x i64>; clang says so
                    // with a coercion type, and the record coerce path (spill, reload as the
                    // coerce type) is exactly the conversion needed.
                    llvm::Type* natural = tv.Pointer || tv.IsAlias ? nullptr : GetType(tv);
                    llvm::Type* wideCoerce = targetWindows_ && natural != nullptr
                        && natural->isIntegerTy(128) && !ps.coerceType.empty()
                        ? ParseLlvmTypeText(ps.coerceType) : nullptr;
                    if (wideCoerce != nullptr && wideCoerce != natural)
                    {
                        slot.kind = AbiSlot::CoerceToInt;
                        slot.coerceTy = wideCoerce;
                        slot.structTy = natural;
                        slot.align = module->getDataLayout().getABITypeAlign(natural).value();
                        return true;
                    }
                    // Scalar or pointer: the natural CFlat type already IS the ABI type; clang
                    // only adds the sign/zero extension hint. The whole-signature check below
                    // catches any case where that assumption does not hold.
                    slot.kind = AbiSlot::Direct;
                    slot.signExt = ps.signExt;
                    slot.zeroExt = ps.zeroExt;
                    return true;
                }
                llvm::Type* ct = ParseLlvmTypeText(ps.coerceType);
                if (ct == nullptr)
                    return refuse("an unreadable coercion type");
                auto sit = dataStructures.find(tv.TypeName);
                if (sit == dataStructures.end() || sit->second.StructType == nullptr)
                    return refuse("an unregistered record");
                slot.structTy = sit->second.StructType;
                slot.align = module->getDataLayout().getABITypeAlign(slot.structTy).value();
                if (auto* cst = llvm::dyn_cast<llvm::StructType>(ct);
                    cst != nullptr && ps.canBeFlattened && !isReturn)
                {
                    slot.kind = AbiSlot::CoerceFlat;
                    slot.coerceStructTy = cst;
                }
                else
                {
                    slot.kind = AbiSlot::CoerceToInt;
                    slot.coerceTy = ct;
                }
                return true;
            }

            case RS::Indirect:
            {
                if (!IsByValueStructTV(tv))
                {
                    // MS x64 hands a non-record wider than eight bytes (__int128) over by pointer
                    // to a caller-owned copy and returns it through sret: the same spill and
                    // reload the record slots below perform, for any sized LLVM type.
                    llvm::Type* scalarTy = targetWindows_ && !tv.Pointer && !tv.IsAlias
                        ? GetType(tv) : nullptr;
                    if (scalarTy == nullptr || !scalarTy->isSized())
                        return refuse("an indirect non-record argument");
                    slot.kind = isReturn ? AbiSlot::SRetReturn : AbiSlot::ByVal;
                    slot.structTy = scalarTy;
                    slot.align = ps.indirectAlign;
                    slot.indirectByVal = isReturn ? true : ps.indirectByVal;
                    slot.sretAfterThis = isReturn && ps.sretAfterThis;
                    return true;
                }
                auto sit = dataStructures.find(tv.TypeName);
                if (sit == dataStructures.end() || sit->second.StructType == nullptr)
                    return refuse("an unregistered record");
                slot.kind = isReturn ? AbiSlot::SRetReturn : AbiSlot::ByVal;
                slot.structTy = sit->second.StructType;
                slot.align = ps.indirectAlign;
                slot.indirectByVal = isReturn ? true : ps.indirectByVal;
                slot.sretAfterThis = isReturn && ps.sretAfterThis;
                return true;
            }

            case RS::Expand:          return refuse("Expand");
            case RS::CoerceAndExpand: return refuse("CoerceAndExpand");
            case RS::InAlloca:        return refuse("InAlloca");
            case RS::IndirectAliased: return refuse("IndirectAliased");
            case RS::TargetSpecific:  return refuse("a target-specific arrangement");
            default:                  return refuse("an unknown arrangement");
            }
        };

        AbiRecipe recipe;
        recipe.fromClang = true;
        if (!build(plan.ret, retType, /*isReturn*/ true, recipe.retSlot)) return false;
        recipe.paramSlots.resize(params.size());
        for (size_t i = 0; i < params.size(); ++i)
            if (!build(plan.params[i], params[i], /*isReturn*/ false, recipe.paramSlots[i]))
                return false;

        recipe.hasLowering = (recipe.retSlot.kind != AbiSlot::Direct);
        if (!recipe.hasLowering)
            for (const auto& sl : recipe.paramSlots)
                if (sl.kind != AbiSlot::Direct || sl.signExt || sl.zeroExt) { recipe.hasLowering = true; break; }
        // An `alias T` boundary (a C++ reference) is a POINTER in the lowered signature, which the
        // plain external path does not build. Route the signature through BuildExternFunctionType.
        if (!recipe.hasLowering && ParameterIsAliasByPointer(retType)) recipe.hasLowering = true;
        if (!recipe.hasLowering)
            for (const auto& p : params)
                if (ParameterIsAliasByPointer(p)
                    || (p.Pointer && p.ConstArraySize > 0))
                {
                    recipe.hasLowering = true;
                    break;
                }
        out = std::move(recipe);
        return true;
    }

llvm::FunctionType* LLVMBackend::BuildExternFunctionType(const TypeAndValue& retType,
                                                const std::vector<TypeAndValue>& params,
                                                bool varargs,
                                                const AbiRecipe& recipe)
{
        std::vector<llvm::Type*> ptypes;
        ptypes.reserve(params.size() + (recipe.retSlot.kind == AbiSlot::SRetReturn ? 1 : 0));

        llvm::Type* loweredRet = nullptr;
        if (recipe.retSlot.kind == AbiSlot::SRetReturn)
        {
            loweredRet = builder->getVoidTy();
            // Hidden sret pointer goes first (moved behind `this` below when the ABI says so).
            ptypes.push_back(cflat_llvm::PointerTo(recipe.retSlot.structTy));
        }
        else if (recipe.retSlot.kind == AbiSlot::CoerceToInt)
            loweredRet = recipe.retSlot.coerceTy;
        else if (recipe.retSlot.kind == AbiSlot::CoercePair)
            loweredRet = llvm::StructType::get(*context, { recipe.retSlot.coerceTy, recipe.retSlot.coerceTy2 });
        else if (recipe.retSlot.kind == AbiSlot::CoerceFlat)
            loweredRet = recipe.retSlot.coerceStructTy;
        else if (recipe.retSlot.kind == AbiSlot::Ignore)
            loweredRet = builder->getVoidTy();
        else if (ParameterIsAliasByPointer(retType))
            loweredRet = cflat_llvm::PointerTo(GetType(retType));   // `alias T` result: a reference
        else
            loweredRet = GetCCompatibleType(retType);

        for (size_t i = 0; i < params.size(); ++i)
        {
            const AbiSlot& s = recipe.paramSlots[i];
            if (s.kind == AbiSlot::CoerceToInt)
                ptypes.push_back(s.coerceTy);
            else if (s.kind == AbiSlot::CoercePair)
            {
                ptypes.push_back(s.coerceTy);
                ptypes.push_back(s.coerceTy2);
            }
            else if (s.kind == AbiSlot::CoerceFlat)
            {
                for (llvm::Type* e : s.coerceStructTy->elements()) ptypes.push_back(e);
            }
            else if (s.kind == AbiSlot::Ignore)
            {
                // Clang drops the argument entirely (an empty record) - emit no LLVM parameter.
            }
            else if (s.kind == AbiSlot::ByVal)
                ptypes.push_back(cflat_llvm::PointerTo(s.structTy));
            else if (recipe.fromClang && params[i].Pointer && params[i].ConstArraySize > 0)
            {
                TypeAndValue arrayType = params[i];
                arrayType.Pointer = false;
                arrayType.PointerDepth = 0;
                ptypes.push_back(cflat_llvm::PointerTo(GetType(arrayType)));
            }
            else if (ParameterIsAliasByPointer(params[i]))
                ptypes.push_back(cflat_llvm::PointerTo(GetType(params[i])));
            else
                ptypes.push_back(GetCCompatibleType(params[i]));
            if (s.countAfter)
                ptypes.push_back(builder->getInt64Ty());
        }
        if (recipe.retCountParam)
            ptypes.push_back(cflat_llvm::PointerTo(builder->getInt64Ty()));
        if (SRetArgIndex(recipe) == 1 && ptypes.size() > 1) std::swap(ptypes[0], ptypes[1]);
        return llvm::FunctionType::get(loweredRet, ptypes, varargs);
    }

llvm::FunctionType* LLVMBackend::BuildCFlatSRetFunctionType(
    const TypeAndValue& retType, const std::vector<TypeAndValue>& params,
    bool varargs, const AbiRecipe& recipe)
    {
        // The sret slot replaces the natural return, so an opaque return type is no blocker.
        auto* natural = GetFunctionType(retType, params, varargs, false,
                                        recipe.retSlot.kind == AbiSlot::SRetReturn);
        std::vector<llvm::Type*> ptypes;
        ptypes.reserve(natural->getNumParams() + 1);
        size_t naturalIndex = 0;
        for (size_t i = 0; i < params.size(); ++i)
        {
            const AbiSlot& slot = recipe.paramSlots[i];
            if (slot.kind == AbiSlot::ByVal)
                ptypes.push_back(cflat_llvm::PointerTo(slot.structTy));
            else
                ptypes.push_back(natural->getParamType((unsigned)naturalIndex));
            ++naturalIndex;
            if (ParameterCarriesRawArrayCount(params[i]))
                ptypes.push_back(natural->getParamType((unsigned)naturalIndex++));
        }
        const unsigned sretIndex = SRetArgIndex(recipe);
        if (sretIndex > ptypes.size())
        {
            LogError("cannot build CFlat sret function type: invalid hidden return slot index");
            return llvm::FunctionType::get(natural->getReturnType(), ptypes, varargs);
        }
        llvm::Type* returnType = natural->getReturnType();
        if (recipe.retSlot.kind == AbiSlot::SRetReturn)
        {
            ptypes.insert(ptypes.begin() + sretIndex,
                cflat_llvm::PointerTo(recipe.retSlot.structTy));
            returnType = builder->getVoidTy();
        }
        return llvm::FunctionType::get(returnType, ptypes, varargs);
}

void LLVMBackend::ApplyAbiAttributes(llvm::Function* fn, const AbiRecipe& recipe)
{
        unsigned attrIdx = 0; // LLVM param attribute indices are 0-based on the function's actual param list
        if (recipe.retSlot.kind == AbiSlot::SRetReturn)
        {
            const unsigned sretIdx = SRetArgIndex(recipe);
            fn->addParamAttr(sretIdx, llvm::Attribute::getWithStructRetType(*context, recipe.retSlot.structTy));
            fn->addParamAttr(sretIdx, llvm::Attribute::NoAlias);
            if (recipe.retSlot.align > 0)
                fn->addParamAttr(sretIdx, llvm::Attribute::getWithAlignment(*context, llvm::Align(recipe.retSlot.align)));
            if (sretIdx == 0) ++attrIdx;
        }
        for (size_t i = 0; i < recipe.paramSlots.size(); ++i)
        {
            const AbiSlot& s = recipe.paramSlots[i];
            if (i == 1 && SRetArgIndex(recipe) == 1) ++attrIdx;   // skip the sret slot behind `this`
            if (s.kind == AbiSlot::ByVal)
            {
                // Clang's Indirect for a caller-owned temp is a BARE pointer: byval would tell
                // LLVM to copy the object again, and for a nontrivial type that copy is illegal.
                if (s.indirectByVal)
                    fn->addParamAttr(attrIdx, llvm::Attribute::getWithByValType(*context, s.structTy));
                if (s.align > 0)
                    fn->addParamAttr(attrIdx, llvm::Attribute::getWithAlignment(*context, llvm::Align(s.align)));
            }
            else if (s.kind == AbiSlot::Direct)
            {
                if (s.signExt) fn->addParamAttr(attrIdx, llvm::Attribute::SExt);
                if (s.zeroExt) fn->addParamAttr(attrIdx, llvm::Attribute::ZExt);
            }
            attrIdx += SlotLLVMParamCount(s); // CoercePair expands to two LLVM params
        }
    }

// C ABI: the CALLER extends a sub-32-bit integer argument and a clang -O2 callee relies on it
// (Apple arm64: no re-extend; a `short` -2 would be read as 65534 without signext). Mirrors clang
// per target: Darwin and x86_64 non-Windows extend everything, Windows only bool, aarch64 Linux
// nothing. Body-less declarations get params + return; a CFlat extern DEFINITION keeps only the
// return attribute (see NoteCFlatExternBody: its params stay plain for function<> callers).
LLVMBackend::NarrowIntExtPolicy LLVMBackend::GetNarrowIntExtPolicy() const
{
        if (targetWindows_)
            return NarrowIntExtPolicy::BoolOnly;
        if (!targetMacOS_)
        {
            llvm::Triple triple = module->getTargetTriple().str().empty()
                ? llvm::Triple(llvm::sys::getProcessTriple()) : llvm::Triple(module->getTargetTriple());
            if (triple.isAArch64())
                return NarrowIntExtPolicy::None;
        }
        return NarrowIntExtPolicy::All;
}

// Call-site signext/zeroext for a thin `function<>` C ABI call. The return slot and each narrow
// parameter use the C signature's target policy; paramLlvmIndex maps lowered indices to types.
void LLVMBackend::ApplyNarrowIntExtCallAttrs(llvm::CallBase* call,
        const std::vector<std::pair<unsigned, TypeAndValue>>& params,
        const TypeAndValue* returnType)
{
        const NarrowIntExtPolicy policy = GetNarrowIntExtPolicy();
        if (policy == NarrowIntExtPolicy::None)
            return;
        if (returnType != nullptr && !returnType->Pointer && !returnType->IsAlias)
        {
            TypeAndValue t = *returnType;
            if (t.Rare.get().EnumBacking.empty())
            {
                std::string backing = GetEnumBackingType(t.TypeName);
                if (!backing.empty() || t.Rare.engaged()) t.Rare.mut().EnumBacking = std::move(backing);
            }
            llvm::Type* ty = call->getType();
            if (ty->isIntegerTy() && ty->getIntegerBitWidth() < 32
                && (policy == NarrowIntExtPolicy::All || t.TypeName == "bool"))
                call->addRetAttr((t.IsUnsignedInteger() != -1 || t.TypeName == "bool")
                    ? llvm::Attribute::ZExt : llvm::Attribute::SExt);
        }
        for (auto [idx, t] : params)
        {
            if (t.Pointer || t.IsAlias || idx >= call->arg_size()) continue;
            // A function-pointer param records only the enum's name; its signedness is the backing's.
            if (t.Rare.get().EnumBacking.empty())
            {
                std::string backing = GetEnumBackingType(t.TypeName);
                if (!backing.empty() || t.Rare.engaged()) t.Rare.mut().EnumBacking = std::move(backing);
            }
            llvm::Type* ty = call->getArgOperand(idx)->getType();
            if (!ty->isIntegerTy() || ty->getIntegerBitWidth() >= 32) continue;
            if (policy == NarrowIntExtPolicy::BoolOnly && t.TypeName != "bool") continue;
            call->addParamAttr(idx, (t.IsUnsignedInteger() != -1 || t.TypeName == "bool")
                ? llvm::Attribute::ZExt : llvm::Attribute::SExt);
        }
}

void LLVMBackend::ApplyNarrowIntExtAttrs(llvm::Function* fn, const TypeAndValue& returnType,
                                         const std::vector<TypeAndValue>& arguments,
                                         const AbiRecipe* recipe)
{
        const NarrowIntExtPolicy policy = GetNarrowIntExtPolicy();
        if (policy == NarrowIntExtPolicy::None)
            return;
        auto* fnType = fn->getFunctionType();
        auto extAttr = [](const TypeAndValue& t) {
            return (t.IsUnsignedInteger() != -1 || t.TypeName == "bool")
                ? llvm::Attribute::ZExt : llvm::Attribute::SExt;
        };
        auto wanted = [&](llvm::Type* ty, const TypeAndValue& t) {
            if (t.Pointer || t.IsAlias || !ty->isIntegerTy() || ty->getIntegerBitWidth() >= 32)
                return false;
            return policy == NarrowIntExtPolicy::All || t.TypeName == "bool";
        };
        const bool retDirect = recipe == nullptr || recipe->retSlot.kind == AbiSlot::Direct;
        if (retDirect && wanted(fnType->getReturnType(), returnType))
            fn->addRetAttr(extAttr(returnType));
        if (recipe == nullptr)
        {
            if (fnType->getNumParams() == arguments.size())
                for (size_t i = 0; i < arguments.size(); ++i)
                    if (wanted(fnType->getParamType((unsigned)i), arguments[i]))
                        fn->addParamAttr((unsigned)i, extAttr(arguments[i]));
            return;
        }
        if (recipe->paramSlots.size() != arguments.size())
            return;
        // Same LLVM parameter index walk as ApplyAbiAttributes.
        unsigned attrIdx = 0;
        if (recipe->retSlot.kind == AbiSlot::SRetReturn && SRetArgIndex(*recipe) == 0) ++attrIdx;
        for (size_t i = 0; i < recipe->paramSlots.size(); ++i)
        {
            const AbiSlot& s = recipe->paramSlots[i];
            if (i == 1 && SRetArgIndex(*recipe) == 1) ++attrIdx;
            if (s.kind == AbiSlot::Direct && !s.signExt && !s.zeroExt
                && attrIdx < fnType->getNumParams() && wanted(fnType->getParamType(attrIdx), arguments[i]))
                fn->addParamAttr(attrIdx, extAttr(arguments[i]));
            attrIdx += SlotLLVMParamCount(s);
        }
}

unsigned LLVMBackend::SlotLLVMParamCount(const AbiSlot& s)
{
        const unsigned count = s.countAfter ? 1u : 0u;
        if (s.kind == AbiSlot::CoercePair) return 2u + count;
        if (s.kind == AbiSlot::Ignore)     return 0u;
        if (s.kind == AbiSlot::CoerceFlat) return s.coerceStructTy->getNumElements() + count;
        return 1u + count;
    }

// A file-scope `main` with an entry-point signature IS the program entry point, so it keeps its
// unmangled linkage symbol even without `extern` - otherwise the linker reports undefined _main.
static bool IsImplicitEntryMain(const std::string& functionName,
                                const LLVMBackend::TypeAndValue& returnType,
                                const std::vector<LLVMBackend::TypeAndValue>& arguments,
                                bool isMethod, bool varargs)
{
        if (functionName != "main" || isMethod || varargs) return false;
        if (returnType.Pointer || returnType.IsInterface || returnType.IsMove || returnType.IsAlias) return false;
        if (returnType.TypeName != "int" && returnType.TypeName != "i32") return false;
        if (arguments.empty()) return true;
        if (arguments.size() != 2) return false;
        const auto& a0 = arguments[0];
        const auto& a1 = arguments[1];
        if (a0.Pointer || (a0.TypeName != "int" && a0.TypeName != "i32")) return false;
        return a1.Pointer && a1.ElemPointer;
    }

/*
 * Rebuild the real FunctionType for every signature that was declared while one of its
 * by-value aggregates was still an opaque shell, now that the main pass has set that body.
 * Nothing here computes a layout: the signature is recomputed from the SAME completed
 * StructType the main pass built, and the provisional body-less declaration is replaced.
 */
/*
 * `r = f(a)` emitted with a by-value return becomes `f(sret slot, a); r = load slot`. An invoke
 * keeps its destinations; the load goes at the head of its private continuation block.
 */
llvm::CallBase* LLVMBackend::RewriteCallToSret(llvm::CallBase* call, llvm::FunctionType* newType,
                                               llvm::Value* callee, unsigned sretIndex,
                                               llvm::Type* structTy, uint64_t align)
{
        align = std::max(align, GetEffectiveAlignmentForType(
            llvm::cast<llvm::StructType>(structTy)->getName().str(), structTy));
        auto* invoke = llvm::dyn_cast<llvm::InvokeInst>(call);
        if (invoke != nullptr && invoke->getNormalDest()->getSinglePredecessor() == nullptr)
            return nullptr;
        auto* caller = call->getFunction();
        llvm::IRBuilder<> entry(&caller->getEntryBlock(),
                                caller->getEntryBlock().getFirstInsertionPt());
        // A by-value member still a shell: no layout query yet (LLVM caches the first one).
        const bool unsized = !structTy->isSized();
        llvm::AllocaInst* slot = nullptr;
        if (unsized)
        {
            slot = new llvm::AllocaInst(structTy, module->getDataLayout().getAllocaAddrSpace(),
                                        nullptr, llvm::Align(1), "sret.repair",
                                        entry.GetInsertPoint());
            RecordUnsizedAlignFixup(slot, structTy);
        }
        else
            slot = entry.CreateAlloca(structTy, nullptr, "sret.repair");
        if (align != 0) slot->setAlignment(llvm::Align(align));
        std::vector<llvm::Value*> args(call->arg_begin(), call->arg_end());
        args.insert(args.begin() + std::min<size_t>(sretIndex, args.size()), slot);
        llvm::IRBuilder<> rb(call);
        llvm::CallBase* fixed = invoke != nullptr
            ? static_cast<llvm::CallBase*>(rb.CreateInvoke(newType, callee,
                  invoke->getNormalDest(), invoke->getUnwindDest(), args))
            : static_cast<llvm::CallBase*>(rb.CreateCall(newType, callee, args));
        fixed->setCallingConv(call->getCallingConv());
        fixed->addParamAttr(sretIndex, llvm::Attribute::getWithStructRetType(*context, structTy));
        llvm::IRBuilder<> lb(invoke != nullptr ? &*invoke->getNormalDest()->getFirstInsertionPt()
                                               : static_cast<llvm::Instruction*>(call));
        llvm::LoadInst* value = unsized ? lb.CreateAlignedLoad(call->getType(), slot, llvm::Align(1))
                                        : lb.CreateLoad(call->getType(), slot);
        if (unsized) RecordUnsizedAlignFixup(value, call->getType());
        for (auto& site : opaqueReturnDiscardSites_)
            if (static_cast<llvm::Value*>(site.call) == call)
            {
                site.call = fixed;
                site.storage = slot;
            }
        call->replaceAllUsesWith(value);
        call->eraseFromParent();
        return fixed;
    }

void LLVMBackend::RecordUnsizedAlignFixup(llvm::Instruction* inst, llvm::Type* type)
{
    unsizedAlignFixups_.emplace_back(llvm::WeakVH(inst), type);
}

void LLVMBackend::ApplyUnsizedAlignFixups()
{
    std::erase_if(unsizedAlignFixups_, [this](auto& fixup) {
        auto* inst = llvm::dyn_cast_or_null<llvm::Instruction>(static_cast<llvm::Value*>(fixup.first));
        if (inst == nullptr) return true;
        if (!fixup.second->isSized()) return false;
        const llvm::Align align = module->getDataLayout().getABITypeAlign(fixup.second);
        if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(inst)) alloca->setAlignment(align);
        else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(inst)) load->setAlignment(align);
        else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(inst)) store->setAlignment(align);
        return true;
    });
}

void LLVMBackend::RecordOpaqueReturnCall(llvm::Value* value, const std::string& typeName,
                                         const std::string& functionName)
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
        auto* st = call == nullptr ? nullptr : llvm::dyn_cast<llvm::StructType>(call->getType());
        if (st == nullptr || !st->isOpaque()) return;
        for (const auto& site : opaqueReturnDiscardSites_)
            if (static_cast<llvm::Value*>(site.call) == call) return;
        opaqueReturnDiscardSites_.push_back(
            { llvm::WeakTrackingVH(call), nullptr, typeName, functionName, false, false, false, false,
              sourceFileName, currentLine, currentColumn });
    }

void LLVMBackend::MarkOpaqueReturnDiscard(llvm::Value* value, const std::string& functionName,
                                          bool bare)
{
        // The walk only updates recorded sites; with none it would allocate and visit for nothing.
        if (opaqueReturnDiscardSites_.empty()) return;
        std::vector<llvm::Value*> work{ value };
        std::unordered_set<llvm::Value*> visited;
        while (!work.empty())
        {
            llvm::Value* current = work.back();
            work.pop_back();
            if (current == nullptr || !visited.insert(current).second) continue;
            for (auto& site : opaqueReturnDiscardSites_)
                if (static_cast<llvm::Value*>(site.call) == current
                    || static_cast<llvm::Value*>(site.storage) == current)
                {
                    site.discarded = true;
                    site.bare = site.bare || bare;
                    if (site.functionName.empty() || site.functionName == "<call>")
                        site.functionName = functionName;
                }
            if (llvm::isa<llvm::CallBase>(current)) continue;
            if (auto* user = llvm::dyn_cast<llvm::User>(current))
                for (llvm::Value* operand : user->operand_values()) work.push_back(operand);
        }
    }

void LLVMBackend::MarkOpaqueReturnBorrow(llvm::Value* value)
{
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
        llvm::Value* slot = load != nullptr ? load->getPointerOperand() : value;
        for (auto& site : opaqueReturnDiscardSites_)
            if (static_cast<llvm::Value*>(site.call) == value
                || (slot != nullptr && static_cast<llvm::Value*>(site.storage) == slot))
                site.borrowed = true;
    }

void LLVMBackend::RepairOpaqueReturnDiscardSites()
{
        auto parked = std::move(opaqueReturnDiscardSites_);
        opaqueReturnDiscardSites_.clear();
        for (auto& site : parked)
        {
            auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(
                static_cast<llvm::Value*>(site.call));
            if (call == nullptr) continue;
            auto* structTy = llvm::dyn_cast<llvm::StructType>(GetType(
                TypeAndValue{ .TypeName = site.typeName }));
            if (structTy == nullptr || structTy->isOpaque())
            {
                opaqueReturnDiscardSites_.push_back(std::move(site));
                continue;
            }
            if ((!site.discarded && !site.borrowed) || site.fixupFailed) continue;
            // A bare drop of an owning type reports at once; destroying waits for the whole type.
            const bool owning = IsOwningValueType(site.typeName);
            if (!opaqueReturnsFinal_ && !(owning && site.bare))
            {
                opaqueReturnDiscardSites_.push_back(std::move(site));
                continue;
            }
            if (!owning) continue;
            if (site.borrowed)
            {
                // The temporary's destructor was unknown at the call: never drop it silently.
                ReportingFileScope reportScope(this, site.file, site.line, site.column);
                LogError(std::format("type '{}' is incomplete here, so it cannot be passed by value or returned",
                    SpellType(*this, TypeAndValue{ .TypeName = site.typeName })));
                continue;
            }
            if (site.bare)
            {
                ReportingFileScope reportScope(this, site.file, site.line, site.column);
                LogError(std::format(
                    "owning return value of '{}' must not be discarded; bind it, move it, delete it, "
                    "pass it on, or discard it explicitly with '_ ='",
                    site.functionName.empty() ? "<call>" : site.functionName));
                continue;
            }

            llvm::Value* storage = site.storage;
            llvm::Value* result = nullptr;
            if (storage == nullptr)
            {
                result = call;
                auto* caller = call->getFunction();
                llvm::IRBuilder<> entry(&caller->getEntryBlock(),
                    caller->getEntryBlock().getFirstInsertionPt());
                auto* alloca = entry.CreateAlloca(structTy, nullptr, "discarded.opaque.return");
                alloca->setAlignment(llvm::Align(GetEffectiveAlignmentForType(
                    site.typeName, structTy)));
                storage = alloca;
            }
            auto* dtor = GetOrCreateFullDestructor(site.typeName);
            if (dtor == nullptr) continue;
            llvm::IRBuilder<> cleanup(*context);
            if (auto* invoke = llvm::dyn_cast<llvm::InvokeInst>(call))
                cleanup.SetInsertPoint(invoke->getNormalDest(),
                    invoke->getNormalDest()->getFirstInsertionPt());
            else
                cleanup.SetInsertPoint(call->getParent(), std::next(call->getIterator()));
            if (call->getDebugLoc())
                cleanup.SetCurrentDebugLocation(call->getDebugLoc());
            else if (auto* subprogram = call->getFunction()->getSubprogram())
                cleanup.SetCurrentDebugLocation(llvm::DILocation::get(
                    *context, subprogram->getLine(), 0, subprogram));
            if (result != nullptr) cleanup.CreateStore(result, storage);
            cleanup.CreateCall(dtor->getFunctionType(), dtor, { storage });
        }
    }

void LLVMBackend::RepairOpaqueReturnIndirectCalls()
{
        if (opaqueReturnIndirectCalls_.empty()) return;
        auto parked = std::move(opaqueReturnIndirectCalls_);
        opaqueReturnIndirectCalls_.clear();
        for (auto& entry : parked)
        {
            auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(
                static_cast<llvm::Value*>(entry.call));
            if (call == nullptr) continue;
            auto* structTy = llvm::dyn_cast<llvm::StructType>(call->getType());
            if (structTy == nullptr) continue;
            if (structTy->isOpaque())
            {
                opaqueReturnIndirectCalls_.push_back(std::move(entry));
                continue;
            }
            if (!ReturnsViaInPlaceSret(entry.typeName)) continue; // completed trivially: as emitted
            // The function value's invoker takes the slot first (see CreateIndirectCall).
            std::vector<llvm::Type*> params = call->getFunctionType()->params();
            params.insert(params.begin(), cflat_llvm::PointerTo(structTy));
            auto* newType = llvm::FunctionType::get(builder->getVoidTy(), params, false);
            const uint64_t align = module->getDataLayout().getABITypeAlign(structTy).value();
            if (RewriteCallToSret(call, newType, call->getCalledOperand(), 0, structTy, align)
                == nullptr)
            {
                for (auto& site : opaqueReturnDiscardSites_)
                    if (static_cast<llvm::Value*>(site.call) == call) site.fixupFailed = true;
                LogError(std::format(
                    "a call through a function value returning '{}' was emitted before that type "
                    "was complete, so its calling convention cannot be repaired. Define the type "
                    "before the call.",
                    SpellType(*this, TypeAndValue{ .TypeName = entry.typeName })));
            }
        }
    }

void LLVMBackend::FlushPendingFunctionDeclarations(bool force)
{
        if (!unsizedAlignFixups_.empty()) ApplyUnsizedAlignFixups();
        RepairOpaqueReturnIndirectCalls();
        if (flushingPendingDeclarations_) return;
        if (pendingFunctionDeclarations_.empty() || (!force && PendingDeclarationsUnchanged()))
        {
            RepairOpaqueReturnDiscardSites();
            return;
        }
        flushingPendingDeclarations_ = true;
        auto parked = std::move(pendingFunctionDeclarations_);
        pendingFunctionDeclarations_.clear();
        // Each declaration is re-derived under the alias frames it was parked with; the flush
        // caller's frames (possibly another aggregate's body) are restored by the guard on every
        // exit, including a LogError throw that a file-scope expect_error catches.
        {
            AliasStackParkGuard callerFrames(this);
            struct FlushFlagReset
            {
                bool& flag;
                ~FlushFlagReset() { flag = false; }
            } flushFlagReset{ flushingPendingDeclarations_ };
            // `next` is one past the declaration being processed. A LogError unwinding the loop
            // re-parks the `kept` blocked prefix and the unprocessed suffix; the failing one is dropped.
            size_t next = 0;
            size_t kept = 0;
            const bool sameNames = SameNamesAsLastFlush();
            struct ReparkUnprocessed
            {
                PendingDeclarationList& parked;
                const size_t& next;
                const size_t& kept;
                PendingDeclarationList& pending;
                ~ReparkUnprocessed()
                {
                    for (size_t i = 0; i < kept; ++i) pending.push_back(std::move(parked[i]));
                    for (size_t i = next; i < parked.size(); ++i) pending.push_back(std::move(parked[i]));
                }
            } reparkUnprocessed{ parked, next, kept, pendingFunctionDeclarations_ };
            // Usually nothing became complete, and the whole list goes back as it is.
            while (kept < parked.size())
            {
                next = kept + 1;
                if (!PendingDeclarationIsBlocked(*parked[kept], sameNames)) break;
                ++kept;
            }
            if (kept == parked.size() && pendingFunctionDeclarations_.empty())
            {
                pendingFunctionDeclarations_ = std::move(parked);
                parked.clear();
            }
            else
            {
                pendingFunctionDeclarations_.reserve(parked.size());
                for (size_t i = 0; i < kept; ++i)
                    pendingFunctionDeclarations_.push_back(std::move(parked[i]));
            }
            next = parked.empty() ? 0 : kept;
            kept = 0;
            while (next < parked.size())
            {
                auto& d = *parked[next++];
                // Still incomplete: park it again, untouched.
                if (PendingDeclarationIsBlocked(d, sameNames))
                {
                    pendingFunctionDeclarations_.push_back(std::move(parked[next - 1]));
                    continue;
                }

                AbiRecipe recipe;
                bool useRecipe = false;
                if (d.External)
                {
                    const TypeAndValue abiRet = ExternAbiReturnShape(d.ReturnType, !d.IsCxx);
                    recipe = ComputeAbiRecipe(abiRet, d.Arguments);
                    if (!abiRet.Pointer && !abiRet.IsAlias
                        && ReturnsViaCxxSret(abiRet.TypeName))
                    {
                        auto cxxReturn = ComputeCxxReturnAbiRecipe(abiRet, d.Arguments);
                        if (cxxReturn.retSlot.kind == AbiSlot::SRetReturn)
                        {
                            recipe.retSlot = cxxReturn.retSlot;
                            recipe.hasLowering = true;
                        }
                    }
                    useRecipe = recipe.hasLowering;
                }
                else
                {
                    recipe = ComputeCxxReturnAbiRecipe(d.ReturnType, d.Arguments);
                    if (IsNativeValueConstructor(d.FunctionName, d.ReturnType, d.Arguments))
                        recipe = NativeValueConstructorRecipe(d.ReturnType, d.Arguments);
                    useRecipe = recipe.hasLowering;
                }
                const bool cflatAbiLowering = !d.External && recipe.hasLowering;
                llvm::FunctionType* wanted = useRecipe
                    ? (cflatAbiLowering
                        ? BuildCFlatSRetFunctionType(d.ReturnType, d.Arguments, d.Varargs, recipe)
                        : BuildExternFunctionType(d.ReturnType, d.Arguments, d.Varargs, recipe))
                    : GetFunctionType(d.ReturnType, d.Arguments, d.Varargs, d.External);

                llvm::Function* provisional = module->getFunction(d.MangledName);
                if (provisional == nullptr || wanted == nullptr) continue;
                if (provisional->getFunctionType() == wanted)
                {
                    // The LLVM type already matches, but the parked declaration handed its call
                    // sites an empty recipe: a call emitted before this flush passes the struct by
                    // value. Publish the recipe that describes this type for the calls after it.
                    auto it = functionTable.find(d.FunctionName);
                    if (it != functionTable.end())
                        for (auto& sym : it->second)
                            if (sym.UniqueName == d.MangledName) sym.Recipe = recipe;
                    continue;
                }
                // users() asserts while --check keeps the cached core module lazy; a proto this
                // compile created has no use in a lazy core body, so it reads materialized uses.
                if (!d.ProtoCreatedHere) MaterializeCoreIfLazy();
                // Taking the address (`fp = f`) is ABI-neutral under opaque pointers. A direct call
                // emitted against the provisional type is repaired only when the one change is a
                // classified return turning into sret (the parameter list is otherwise identical).
                std::vector<llvm::CallBase*> directCalls;
                bool unrepairableCall = false;
                auto markFixupFailed = [this](llvm::CallBase* call) {
                    for (auto& site : opaqueReturnDiscardSites_)
                        if (static_cast<llvm::Value*>(site.call) == call) site.fixupFailed = true;
                };
                // A function-value shim (`fp = f`) forwards with the provisional signature; it is
                // rebuilt against the repaired one below.
                llvm::Function* oldShim = module->getFunction("__shim_" + d.MangledName);
                const bool sretOnlyChange = useRecipe && cflatAbiLowering
                    && recipe.retSlot.kind == AbiSlot::SRetReturn
                    && wanted->getReturnType()->isVoidTy()
                    && wanted->getNumParams() == provisional->getFunctionType()->getNumParams() + 1
                    && !provisional->getFunctionType()->getReturnType()->isVoidTy();
                for (auto* user : provisional->materialized_users())
                    if (auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                        call != nullptr && call->getCalledOperand() == provisional
                        && (oldShim == nullptr || call->getFunction() != oldShim))
                    {
                        const bool privateCont = !llvm::isa<llvm::InvokeInst>(call)
                            || llvm::cast<llvm::InvokeInst>(call)->getNormalDest()
                                   ->getSinglePredecessor() != nullptr;
                        if (!sretOnlyChange || !privateCont)
                        {
                            unrepairableCall = true;
                            markFixupFailed(call);
                        }
                        else directCalls.push_back(call);
                    }
                if (FunctionHasDefinition(provisional) || unrepairableCall)
                {
                    if (FunctionHasDefinition(provisional))
                        for (auto* user : provisional->materialized_users())
                            if (auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                                call != nullptr && call->getCalledOperand() == provisional)
                                markFixupFailed(call);
                    LogError(std::format(
                        "'{}' was used before the by-value type in its signature was complete, so its "
                        "calling convention cannot be repaired. Define that type before the signature.",
                        SpellFunctionSymbol(*this, d.FunctionName)));
                    continue;
                }

                auto conv = provisional->getCallingConv();
                provisional->setName(d.MangledName + ".provisional");
                llvm::Function* repaired = createFunctionProto(d.MangledName, wanted);
                repaired->setCallingConv(conv);
                if (useRecipe)
                    ApplyAbiAttributes(repaired, recipe);
                if (oldShim != nullptr)
                {
                    oldShim->deleteBody();
                    oldShim->setName("__shim_" + d.MangledName + ".provisional");
                }
                for (auto* call : directCalls)
                    RewriteCallToSret(call, wanted, repaired, SRetArgIndex(recipe),
                                      recipe.retSlot.structTy, recipe.retSlot.align);
                provisional->replaceAllUsesWith(repaired);
                provisional->eraseFromParent();

                auto it = functionTable.find(d.FunctionName);
                if (it != functionTable.end())
                    for (auto& sym : it->second)
                        if (sym.UniqueName == d.MangledName)
                        {
                            sym.Function = repaired;
                            RecordFunctionSymbols(d.FunctionName);
                            sym.Recipe = recipe;
                        }
                if (oldShim != nullptr)
                {
                    oldShim->replaceAllUsesWith(GetOrCreateFunctionShim(repaired));
                    oldShim->eraseFromParent();
                }
            }
        }
        lastPendingFlush_ = CurrentPendingFlushState();
        pendingBlockers_.clear();
        pendingBlockers_.reserve(pendingFunctionDeclarations_.size());
        for (const auto& d : pendingFunctionDeclarations_) pendingBlockers_.push_back(d->BlockingType);
        std::ranges::sort(pendingBlockers_);
        pendingBlockers_.erase(std::unique(pendingBlockers_.begin(), pendingBlockers_.end()), pendingBlockers_.end());
        RepairOpaqueReturnDiscardSites();
    }

// Module end: nothing else will complete these aggregates. A provisional declaration that is
// actually used from here on would carry the wrong ABI, so report it instead.
void LLVMBackend::ReportUnresolvedProvisionalDeclarations()
{
        opaqueReturnsFinal_ = true;
        FlushPendingFunctionDeclarations();
        auto leftovers = std::move(pendingFunctionDeclarations_);
        pendingFunctionDeclarations_.clear();
        for (const auto& leftover : leftovers)
        {
            const PendingFunctionDeclaration& d = *leftover;
            llvm::Function* fn = module ? module->getFunction(d.MangledName) : nullptr;
            if (fn == nullptr || (!FunctionHasDefinition(fn) && fn->materialized_use_empty())) continue;
            auto* incomplete = FindIncompleteByValueAggregate(d.ReturnType, d.Arguments, d.External);
            // Parked only for an undecided ctor ABI: the by-value declaration stands.
            if (incomplete == nullptr
                && InPlacePendingAggregate(d.ReturnType, d.Arguments) != nullptr)
                continue;
            LogError(std::format(
                "type '{}' is never completed, so '{}' cannot take it by value. "
                "Define the type's body, or pass it by pointer.",
                incomplete != nullptr
                    ? SpellType(*this, TypeAndValue{ .TypeName = incomplete->getName().str() })
                    : std::string("<unknown>"),
                SpellFunctionSymbol(*this, d.FunctionName)));
        }
    }

void LLVMBackend::CreateFunctionDeclaration(const std::string& functionName, const LLVMBackend::TypeAndValue& returnType, const std::vector<LLVMBackend::TypeAndValue>& arguments, bool external, bool varargs, bool returnsOwned, bool isMethod, CallingConv callConv, const std::string& linkageName, bool isCxx, bool isNoexcept, int cxxRefQualifier, bool isDeleted)
{
        // ForwardRefScanner registers signatures before any struct BODY exists. An opaque
        // by-value aggregate has no legal FunctionType yet, so the declaration is emitted with a
        // PROVISIONAL signature and re-derived by FlushPendingFunctionDeclarations once the main
        // pass sets the real body. Registration order in functionTable is unchanged.
        bool provisional = FindIncompleteByValueAggregate(returnType, arguments, external, external && !isCxx) != nullptr;
        // An in-place native ctor returns through its sret slot, which needs no layout: only a
        // by-value parameter keeps it provisional, so a member built before its type is complete
        // still gets the slot (`Outer { Inner i = default; }` declared before Inner).
        if (provisional && !external && IsNativeValueConstructor(functionName, returnType, arguments))
            provisional = FindIncompleteByValueAggregate(TypeAndValue{ .TypeName = "void" }, arguments,
                external, false) != nullptr;
        if (!external && InPlacePendingAggregate(returnType, arguments) != nullptr) provisional = true;

        if (external)
        {
            auto it = functionTable.find(functionName);
            if (it != functionTable.end())
            {
                std::erase_if(it->second, [](const FunctionSymbol& sym) {
                    return sym.IsCInteropAlias;
                });
            }
        }

        // For extern C declarations, compute an ABI recipe so struct-by-value params/returns
        // are lowered (coerce-to-int / byval / sret) per the Win64 or Win32 MSVC ABI. If the
        // recipe has no lowering (scalar/pointer only) the existing GetFunctionType path is used.
        // An extern 'alias' is a CFlat-side borrow contract; the C ABI lowering is the plain return.
        const TypeAndValue abiRet = ExternAbiReturnShape(returnType, external && !isCxx);
        AbiRecipe recipe;
        bool useRecipe = false;
        // A C++ declaration carries clang's OWN arrangement; C keeps the size heuristic. A plan
        // clang could not express is reported by BuildAbiRecipeFromClangPlan and the declaration
        // is dropped rather than emitted with a guessed lowering.
        const cflat_cinterop::RawAbi* cxxPlan = pendingCxxAbi_;
        pendingCxxAbi_ = nullptr;
        if (external && !provisional && cxxPlan != nullptr && cxxPlan->valid)
        {
            if (!BuildAbiRecipeFromClangPlan(functionName, *cxxPlan, returnType, arguments, recipe))
                return;
            useRecipe = recipe.hasLowering;
        }
        else if (external && !provisional)
        {
            recipe = ComputeAbiRecipe(abiRet, arguments);
            if (!abiRet.Pointer && !abiRet.IsAlias
                && ReturnsViaCxxSret(abiRet.TypeName))
            {
                auto cxxReturn = ComputeCxxReturnAbiRecipe(abiRet, arguments);
                if (cxxReturn.retSlot.kind == AbiSlot::SRetReturn)
                {
                    recipe.retSlot = cxxReturn.retSlot;
                    recipe.hasLowering = true;
                }
            }
            useRecipe = recipe.hasLowering;
        }
        else if (!external && !provisional)
        {
            recipe = ComputeCxxReturnAbiRecipe(returnType, arguments);
            if (IsNativeValueConstructor(functionName, returnType, arguments))
                recipe = NativeValueConstructorRecipe(returnType, arguments);
            useRecipe = recipe.hasLowering;
        }

        const bool cflatAbiLowering = !external && recipe.hasLowering;
        const bool cflatSretReturn = cflatAbiLowering
            && recipe.retSlot.kind == AbiSlot::SRetReturn;
        llvm::FunctionType* functionType = cflatAbiLowering
            ? BuildCFlatSRetFunctionType(abiRet, arguments, varargs, recipe)
            : (useRecipe
                ? BuildExternFunctionType(abiRet, arguments, varargs, recipe)
                : GetFunctionType(abiRet, arguments, varargs, external, provisional));

        // Whole-signature cross-check against clang's own llvm::FunctionType for the callee.
        // Any difference means the lowering above does not match the real ABI - refuse rather
        // than emit a call the C++ side will misread.
        if (recipe.fromClang && !cxxPlan->fnTypeText.empty())
        {
            std::string built = cflat_llvm::StructuralTypeText(functionType);
            if (built != cxxPlan->fnTypeText)
            {
                if (cxxAbiMismatchSink_ != nullptr)
                {
                    *cxxAbiMismatchSink_ = std::format(
                        "does not lower to clang's calling convention (cflat built '{}', "
                        "clang expects '{}')", built, cxxPlan->fnTypeText);
                    return;
                }
                LogError(std::format("C++ function '{}' does not lower to clang's calling "
                                     "convention (cflat built '{}', clang expects '{}')",
                                     functionName, built, cxxPlan->fnTypeText));
                return;
            }
        }
        // Only a `main` declared in the root translation unit is the program entry point -
        // an imported library's own `main` must mangle normally or it collides with the app's.
        bool entryMain = !external && currentSourceFilePath_ == analyzedRootPath_
            && IsImplicitEntryMain(functionName, returnType, arguments, isMethod, varargs);
        std::string mangledName = external ? (linkageName.empty() ? functionName : linkageName)
                                 : entryMain ? functionName
                                             : ComputeMangledName(functionName, returnType, arguments, varargs);

        if (llvm::Function* existing = module->getFunction(mangledName))
        {
            // A repeat declaration under the same lookup name is a no-op. A *different*
            // lookup name for an already-emitted linkage symbol (core's os.windows.Sleep
            // and a header-imported bare Sleep) still registers below, reusing the
            // existing llvm::Function via getOrInsertFunction.
            // A PROVISIONAL signature is a placeholder either side, so a width comparison
            // against it means nothing - keep the plain no-op for those.
            bool existingProvisional = provisional;
            for (const auto& d : pendingFunctionDeclarations_)
                if (d->MangledName == mangledName) existingProvisional = true;

            auto sameTypeAndValue = [](const TypeAndValue& a, const TypeAndValue& b) {
                return a.TypeName == b.TypeName && a.Pointer == b.Pointer
                    && a.ElemPointer == b.ElemPointer && a.PointerDepth == b.PointerDepth
                    && a.IsFunctionPointer == b.IsFunctionPointer && a.IsAlias == b.IsAlias
                    && a.IsMove == b.IsMove && a.IsRvalueRef == b.IsRvalueRef;
            };
            for (auto& sym : functionTable[functionName])
                if (sym.UniqueName == mangledName)
                {
                    if (cxxRefQualifier != cflat_cinterop::CxxRefQualifierNone)
                        sym.CxxRefQualifier = cxxRefQualifier;
                    /*
                     * The repeat is a no-op only when it AGREES. A DIFFERENT extern signature
                     * under the same linkage name used to be dropped here in silence, so
                     * `extern void exit(u8 c);` next to core's `extern void exit(int status);`
                     * bound the int one and the declared u8 was never scored - the ruling
                     * "no implicit integer narrowing at a call argument" was bypassed by
                     * spelling. Fall through to the conflict diagnostic below instead.
                     */
                    bool sameSignature = sym.Parameters.size() == arguments.size()
                        && sameTypeAndValue(sym.ReturnType, returnType);
                    for (size_t i = 0; sameSignature && i < arguments.size(); ++i)
                        sameSignature = sameTypeAndValue(sym.Parameters[i], arguments[i]);
                    if (!external || existingProvisional
                        || (existing->getFunctionType() == functionType && sameSignature))
                    {
                        if (!CurrentSourceIsCoreLibrary() && (external || isCxx))
                            sym.IsCoreLibraryFunction = false;
                        return;
                    }
                    break;
                }

            // The linkage symbol already exists with a DIFFERENT signature. This happens
            // when a user `extern` collides with a core-library extern of the same name
            // (e.g. fwrite, declared in os.windows with 32-bit params). getOrInsertFunction
            // would hand back the existing function, so the new overload's calls coerce
            // args to the user's types but dispatch to the old callee - an LLVM "bad
            // signature" assert at codegen. Reject with a clear diagnostic instead.
            if (external && existing->getFunctionType() != functionType)
            {
                const std::string shownName = SpellFunctionSymbol(*this, functionName);
                const std::string declared  = SpellDeclaredSignature(returnType, arguments, varargs);
                const std::string existingSignature = SpellExistingLinkageSignature(mangledName, existing);

                // A prototype the user did not write: naming the .c/header is the only way to
                // point at it, and "rename your extern" is not a remedy the C route has.
                if (!cInteropDeclarationFile_.empty())
                {
                    // A C++ import declares a whole header's surface at once. One name whose
                    // linkage symbol is already bound to a different signature must be refused
                    // per symbol - reported when CFlat code calls it - not abort the import.
                    if (cxxAbiMismatchSink_ != nullptr)
                    {
                        *cxxAbiMismatchSink_ = std::format(
                            "collides with an existing linkage name declared as '{}' - this "
                            "declaration is '{}'. A linkage name binds one signature.",
                            existingSignature, declared);
                        return;
                    }
                    LogErrorMessage(
                        "conflicting declaration of extern '{}' from C import '{}': the linkage "
                        "name is already declared as '{}', but the C prototype is '{}'. Remove or "
                        "correct one of them - a linkage name binds one signature.",
                        { shownName, ShortenImportPathForDisplay(cInteropDeclarationFile_),
                          existingSignature, declared });
                    return;
                }

                // The file-I/O remedy is only true for the stdio names os.windows actually
                // republishes, so it lives in its own message rather than in every conflict.
                if (IsCoreFileIoLinkageName(mangledName))
                {
                    LogErrorMessage(
                        "conflicting declaration of extern '{}': the linkage name is already "
                        "declared as '{}', but this declaration is '{}'. Rename your extern, or "
                        "call the existing one - for file I/O use "
                        "os.windows.fopen/fread/fwrite/fclose.",
                        { shownName, existingSignature, declared });
                    return;
                }

                LogErrorMessage(
                    "conflicting declaration of extern '{}': the linkage name is already declared "
                    "as '{}', but this declaration is '{}'. Rename your extern, or call the "
                    "existing one.",
                    { shownName, existingSignature, declared });
                return;
            }
        }

        const bool protoCreatedHere = module->getFunction(mangledName) == nullptr;
        auto funcCallee = module->getOrInsertFunction(mangledName, functionType);
        llvm::Value* calleeValue = funcCallee.getCallee();

        if (llvm::Function* fn = llvm::dyn_cast<llvm::Function>(calleeValue))
        {
            if (callConv == CallingConv::Stdcall && platformValue == 32)
                fn->setCallingConv(llvm::CallingConv::X86_StdCall);
            else if (callConv == CallingConv::Cdecl)
                fn->setCallingConv(llvm::CallingConv::C);

            if (useRecipe)
                ApplyAbiAttributes(fn, recipe);
            // A valid C++ plan already carries clang's exact ext attributes (or none).
            if (external && !(cxxPlan != nullptr && cxxPlan->valid))
                ApplyNarrowIntExtAttrs(fn, returnType, arguments, useRecipe ? &recipe : nullptr);

            RecordExplicitCoreFunction(mangledName, false);
            auto& symList = functionTable[functionName];
            FunctionSymbol funcSym = {
                .UniqueName = mangledName,
                .SourceName = functionName,
                .Function = fn,
                .ReturnType = returnType,
                .Variadic = fn->isVarArg(),
                .External = external,
                .ReturnsOwned = returnsOwned,
                .ReturnsAlias = returnType.IsAlias, // 'alias' return: caller must not free the interior
                .IsMethod = isMethod,
                .IsCxx = isCxx,
                .IsCoreLibraryFunction = CurrentSourceIsCoreLibrary(),
                .IsDeleted = isDeleted,
                .IsNoexcept = isNoexcept,
                .Recipe = recipe,
                .CxxAbi = (cxxPlan != nullptr && recipe.fromClang) ? *cxxPlan : cflat_cinterop::RawAbi{},
            };
            funcSym.CxxRefQualifier = cxxRefQualifier;

            for (const auto& arg : arguments)
            {
                funcSym.Parameters.push_back(arg);
            }

            symList.push_back(std::move(funcSym));
            RecordLastFunctionSymbol(functionName);
            NoteViewFieldMoves(functionName, arguments);

            if (provisional)
                pendingFunctionDeclarations_.push_back(std::make_unique<PendingFunctionDeclaration>(PendingFunctionDeclaration{
                    .FunctionName = functionName,
                    .MangledName = mangledName,
                    .ReturnType = returnType,
                    .Arguments = arguments,
                    .External = external,
                    .Varargs = varargs,
                    .IsCxx = isCxx,
                    .ProtoCreatedHere = protoCreatedHere,
                    .AliasScope = aliasScopeStack_,
                }));
        }
    }

const LLVMBackend::FunctionSymbol* LLVMBackend::GetFunctionSymbol(llvm::Function* fn) const
{
        if (fn == nullptr)
            for (const auto& [_, symbols] : functionTable)
                for (const auto& symbol : symbols)
                    if (symbol.Function == nullptr) return &symbol;
        return FindSymbolForFunction(fn);
    }

void LLVMBackend::SetFunctionRequiredLocks(const std::string& functionName, std::vector<std::string> locks)
{
        auto it = functionTable.find(functionName);
        if (it != functionTable.end() && !it->second.empty())
            it->second.back().RequiredLocks = std::move(locks);
    }

static llvm::StructType* AsOpaqueStruct(llvm::Type* type)
{
        auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(type);
        return (structTy != nullptr && structTy->isOpaque()) ? structTy : nullptr;
    }

// LLVM rejects an unsized (opaque) PARAMETER type - isValidArgumentType - but accepts an
// opaque RETURN type, which stays correct on its own because setBody completes the very same
// StructType object. So only parameters ever need a stand-in.
static llvm::Type* SizedParamOrPlaceholder(llvm::Type* type, llvm::IRBuilder<>& b)
{
        return AsOpaqueStruct(type) != nullptr ? b.getInt8Ty() : type;
    }

llvm::Type* LLVMBackend::BuildThinFnPtrType(const TypeAndValue& tv) const
{
        std::vector<llvm::Type*> paramTypes;
        for (size_t i = 0; i < tv.Rare.get().FuncPtrParams.size(); ++i)
        {
            const auto& p = tv.Rare.get().FuncPtrParams[i];
            TypeAndValue pTV = FuncPtrParamAsTypeAndValue(p, i);
            if (ParameterIsAliasByPointer(pTV) || ParameterUsesInPlaceStorage(pTV)
                || (!p.Pointer && (IsForeignNontrivialCxxClass(p.TypeName)
                    || HasForeignNontrivialCxxField(p.TypeName))))
                paramTypes.push_back(cflat_llvm::PointerTo(GetType(pTV)));
            else
                paramTypes.push_back(SizedParamOrPlaceholder(GetType(pTV), *builder));
            if (ParameterCarriesRawArrayCount(pTV))
                paramTypes.push_back(builder->getInt64Ty());
        }
        TypeAndValue retTV;
        retTV.TypeName = tv.Rare.get().FuncPtrReturnTypeName;
        retTV.Pointer  = tv.FuncPtrReturnPointer;
        retTV.IsMove   = tv.FuncPtrReturnOwned;
        retTV.IsAlias  = tv.FuncPtrReturnAlias;
        if (ReturnCarriesRawArrayCount(retTV))
            paramTypes.push_back(cflat_llvm::PointerTo(builder->getInt64Ty()));
        llvm::Type* returnType = GetFunctionReturnABIType(retTV);
        if (!retTV.Pointer && !retTV.IsAlias && !retTV.IsArrayView
            && ReturnsViaSretAbi(retTV.TypeName))
        {
            auto* structTy = GetType(retTV);
            if (structTy != nullptr && structTy->isStructTy())
            {
                paramTypes.insert(paramTypes.begin(), cflat_llvm::PointerTo(structTy));
                returnType = builder->getVoidTy();
            }
        }
        return cflat_llvm::PointerTo(llvm::FunctionType::get(returnType, paramTypes, false));
    }

bool LLVMBackend::ParameterCarriesRawArrayCount(const TypeAndValue& param) const
{
        return param.Pointer && (param.IsMove || param.IsArrayView);
    }

bool LLVMBackend::ReturnCarriesRawArrayCount(const TypeAndValue& returnType) const
{
        return returnType.Pointer && (returnType.IsMove || returnType.IsArrayView);
    }

llvm::Value* LLVMBackend::RawArrayCountArgument(const NamedVariable& arg)
{
        if (arg.TypeAndValue.ConstArraySize > 0 && !arg.TypeAndValue.IsArrayView)
            return builder->getInt64(arg.TypeAndValue.ConstArraySize);
        const bool hasCountSource = arg.RawArrayLengthStorage != nullptr
            || arg.RarePtrs.get().RawArrayLength != nullptr || RawArrayCountOf(arg.Primary) != nullptr;
        if (!hasCountSource
            && (!arg.FieldName.empty() || !arg.OwningStructName.empty() || arg.IsElementAccess))
            return builder->getInt64(-1);
        if (!hasCountSource && arg.Storage != nullptr
            && !llvm::isa<llvm::AllocaInst>(arg.Storage)
            && !llvm::isa<llvm::GlobalVariable>(arg.Storage))
            return builder->getInt64(-1);
        if (arg.TypeAndValue.PointerDepth > 1 && !arg.TypeAndValue.IsArrayView)
        {
            llvm::Value* own = LoadRawArrayLength(arg);
            llvm::Value* pointee = LoadPointeeRawArrayLength(arg);
            return EncodeRawArrayAbiCount(
                own != nullptr ? Upconvert(own, builder->getInt64Ty()) : nullptr,
                pointee != nullptr ? Upconvert(pointee, builder->getInt64Ty()) : nullptr);
        }
        llvm::Value* count = LoadRawArrayLength(arg);
        return count != nullptr ? Upconvert(count, builder->getInt64Ty()) : builder->getInt64(-1);
    }

llvm::Value* LLVMBackend::EncodeRawArrayAbiCount(llvm::Value* own, llvm::Value* pointee)
{
        auto* i64Ty = builder->getInt64Ty();
        llvm::Value* ownV = own != nullptr ? Upconvert(own, i64Ty) : builder->getInt64(-1);
        llvm::Value* pointeeV = pointee != nullptr ? Upconvert(pointee, i64Ty) : builder->getInt64(-1);
        llvm::Value* pointeeCode = builder->CreateSub(builder->getInt64(-2), pointeeV, "pointee_abi_code");
        llvm::Value* pointeeOrNone = builder->CreateSelect(
            builder->CreateICmpSGE(pointeeV, builder->getInt64(0)), pointeeCode,
            builder->getInt64(-1), "pointee_abi_or_none");
        // A `move void*` hop keeps the tagged value undecoded in its own slot: pass any known code on.
        return builder->CreateSelect(builder->CreateICmpNE(ownV, builder->getInt64(-1)), ownV,
            pointeeOrNone, "raw_array_abi_count");
    }

llvm::Value* LLVMBackend::RawArrayAbiOwnCount(llvm::Value* abiCount)
{
        return builder->CreateSelect(builder->CreateICmpSGE(abiCount, builder->getInt64(0)),
            abiCount, builder->getInt64(-1), "raw_array_own_count");
    }

llvm::Value* LLVMBackend::RawArrayAbiPointeeCount(llvm::Value* abiCount)
{
        llvm::Value* pointee = builder->CreateSub(builder->getInt64(-2), abiCount, "raw_array_pointee_code");
        return builder->CreateSelect(builder->CreateICmpSLE(abiCount, builder->getInt64(-2)),
            pointee, builder->getInt64(-1), "raw_array_pointee_count");
    }

llvm::Value* LLVMBackend::CreateRawArrayReturnCountSlot()
{
        auto* slot = AllocaAtEntry(builder->getInt64Ty(), nullptr, "raw_array_return_count");
        builder->CreateStore(builder->getInt64(-1), slot);
        return slot;
    }

void LLVMBackend::RegisterRawArrayCallResult(llvm::Value* result, llvm::Value* countSlot,
                                             uint64_t allocAlign, bool isArrayView, bool owns,
                                             bool countIsAbiPair)
{
        if (result == nullptr || countSlot == nullptr) return;
        llvm::Value* abiCount = builder->CreateLoad(builder->getInt64Ty(), countSlot,
            "raw_array_return_count");
        if (!countIsAbiPair)
        {
            RegisterRawArrayResult(result, abiCount, allocAlign, owns, nullptr, isArrayView);
            return;
        }
        RegisterRawArrayResult(result, RawArrayAbiOwnCount(abiCount), allocAlign, owns, nullptr,
            isArrayView);
        if (auto* raw = const_cast<RawArrayResult*>(FindRawArrayResult(result)))
            raw->PointeeCount = RawArrayAbiPointeeCount(abiCount);
    }

llvm::Argument* LLVMBackend::CurrentRawArrayReturnCountArgument() const
{
        if (currentFunction == nullptr || !ReturnCarriesRawArrayCount(currentFunctionReturnTV)
            || currentFunction->arg_empty()) return nullptr;
        return &*std::prev(currentFunction->arg_end());
    }

llvm::Type* LLVMBackend::GetCCompatibleType(const TypeAndValue& tv) const
{
        if (tv.IsFunctionPointer)
            return BuildThinFnPtrType(tv);
        return GetType(tv);
    }

// These two mirror the type selection in GetFunctionType below, including the return type. While
// opaque, a return can be represented in LLVM, but its C++ ABI cannot be classified yet.
llvm::StructType* LLVMBackend::IncompleteByValueReturn(const TypeAndValue& returnType, bool externAbiReturn)
{
        const bool returnIsAlias = returnType.IsAlias && !externAbiReturn;
        if (returnType.Pointer || returnIsAlias || returnType.IsArrayView) return nullptr;
        // An identity alias hop needs no copy of the name.
        std::string resolved;
        const std::string& returnName = TypeAliasLeavesUnchanged(returnType.TypeName, LeafName(returnType.TypeName))
            ? returnType.TypeName : (resolved = ResolveTypeAlias(returnType.TypeName));
        auto found = dataStructures.find(returnName);
        if (MangledBase(returnName) != "unique"
            && found != dataStructures.end() && found->second.StructType != nullptr
            && found->second.StructType->isOpaque())
            return found->second.StructType;
        return nullptr;
    }

llvm::StructType* LLVMBackend::IncompleteByValueArgument(const TypeAndValue& argument, bool externC)
{
        if (!externC && ParameterIsAliasByPointer(argument)) return nullptr;
        return AsOpaqueStruct(externC ? GetCCompatibleType(argument) : GetType(argument));
    }

llvm::StructType* LLVMBackend::FindIncompleteByValueAggregate(
        const TypeAndValue& returnType, const std::vector<LLVMBackend::TypeAndValue>& arguments,
        bool externC, bool externAbiReturn)
{
        if (auto* opaque = IncompleteByValueReturn(returnType, externAbiReturn)) return opaque;
        for (const LLVMBackend::TypeAndValue& arg : arguments)
            if (auto* opaque = IncompleteByValueArgument(arg, externC)) return opaque;
        return nullptr;
    }

LLVMBackend::PendingFlushState LLVMBackend::CurrentPendingFlushState() const
{
        PendingFlushState state;
        state.TableSizes = { dataStructures.size(), typeAliases.size(), aggregateAliasScopes_.size(),
            aggregateAliasMemberNames_.size(), cxxLazyGlobalTypedefs_.size(), namespaceTable.size(),
            namespaceAliasTable.size(), cxxForeignNamespaces_.size(), interfaceTable.size(),
            gts.genericInterfaceInstances.size(), gts.scannedTypeNames.size(), scopedEnumTypes_.size() };
        state.Namespace = currentNamespace_;
        state.Parked = pendingFunctionDeclarations_.size();
        return state;
    }

// Whether a skipped check is made anyway and compared: always in Debug, on request in Release.
static bool VerifyPendingFlush()
{
#if defined(NDEBUG)
        static const bool verify = std::getenv("CFLAT_VERIFY_PENDFLUSH") != nullptr;
        return verify;
#else
        return true;
#endif
    }

bool LLVMBackend::SameNamesAsLastFlush() const
{
        const PendingFlushState now = CurrentPendingFlushState();
        return now.TableSizes == lastPendingFlush_.TableSizes && now.Namespace == lastPendingFlush_.Namespace;
    }

// True when a flush would park every declaration again: no type was registered since the last one
// and each blocking type is still opaque. A declaration parked since then has no blocker yet.
bool LLVMBackend::PendingDeclarationsUnchanged()
{
        const bool unchanged = CurrentPendingFlushState() == lastPendingFlush_
            && std::ranges::all_of(pendingBlockers_,
                   [](const llvm::StructType* type) { return type != nullptr && type->isOpaque(); });
        if (unchanged && VerifyPendingFlush())
        {
            AliasStackParkGuard callerFrames(this);
            for (auto& d : pendingFunctionDeclarations_)
                if (!PendingDeclarationIsBlocked(*d))
                    llvm::report_fatal_error(llvm::Twine("a skipped flush would complete ") + d->FunctionName);
        }
        return unchanged;
    }

// FindIncompleteByValueAggregate for a parked declaration, under the alias frames it was parked with.
bool LLVMBackend::PendingDeclarationIsBlocked(PendingFunctionDeclaration& declaration, bool sameNames)
{
        // No name can resolve differently since the last flush: the type that blocked it still does.
        if (sameNames && declaration.BlockingType != nullptr && declaration.BlockingType->isOpaque())
        {
            if (VerifyPendingFlush() && !PendingDeclarationIsBlocked(declaration))
                llvm::report_fatal_error(llvm::Twine("a skipped check would complete ") + declaration.FunctionName);
            return true;
        }
        const bool externC = declaration.External;
        auto blocks = [&](size_t at)
        {
            declaration.BlockingType = at == PendingFunctionDeclaration::kBlockedByReturn
                ? IncompleteByValueReturn(declaration.ReturnType, externC && !declaration.IsCxx)
                : IncompleteByValueArgument(declaration.Arguments[at], externC);
            return declaration.BlockingType != nullptr;
        };
        // A return blocker is probed under the parked frames swapped in, not copied: the probe only
        // reads them (no C++ typedef to materialize), and a caller reads no frames after `true`.
        if (declaration.Blocker == PendingFunctionDeclaration::kBlockedByReturn && !SpellingMayHaveSideEffects())
        {
            aliasScopeStack_.swap(declaration.AliasScope);
            const bool stillBlocked = blocks(declaration.Blocker);
            aliasScopeStack_.swap(declaration.AliasScope);
            if (stillBlocked) return true;
        }
        aliasScopeStack_ = declaration.AliasScope;
        if (declaration.Blocker != PendingFunctionDeclaration::kBlockerUnknown && blocks(declaration.Blocker))
            return true;
        declaration.Blocker = PendingFunctionDeclaration::kBlockedByReturn;
        if (blocks(declaration.Blocker)) return true;
        for (declaration.Blocker = 0; declaration.Blocker < declaration.Arguments.size(); ++declaration.Blocker)
            if (blocks(declaration.Blocker)) return true;
        declaration.Blocker = PendingFunctionDeclaration::kBlockerUnknown;
        if (!externC)
            declaration.BlockingType =
                InPlacePendingAggregate(declaration.ReturnType, declaration.Arguments);
        return !externC && declaration.BlockingType != nullptr;
    }

llvm::FunctionType* LLVMBackend::GetFunctionType(const LLVMBackend::TypeAndValue& returnType, const std::vector<LLVMBackend::TypeAndValue>& arguments, bool varargs, bool externC, bool allowIncomplete)
{
        // Last line of defence: an opaque aggregate is not a valid LLVM argument type.
        // Report it instead of letting llvm::FunctionType::get assert.
        llvm::StructType* incomplete = FindIncompleteByValueAggregate(returnType, arguments, externC);
        if (incomplete != nullptr && !allowIncomplete && !RejectUnsizedCxxLayout(incomplete))
            LogError(std::format(
                "type '{}' is incomplete here, so it cannot be passed by value or returned. "
                "Define its body before this signature, or use a pointer.",
                SpellType(*this, TypeAndValue{ .TypeName = incomplete->getName().str() })));

        std::vector<llvm::Type*> types;
        types.reserve(arguments.size());

        auto sized = [this](llvm::Type* type) { return SizedParamOrPlaceholder(type, *builder); };

        for (const LLVMBackend::TypeAndValue& arg : arguments)
        {
            if (!externC && (ParameterIsAliasByPointer(arg) || ParameterUsesInPlaceStorage(arg)
                || ParamIsAliasReturnSlot(returnType, arg)))
                types.emplace_back(cflat_llvm::PointerTo(GetType(arg)));
            else
                types.emplace_back(sized(externC ? GetCCompatibleType(arg) : GetType(arg)));
            if (!externC && ParameterCarriesRawArrayCount(arg))
                types.emplace_back(builder->getInt64Ty());
        }

        if (!externC && ReturnCarriesRawArrayCount(returnType))
            types.emplace_back(cflat_llvm::PointerTo(builder->getInt64Ty()));

        auto* retTy = externC ? GetCCompatibleType(returnType) : GetFunctionReturnABIType(returnType);
        return llvm::FunctionType::get(retTy, types, varargs);
    }

llvm::Type* LLVMBackend::GetFunctionReturnABIType(const TypeAndValue& returnType) const
{
        auto* valueType = GetType(returnType);
        if (valueType != nullptr && returnType.IsAlias && !returnType.Pointer
            && !returnType.IsArrayView)
            return cflat_llvm::PointerTo(valueType);
        return valueType;
}

/*
 * A C++ `const T&` parameter binds an RVALUE by converting it to T and materializing a frame
 * temporary, exactly as C++ does. Only the free-function binding path keeps such a parameter in
 * the pointer-ABI shape (Pointer + IsAlias); a member parameter is rewritten to the alias-by-value
 * shape and already takes the ParameterIsAliasByPointer route. A CLASS referent is excluded: it
 * binds by handing over the argument's storage and its base-subobject adjust runs elsewhere.
 */
bool LLVMBackend::CxxConstScalarRefReferent(const TypeAndValue& param, TypeAndValue& referent) const
{
        if (!param.CxxConstRef() || !param.IsAlias || !param.Pointer) return false;
        if (param.ElemPointer || param.IsCxxRefToPointer || param.IsRvalueRef) return false;
        if (param.IsFunctionPointer || param.IsInterface || param.IsArrayView) return false;
        if (param.ConstArraySize > 0 || param.IsSimd || param.IsMove) return false;
        if (dataStructures.count(param.TypeName) != 0) return false;
        referent = param;
        referent.DropCxxRef();
        referent.Pointer = false;
        referent.ElemPointer = false;
        referent.PointerDepth = 0;
        referent.IsAlias = false;
        llvm::Type* type = GetType(referent);
        return type != nullptr && (type->isIntegerTy() || type->isFloatingPointTy());
}

bool LLVMBackend::ParameterIsAliasByPointer(const TypeAndValue& param) const
{
        // C++ T*& is represented as an alias T* whose ABI parameter is T**: the
        // alias is the caller's pointer slot, not the pointer value itself.
        if (param.IsCxxRefToPointer)
            return true;
        // Pointer/view/interface params use their existing borrow representation. A closure or
        // function-pointer alias needs the address of its caller-owned value slot.
        if (!param.IsAlias || param.Pointer || param.IsArrayView || param.IsInterface
            || param.IsMove)
            return false;
        auto* valueType = GetType(param);
        const auto* encodedClosure = GetEncodedClosureType(param.TypeName);
        const bool isFunctionPointerValue = param.IsFunctionPointer
            || (encodedClosure != nullptr && encodedClosure->IsThinFnPtr());
        return valueType != nullptr && !valueType->isVoidTy()
            && (!valueType->isPointerTy() || isFunctionPointerValue);
}

bool LLVMBackend::ParameterUsesInPlaceStorage(const TypeAndValue& param) const
{
        if (param.Pointer || param.IsAlias || param.IsMove || param.IsArrayView
            || param.IsInterface || param.IsFunctionPointer || param.IsCxxRefToPointer)
            return false;
        const std::string resolved = ResolveTypeAlias(param.TypeName);
        // A declared unique type keeps the by-value ABI: its sink and move ledger is tracked on the
        // callee's own slot, which an in-place caller slot does not provide.
        if (HasTypeAnnotation(resolved, "unique") || IsCoreUniqueType(resolved)) return false;
        return IsInPlaceConstructedStruct(resolved)
            && !IsForeignNontrivialCxxClass(resolved)
            && !HasForeignNontrivialCxxField(resolved);
}

std::string LLVMBackend::ComputeMangledName(const std::string& functionName, const LLVMBackend::TypeAndValue& returnType, const std::vector<LLVMBackend::TypeAndValue>& arguments, bool varargs)
{
        std::string uniqueName = MangleFunctionSymbol(*this, functionName, returnType,
                                                      arguments, varargs);
        // `get() const` and `get()` spell the same symbol: take the $const name only when the
        // non-const twin is already declared, so every other method symbol stays unchanged.
        if (!arguments.empty() && arguments.front().Pointer && (arguments.front().ConstMask & 1u) != 0
            && arguments.front().VariableName == arguments.front().TypeName + "__")
        {
            auto twins = functionTable.find(functionName);
            const bool nonConstTwin = twins != functionTable.end() && std::any_of(twins->second.begin(),
                twins->second.end(), [&](const FunctionSymbol& sym) {
                    return sym.UniqueName == uniqueName && !sym.IsCxx && !sym.IsExplicitConstMethod(); });
            if (nonConstTwin)
                uniqueName = MangleFunctionSymbol(*this, functionName + std::string(ConstTwinSymbolSuffix),
                                                  returnType, arguments, varargs);
        }
#ifndef NDEBUG
        FunctionSymbolSpelling spelling;
        assert(DemangleFunctionSymbol(*this, uniqueName, spelling));
        assert(MangleFunctionSymbol(*this, spelling) == uniqueName);
#endif
        return uniqueName;
}

std::string LLVMBackend::SourceFileLeaf(const std::string& path)
{
        size_t slash = path.find_last_of("/\\");
        return slash == std::string::npos ? path : path.substr(slash + 1);
    }

void LLVMBackend::DiagnoseDuplicateFunctionBody(const std::string& functionName,
        const std::string& mangledName, size_t line, size_t column,
        bool isMethod, bool isConstMethod) const
{
        auto it = functionBodyOrigin_.find(mangledName);
        if (it == functionBodyOrigin_.end()) return;
        DiagnoseDuplicateBodyOrigin(functionName, mangledName, it->second, line, column,
                                    isMethod, isConstMethod);
    }

void LLVMBackend::RecordGenericTemplateOrigin(const std::string& name, const std::string& signature,
        const std::string& scopeIdentity, size_t line, size_t column)
{
        const std::string key = scopeIdentity + ":" + name + "(" + signature + ")";
        FunctionBodyOrigin origin { SourceFileLeaf(sourceFileName), line, column, false, false };
        auto it = genericTemplateOrigin_.find(key);
        if (it != genericTemplateOrigin_.end())
        {
            DiagnoseDuplicateBodyOrigin(name, key, it->second, line, column, false, false);
            return;
        }
        genericTemplateOrigin_[key] = std::move(origin);
    }

void LLVMBackend::DiagnoseDuplicateBodyOrigin(const std::string& functionName,
        const std::string& mangledName, const FunctionBodyOrigin& first, size_t line, size_t column,
        bool isMethod, bool isConstMethod) const
{
        const std::string& firstFile = first.file;
        if (line == 0 || first.line == 0) return;
        if (line == first.line
            && (column == std::string::npos || first.column == std::string::npos)) return;
        const std::string currentFile = SourceFileLeaf(sourceFileName);
        const bool sameFileLine = first.file == currentFile && first.line == line;
        if (sameFileLine && first.column == column) return;
        if (sameFileLine && isMethod && first.isMethod && first.isConstMethod != isConstMethod) return;
        // A namespaced extern keeps its bare C symbol, so two namespaces can collide on it.
        if (functionName != mangledName && functionName.find('.') != std::string::npos
            && mangledName.find_first_of(".$") == std::string::npos)
        {
            LogErrorMessage("extern '{}' defines the C symbol '{}', which is already defined at {}({}); "
                "an extern function keeps its unqualified C name inside a namespace",
                { SpellFunctionSymbol(*this, functionName), mangledName, firstFile,
                  std::to_string(first.line) });
            return;
        }
        std::string displayName = SpellFunctionSymbol(*this, functionName);
        if (const size_t dot = functionName.rfind('.'); dot != std::string::npos)
        {
            TypeAndValue ownerType;
            ownerType.TypeName = functionName.substr(0, dot);
            const std::string ownerName = SpellType(*this, ownerType);
            if (ownerName != ownerType.TypeName)
                displayName = ownerName + functionName.substr(dot);
        }
        LogErrorMessage("redefinition of '{}' - the same overload is already defined at "
            "{}({}). Two parameter lists that differ only in a SPELLING of one type ('int' and "
            "'i32' name the same type) are one overload, not two.",
            { displayName, firstFile, std::to_string(first.line) });
    }

bool LLVMBackend::OverloadSlotIsDefined(const std::string& functionName, const LLVMBackend::TypeAndValue& returnType,
        const std::vector<LLVMBackend::TypeAndValue>& arguments, bool varargs,
        std::string* originFile, size_t* originLine)
{
        std::string mangledName = ComputeMangledName(functionName, returnType, arguments, varargs);
        auto* fn = module->getFunction(mangledName);
        if (fn == nullptr || !FunctionHasDefinition(fn)) return false;
        auto it = functionBodyOrigin_.find(mangledName);
        if (originFile) *originFile = it != functionBodyOrigin_.end() ? it->second.file : std::string();
        if (originLine) *originLine = it != functionBodyOrigin_.end() ? it->second.line : 0;
        return true;
    }

bool IsHookAwareCoreStdio(const std::string& name)
{
    static const std::set<std::string, std::less<>> names = {
        "printf", "sprintf", "snprintf", "vprintf", "vsprintf", "vsnprintf", "puts", "putchar",
        "putn", "fputs", "fputc", "putc", "fprintf", "fgets", "scanf", "getchar", "getc",
        "sscanf", "fscanf"};
    return names.contains(name);
}

llvm::Function* LLVMBackend::CreateFunctionDefinition(const std::string& functionName, const LLVMBackend::TypeAndValue& returnType, const std::vector<LLVMBackend::TypeAndValue>& arguments, bool external, bool varargs, size_t line, bool returnsOwned, bool isMethod, CallingConv callConv, size_t scopeLine, const std::string& linkageName, size_t column)
{
        // A signature parked during the scan must reach the function table before this body
        // (and its call sites) are emitted.
        FlushPendingFunctionDeclarations(false);
        const TypeAndValue abiRet = ExternAbiReturnShape(returnType, external);
        AbiRecipe recipe;
        bool useRecipe = false;
        if (external)
        {
            recipe = ComputeAbiRecipe(abiRet, arguments);
            // A [cpp] struct constructor thunk's by-value C++ class parameter arrives by address (the
            // C++ side passes its own object); the CFlat body borrows it like any C++ class parameter.
            if (definingCppStructCtorThunk_)
            {
                if (recipe.paramSlots.size() < arguments.size()) recipe.paramSlots.resize(arguments.size());
                for (size_t i = 0; i < arguments.size(); ++i)
                {
                    if (!CxxCtorParamPassedByAddress(arguments[i])) continue;
                    auto* classTy = llvm::dyn_cast_or_null<llvm::StructType>(GetType(arguments[i]));
                    if (classTy == nullptr || !classTy->isSized()) continue;
                    AbiSlot slot;
                    slot.kind = AbiSlot::ByVal;
                    slot.structTy = classTy;
                    slot.align = module->getDataLayout().getABITypeAlign(classTy).value();
                    slot.indirectByVal = false;
                    recipe.paramSlots[i] = slot;
                    recipe.hasLowering = true;
                }
            }
            if (!abiRet.Pointer && !abiRet.IsAlias
                && ReturnsViaCxxSret(abiRet.TypeName))
            {
                auto cxxReturn = ComputeCxxReturnAbiRecipe(abiRet, arguments);
                if (cxxReturn.retSlot.kind == AbiSlot::SRetReturn)
                {
                    recipe.retSlot = cxxReturn.retSlot;
                    recipe.hasLowering = true;
                }
            }
            useRecipe = recipe.hasLowering;
        }
        else
        {
            recipe = ComputeCxxReturnAbiRecipe(returnType, arguments);
            if (IsNativeValueConstructor(functionName, returnType, arguments))
                recipe = NativeValueConstructorRecipe(returnType, arguments);
            useRecipe = recipe.hasLowering;
        }
        const bool cflatAbiLowering = !external && recipe.hasLowering;
        const bool cflatSretReturn = cflatAbiLowering
            && recipe.retSlot.kind == AbiSlot::SRetReturn;
        llvm::FunctionType* functionType = cflatAbiLowering
            ? BuildCFlatSRetFunctionType(abiRet, arguments, varargs, recipe)
            : (useRecipe
                ? BuildExternFunctionType(abiRet, arguments, varargs, recipe)
                : GetFunctionType(abiRet, arguments, varargs, external));

        // Only a `main` declared in the root translation unit is the program entry point -
        // an imported library's own `main` must mangle normally or it collides with the app's.
        bool entryMain = !external && currentSourceFilePath_ == analyzedRootPath_
            && IsImplicitEntryMain(functionName, returnType, arguments, isMethod, varargs);
        std::string mangledName = external && !linkageName.empty() ? linkageName
                                : (external || entryMain) ? functionName
                                : ComputeMangledName(functionName, returnType, arguments, varargs);

        if (functionType == nullptr)
        {
            functionType = llvm::FunctionType::get(builder->getVoidTy(), false);
        }

        auto fn = module->getFunction(mangledName);
        if (external && fn != nullptr && fn->getFunctionType() != functionType)
        {
            // ForwardRefScanner may have emitted a natural declaration before the returned
            // record was completed. Replace that body-less placeholder once the real ABI recipe
            // is available; retaining it would force the definition and every caller onto the
            // wrong C ABI signature.
            // materialized_use_empty: use_empty() asserts while the core bitcode is still lazy
            // (--check never materializes it); our own protos only ever have materialized uses.
            if (!FunctionHasDefinition(fn) && fn->materialized_use_empty())
            {
                fn->setName(mangledName + ".preabi");
                fn = createFunctionProto(mangledName, functionType);
                auto it = functionTable.find(functionName);
                if (it != functionTable.end())
                    for (auto& sym : it->second)
                        if (sym.UniqueName == mangledName)
                        {
                            sym.Function = fn;
                            RecordFunctionSymbols(functionName);
                            sym.Recipe = recipe;
                        }
            }
            else
            {
                LogErrorMessage(
                    "cannot repair the extern '{}' declaration after ABI lowering was selected: "
                    "the old declaration is already used",
                    { SpellFunctionSymbol(*this, functionName) });
                return fn;
            }
        }
        bool alreadyDeclared = false;
        const bool isConstMethod = isMethod && !arguments.empty()
            && (arguments.front().ConstMask & 1u) != 0;

        if (fn != nullptr)
        {
            if (FunctionHasDefinition(fn))
            {
                DiagnoseDuplicateFunctionBody(functionName, mangledName, line, column,
                                              isMethod, isConstMethod);
                if (verbose) std::cout << std::format("[verbose] skipping duplicate definition of '{}'\n", functionName);
                return fn;
            }
            // Pre-declared by ForwardRefScanner - reuse the declaration and attach a body.
            alreadyDeclared = true;
        }
        else
        {
            fn = createFunctionProto(mangledName, functionType);
        }

        // The slot this definition claims. Overwritten while the proto is still body-less, so the
        // recorded origin is always the definition that actually attaches a body first.
        functionBodyOrigin_[mangledName] = {
            SourceFileLeaf(sourceFileName), line, column, isMethod, isConstMethod };

        // CFlat treats null pointer dereferences as defined behavior (hardware fault -> SEH).
        // Ensure the attribute is set even on pre-declared functions that skipped createFunctionProto.
        fn->addFnAttr(llvm::Attribute::NullPointerIsValid);

        // Cached core calls may predate a user CFlat definition that replaces a libc function.
        if (external && !CurrentSourceIsCoreLibrary())
        {
            llvm::Triple triple = module->getTargetTriple().str().empty()
                ? llvm::Triple(llvm::sys::getProcessTriple()) : llvm::Triple(module->getTargetTriple());
            llvm::TargetLibraryInfoImpl tlii{ triple };
            llvm::LibFunc libFunc;
            if (tlii.getLibFunc(*fn, libFunc))
                fn->addFnAttr(llvm::Attribute::NoBuiltin);
        }

        // Apple's arm64 ABI requires x29 (the frame pointer) to form a valid linked list of
        // frame records for every non-leaf function; "non-leaf" matches Apple clang's own
        // default (leaf functions may still omit it). This also lets Darwin's backtrace()
        // (frame-pointer walk, unlike Windows' unwind-table-based CaptureStackBackTrace) and
        // native tools (Instruments/sample/debuggers) unwind cflat-generated stacks.
        if (targetMacOS_)
            fn->addFnAttr("frame-pointer", "non-leaf");

        // The whole program (user files + core libraries) is compiled into a single module
        // and optimized with the per-module pipeline before lld-link merges any separately
        // compiled C objects. A non-extern CFlat function therefore never needs to be visible
        // by name to anything outside this module, so give it internal linkage. That unlocks
        // interprocedural optimization the optimizer must otherwise withhold from symbols it
        // assumes are externally referenced (dead-function elimination, inline-then-delete,
        // argument promotion / specialization). Exceptions stay external:
        //   - `external` (extern C) functions are the ABI surface for the linked C objects.
        //   - `main` is the linker entry symbol.
        //   - A function whose raw address is handed to a bare C callback is promoted back to
        //     external at the call site (see CreateOverloadedFunctionCall) so the linker keeps
        //     its identity. We only internalize here, where a body is being attached - never on
        //     declaration-only protos (an internal declaration with no body is invalid IR).
        if (!external && functionName != "main")
            fn->setLinkage(llvm::Function::InternalLinkage);
        // RULED 2026-12-05: core's hook-aware stdio bodies bind to CFlat call sites only, so a
        // separately compiled C/C++ object's printf reaches host libc, not the hook.
        else if (external && CurrentSourceIsCoreLibrary() && IsHookAwareCoreStdio(functionName))
            fn->setLinkage(llvm::Function::InternalLinkage);

        if (callConv == CallingConv::Stdcall && platformValue == 32)
            fn->setCallingConv(llvm::CallingConv::X86_StdCall);
        else if (callConv == CallingConv::Cdecl)
            fn->setCallingConv(llvm::CallingConv::C);
        if (useRecipe)
            ApplyAbiAttributes(fn, recipe);

        // Thin `int[]` array-view params carry a noalias contract (distinct views point at
        // distinct whole allocations). Stamp LLVM noalias so the loop vectorizer can drop its
        // runtime alias check. Native params map 1:1 to fn args except a hidden sret slot;
        // skipped for extern C, where pointers alias freely.
        if (!external)
        {
            const unsigned sretArg = useRecipe && recipe.retSlot.kind == AbiSlot::SRetReturn
                ? SRetArgIndex(recipe) : ~0u;
            unsigned ai = 0;
            for (const auto& a : arguments)
            {
                if (ai == sretArg) ++ai;
                if (a.IsArrayView && ai < fn->arg_size() && fn->getArg(ai)->getType()->isPointerTy())
                    fn->addParamAttr(ai, llvm::Attribute::NoAlias);
                ai += ParameterCarriesRawArrayCount(a) ? 2u : 1u;
            }
        }

        createFunctionBlock(fn, functionName, arguments, returnsOwned, returnType.IsArrayView,
                            returnType.TypeName, useRecipe ? &recipe : nullptr,
                            cflatAbiLowering);
        if (isMethod && !arguments.empty() && arguments.front().Pointer)
        {
            const auto receiver = GetFunctionArgument(arguments.front().VariableName);
            if (receiver.Storage != nullptr)
                RegisterThisPointer(arguments.front(), receiver.Storage, receiver.BaseType);
        }
        // Sibling of the currentFunctionReturn* fields set inside createFunctionBlock: retain the
        // full return TypeAndValue so a returned lambda literal can adopt a function<> return type.
        currentFunctionReturnTV = returnType;
        // A by-value return of an abstract C++ class is no complete object (clang refuses it).
        if (!returnType.Pointer && !returnType.IsAlias && !returnType.IsArrayView
            && !returnType.IsInterface)
            RejectAbstractCxxClass(returnType.TypeName, "return a value of");
        // Per-function by construction: see globalAssignBorrowOrigin_'s comment.
        globalAssignBorrowOrigin_.clear();
        globalAssignBorrowedAddress_.clear();
        globalAssignMayBorrowedAddress_.clear();

        if (diBuilder && diFile && line > 0)
        {
            // Reuse an existing subprogram if the function was previously processed
            // (e.g. constraint-instantiation re-entered this path). Creating a new
            // distinct DISubprogram and overwriting setSubprogram() leaves the prior
            // node orphaned, which the LLVM verifier rejects.
            auto sp = fn->getSubprogram();
            llvm::DIFile* fnFile = GetDIFileForCurrentSource();
            if (!fnFile) fnFile = diFile;
            if (!sp)
            {
                // DWARF / CodeView subroutine type: element 0 is the return type
                // (nullptr means void), followed by parameter types in order.
                std::vector<llvm::Metadata*> diTypes;
                diTypes.reserve(1 + arguments.size());
                if (returnType.TypeName == "void" && !returnType.Pointer)
                    diTypes.push_back(nullptr);
                else
                    diTypes.push_back(GetDIType(returnType));
                for (const auto& a : arguments)
                    diTypes.push_back(GetDIType(a));

                auto funcDIType = diBuilder->createSubroutineType(
                    diBuilder->getOrCreateTypeArray(diTypes));
                unsigned effectiveScopeLine = (unsigned)(scopeLine != 0 ? scopeLine : line);
                sp = diBuilder->createFunction(
                    fnFile, functionName, fn->getName(),
                    fnFile, (unsigned)line, funcDIType, effectiveScopeLine,
                    llvm::DINode::FlagPrototyped,
                    llvm::DISubprogram::SPFlagDefinition
                );
                fn->setSubprogram(sp);
            }
            currentSubprogram = sp;
            builder->SetCurrentDebugLocation(llvm::DILocation::get(*context, (unsigned)line, 0, sp));

            // Attach parameter DI to the allocas createFunctionBlock just emitted.
            // argNo is 1-based and follows declaration order.
            auto& frame = stackNamedVariable.back();
            unsigned argNo = 1;
            for (const auto& a : arguments)
            {
                auto it = frame.functionArgument.find(a.VariableName);
                if (it != frame.functionArgument.end() && it->second.Storage != nullptr)
                {
                    auto diParam = diBuilder->createParameterVariable(
                        sp, a.VariableName, argNo, fnFile,
                        (unsigned)line, GetDIType(a), /*alwaysPreserve*/ true);
                    diBuilder->insertDeclare(
                        it->second.Storage, diParam, diBuilder->createExpression(),
                        llvm::DILocation::get(*context, (unsigned)line, 0, sp),
                        builder->GetInsertBlock());
                }
                ++argNo;
            }
        }

        if (!alreadyDeclared)
        {
            RecordExplicitCoreFunction(mangledName, false);
            auto& symList = functionTable[functionName];
            FunctionSymbol funcSym = {
                .UniqueName = mangledName,
                .SourceName = functionName,
                .Function = fn,
                .ReturnType = returnType,
                .Variadic = fn->isVarArg(),
                .External = external,
                .ReturnsOwned = returnsOwned,
                .ReturnsAlias = returnType.IsAlias, // 'alias' return: caller must not free the interior
                .IsMethod = isMethod,
                .IsCoreLibraryFunction = CurrentSourceIsCoreLibrary(),
                .Recipe = recipe,
            };

            for (const auto& arg : arguments)
            {
                funcSym.Parameters.push_back(arg);
            }

            symList.push_back(funcSym);
            RecordLastFunctionSymbol(functionName);
            NoteViewFieldMoves(functionName, arguments);
        }
        else
        {
            // ForwardRefScanner registered this symbol. Refresh the complete semantic signature
            // from the main pass: generic substitution can add return provenance (for example,
            // `alias T` instantiated with a core unique wrapper), which the forward pass cannot
            // derive before the body is materialized.
            auto it = functionTable.find(functionName);
            if (it != functionTable.end())
            {
                for (auto& sym : it->second)
                    if (sym.Function == fn)
                    {
                        sym.ReturnType = returnType;
                        sym.ReturnsOwned = returnsOwned;
                        sym.ReturnsAlias = returnType.IsAlias;
                        sym.Parameters = arguments;
                        NoteViewFieldMoves(functionName, arguments);
                        if (isMethod) sym.IsMethod = true;
                        break;
                    }
            }
        }
        return fn;
    }
