#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Analysis/LoopInfo.h>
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
#include "MainListener.h"
#include "GrammarTreeListener.h"
#include <filesystem>
#include <optional>
#include <algorithm>
#include <cctype>
#include <map>
#include <set>

namespace {
template <typename T>
void ReverseMemberDestructionOrder(std::vector<T>& work)
{
    std::reverse(work.begin(), work.end());
}
}

#if defined(__APPLE__)
// Step 3 (macOS self-contained link): harvest libSystem's exported symbols from
// the live dyld shared cache to synthesize a linker stub, so -o needs no SDK.
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <cstring>
#include <sys/sysctl.h>
#endif

// ---- Definitions moved out of LLVMBackend.h (CodegenHelpers) ----

void LLVMBackend::createFunctionBlock(llvm::Function* fn, const std::string& friendlyName, std::vector<LLVMBackend::TypeAndValue> arguments, bool returnsOwned, bool returnIsArrayView, const std::string& returnTypeName, const AbiRecipe* abiRecipe, bool preserveCFlatLowerings)
{
        assert(!layoutStepActive && "a layout step must not emit a function body");
        // all function starts at "entry" block
        auto entry = CreateBasicBlock("entry", fn);
        builder->SetInsertPoint(entry);
        // Drop any debug location before emitting parameter allocas/stores: instructions tagged
        // with the outer DISubprogram trip the verifier (`!dbg attachment points at wrong subprogram`).
        builder->SetCurrentDebugLocation(llvm::DebugLoc());
        auto& stackState = stackNamedVariable.emplace_back();
        const auto* functionSymbol = FindSymbolForFunction(fn);
        const bool ownsCFlatExternParams = functionSymbol != nullptr
            && functionSymbol->External && functionSymbol->HasCFlatBody;

        stackState.continueBlock = &fn->back();
        stackState.resumeBlock = &fn->back();
        stackState.isFunction = true;
        stackState.functionName = friendlyName;
        currentFunctionReturnsOwned = returnsOwned;
        currentFunctionReturnIsArrayView = returnIsArrayView;
        currentFunctionReturnTypeName = returnTypeName;
        currentFunctionAbiRecipe = abiRecipe != nullptr ? *abiRecipe : AbiRecipe{};
        // The bond side channel is per-call: a value left set by a swallowed diagnostic (or by a
        // deferred lambda body) must never answer the next function's return/assign checks.
        lastCallIsBonded = false;
        lastCallBondByAddress = false;
        lastCallBondedSources.clear();
        // Reset the per-function alias-scope registry; scopes from a prior function must never leak.
        aliasDomain_ = nullptr;
        aliasScopes_.clear();
        viewScopeByOrigin_.clear();
        // Boxing provenance is per-function value identity; a prior function's entries must not
        // answer a lookup here (see interfaceBoxRecords_).
        interfaceBoxRecords_.clear();
        nullCoalesceJoins_.clear();
        rrefSpillValues_.clear();
        // Orphan slots are per-function allocas; a nested body only loses an adoption (a leak).
        ownOrphanSlots_.clear();
        joinArmOccurrences_.clear();
        codeValues_.clear();
        dataValues_.clear();
        codeValueDataCasts_.clear();
        currentCastOccurrence_ = 0;
        owningTempUniqueFields_.clear();
        owningTempRawPointerFields_.clear();
        owningTempRawPointerFieldAddresses_.clear();
        owningTempRawPointerFieldOwners_.clear();
        launderedTempUniqueFields_.clear();
        pendingLaunderTempUniqueFields_.clear();
        dataValueCodeCasts_.clear();
        rawArrayResults_.clear();
        std::erase_if(nonLocalViewOwnershipStates_,
            [&](const auto& state) { return state.Function == fn; });

        // populate function arguments
        auto itr_nameArg = arguments.begin();
        auto llvmArgIt = fn->arg_begin();
        if (abiRecipe != nullptr && abiRecipe->retSlot.kind == AbiSlot::SRetReturn
            && SRetArgIndex(*abiRecipe) == 0 && llvmArgIt != fn->arg_end())
            ++llvmArgIt;
        size_t abiParamIndex = 0;
        size_t functionParamIndex = 0;
        for (; itr_nameArg != arguments.end() && llvmArgIt != fn->arg_end();
             ++itr_nameArg, ++functionParamIndex)
        {
            if (abiRecipe != nullptr && abiParamIndex == 1 && SRetArgIndex(*abiRecipe) == 1)
                ++llvmArgIt;   // the hidden sret slot sits behind `this`
            if (llvmArgIt == fn->arg_end()) break;
            auto* incomingArg = &*llvmArgIt++;
            incomingArg->setName(itr_nameArg->VariableName);
            const bool inPlaceStorageParam = (functionSymbol == nullptr || !functionSymbol->External)
                && ParameterUsesInPlaceStorage(*itr_nameArg);

            const AbiSlot* abiSlot = nullptr;
            llvm::Argument* secondAbiArg = nullptr;
            if (abiRecipe != nullptr && abiParamIndex < abiRecipe->paramSlots.size())
            {
                abiSlot = &abiRecipe->paramSlots[abiParamIndex++];
                if (abiSlot->kind == AbiSlot::CoercePair && llvmArgIt != fn->arg_end())
                    secondAbiArg = &*llvmArgIt++;
            }

            // ABI-lowered struct parameters arrive as pointers, integer/SSE values, or a pair
            // of eightbytes. Rebuild the natural struct value before the normal parameter
            // binding code stores it in the function's local slot.
            llvm::Value* argValue = incomingArg;
            if (abiSlot != nullptr && abiSlot->kind != AbiSlot::Direct)
            {
                if (abiSlot->kind == AbiSlot::ByVal)
                {
                    // A nontrivial imported C++ parameter is already a pointer to the
                    // caller-owned object. Do not reload it into a CFlat aggregate value.
                    argValue = IsForeignNontrivialCxxClass(itr_nameArg->TypeName)
                        ? static_cast<llvm::Value*>(incomingArg)
                        : static_cast<llvm::Value*>(builder->CreateLoad(abiSlot->structTy, incomingArg));
                }
                else
                {
                    const std::string slotName = itr_nameArg->VariableName + ".abi";
                    auto* slot = abiSlot->kind == AbiSlot::CoerceToInt
                        ? AllocaForCoerce(abiSlot->structTy, abiSlot->coerceTy,
                                          abiSlot->align, slotName.c_str())
                        : AllocaAtEntry(abiSlot->structTy, nullptr, slotName);
                    if (abiSlot->kind == AbiSlot::CoerceToInt)
                    {
                        StoreCoerceAt(slot, incomingArg, 0);
                        argValue = builder->CreateLoad(abiSlot->structTy, slot);
                    }
                    else if (abiSlot->kind == AbiSlot::CoercePair && secondAbiArg != nullptr)
                    {
                        StoreCoerceAt(slot, incomingArg, 0);
                        StoreCoerceAt(slot, secondAbiArg, 8);
                        argValue = builder->CreateLoad(abiSlot->structTy, slot);
                    }
                }
            }

            llvm::Argument* rawArrayCountArg = nullptr;
            if ((abiRecipe == nullptr || preserveCFlatLowerings)
                && ParameterCarriesRawArrayCount(*itr_nameArg)
                && llvmArgIt != fn->arg_end())
                rawArrayCountArg = &*llvmArgIt++;
            if (rawArrayCountArg != nullptr)
                rawArrayCountArg->setName(itr_nameArg->VariableName + ".raw_array_count");

            // A by-value parameter of an abstract C++ class is no complete object (clang refuses it).
            if (!itr_nameArg->Pointer && !itr_nameArg->IsArrayView && !itr_nameArg->IsInterface
                && !ParameterIsAliasByPointer(*itr_nameArg))
                RejectAbstractCxxClass(itr_nameArg->TypeName, "take a by-value parameter of");
            // A nontrivial imported C++ by-value parameter arrives as the object address. Its
            // destruction remains on the ABI-selected side: caller on Itanium, callee on MS ABI.
            if (abiSlot != nullptr && abiSlot->kind == AbiSlot::ByVal
                && (IsForeignNontrivialCxxClass(itr_nameArg->TypeName)
                    || HasForeignNontrivialCxxField(itr_nameArg->TypeName)
                    || (definingCppStructCtorThunk_ && CxxCtorParamPassedByAddress(*itr_nameArg))))
            {
                // A [cpp] struct constructor thunk's C++ parameter is the caller's object, and the C++
                // constructor that passes its address destroys it (clang), so the body never does.
                const bool borrowedCtorParam = definingCppStructCtorThunk_;
                NamedVariable namedVar{
                    .TypeAndValue = *itr_nameArg,
                    .BaseType = abiSlot->structTy,
                    .Primary = nullptr,
                    .Storage = incomingArg,
                    .IsOwningStruct = !borrowedCtorParam
                        && ((ownsCFlatExternParams
                        && CFlatExternOwnsByValueParam(*itr_nameArg))
                        || (!IsForeignNontrivialCxxClass(itr_nameArg->TypeName)
                        && HasForeignNontrivialCxxField(itr_nameArg->TypeName))
                        || IsCxxParamDestroyedInCallee(itr_nameArg->TypeName)),
                };
                RegisterFunctionArgument(itr_nameArg->VariableName, namedVar);
            }
            // A non-pointer `alias T` param arrives as a POINTER to the caller's object: bind
            // Storage to it directly so reads, writes and `&param` all reach the caller's slot.
            else if (ParameterIsAliasByPointer(*itr_nameArg))
            {
                NamedVariable namedVar{
                    .TypeAndValue = *itr_nameArg,
                    .BaseType = GetType(*itr_nameArg),
                    .Primary = nullptr,
                    .Storage = argValue,
                };
                RegisterFunctionArgument(itr_nameArg->VariableName, namedVar);
            }
            // An `IFace[]` view arrives as a thin pointer to a run of fat structs, not as one
            // fat struct by value, so it must fall through to the pointer-parameter path below.
            else if (itr_nameArg->IsFatInterfaceValue())
            {
                // Interface args arrive by value ({i8*,i8*}). Store in a temp alloca so
                // Storage is a {i8*,i8*}* pointer suitable for CallInterfaceMethod GEP.
                // The parameter's own slot bypasses CreateLocalVariable, and a direct call passing
                // an already-fat argument bypasses CoerceArgToInterface, so record it here.
                RecordInterfaceMaterialization(itr_nameArg->TypeName, "the type of a parameter");
                auto fatTy = GetFatPtrType();
                auto tmp = builder->CreateAlloca(fatTy, nullptr, itr_nameArg->VariableName);
                builder->CreateStore(argValue, tmp);
                NamedVariable namedVar{
                    .TypeAndValue = *itr_nameArg,
                    .BaseType = fatTy,
                    .Primary = nullptr,
                    .Storage = tmp,
                    // A `move` interface param takes ownership: mark it owning so 'delete x' is
                    // permitted (not a borrow) and scope exit destructs it if not deleted. A plain
                    .IsOwning = itr_nameArg->IsMove,
                };
                RegisterFunctionArgument(itr_nameArg->VariableName, namedVar);
            }
            else if (itr_nameArg->IsMove && itr_nameArg->Pointer)
            {
                // move parameter: alloca a slot so we can null it out on scope exit
                auto* ptrTy = GetType(*itr_nameArg, nullptr, true);
                auto* alloc = builder->CreateAlloca(ptrTy, nullptr, itr_nameArg->VariableName);
                builder->CreateStore(argValue, alloc);
                NamedVariable namedVar{
                    .TypeAndValue = *itr_nameArg,
                    .BaseType = ptrTy,
                    .Primary = nullptr,
                    .Storage = alloc,
                    // `alignas(_, N)` on the param: the block is N-aligned, so scope-exit cleanup
                    // frees via __delete_aligned. The call site already checked the arg agrees.
                    .AllocAlignment = itr_nameArg->AllocAlignValue,
                    .IsOwning = true,
                };
                namedVar.RawArrayLengthStorage =
                    AllocaAtEntry(builder->getInt64Ty(), nullptr,
                                  itr_nameArg->VariableName + ".raw_array_count");
                namedVar.PointeeRawArrayLengthStorage = AllocaAtEntry(
                    builder->getInt64Ty(), nullptr,
                    itr_nameArg->VariableName + ".pointee_raw_array_count");
                builder->CreateStore(builder->getInt64(-1),
                    namedVar.PointeeRawArrayLengthStorage);
                // A depth > 1 move pointer's ABI count is an own/pointee pair (see EncodeRawArrayAbiCount).
                llvm::Value* abiCount = rawArrayCountArg != nullptr
                    ? static_cast<llvm::Value*>(rawArrayCountArg)
                    : static_cast<llvm::Value*>(builder->getInt64(-1));
                const bool abiPair = itr_nameArg->PointerDepth > 1 && !itr_nameArg->IsArrayView;
                builder->CreateStore(abiPair ? RawArrayAbiOwnCount(abiCount) : abiCount,
                    namedVar.RawArrayLengthStorage);
                if (abiPair)
                    builder->CreateStore(RawArrayAbiPointeeCount(abiCount),
                        namedVar.PointeeRawArrayLengthStorage);
                RawArrayLengthState lengthState{ !itr_nameArg->IsArrayView, true, {} };
                if (itr_nameArg->IsArrayView)
                    lengthState.SourceParams.push_back(functionParamIndex);
                SetRawArrayLengthStateForStorage(namedVar.Storage, lengthState);
                namedVar.AllocatedByRawNewArray = true;
                RegisterFunctionArgument(itr_nameArg->VariableName, namedVar);
            }
            else if (itr_nameArg->IsMove && itr_nameArg->TypeName == "string")
            {
                // move string parameter: alloca a slot so the destructor can free the buffer on scope exit
                auto* strTy = GetType(*itr_nameArg, nullptr, false);
                auto* alloc = builder->CreateAlloca(strTy, nullptr, itr_nameArg->VariableName);
                builder->CreateStore(argValue, alloc);
                NamedVariable namedVar{
                    .TypeAndValue = *itr_nameArg,
                    .BaseType = strTy,
                    .Primary = nullptr,
                    .Storage = alloc,
                    .IsOwningString = true,
                };
                RegisterFunctionArgument(itr_nameArg->VariableName, namedVar);
            }
            else if (itr_nameArg->IsMove && !itr_nameArg->Pointer)
            {
                // move struct parameter: alloca a slot so the destructor runs on scope exit
                auto* structTy = GetType(*itr_nameArg, nullptr, false);
                // An unresolved generic leaves a registered-but-unsized shell; allocating it
                // asserts inside LLVM ("Cannot getTypeInfo() on a type that is unsized!").
                // Give the slot a sized placeholder and skip the store, but keep BaseType as the
                // shell so member lookup still fails where it should - the accurate diagnostic is
                // the downstream one, and pre-empting it here would report a worse error.
                bool unsizedShell = structTy != nullptr && structTy->isStructTy() && !structTy->isSized();
                auto* slotTy = unsizedShell ? (llvm::Type*)builder->getInt8Ty() : structTy;
                auto* alloc = builder->CreateAlloca(slotTy, nullptr, itr_nameArg->VariableName);
                if (!unsizedShell)
                    RaiseAllocaAlignment(alloc, (GetEffectiveAlignmentForType(
                        itr_nameArg->TypeName, structTy)));
                if (!unsizedShell)
                    builder->CreateStore(argValue, alloc);
                NamedVariable namedVar{
                    .TypeAndValue = *itr_nameArg,
                    .BaseType = structTy,
                    .Primary = nullptr,
                    .Storage = alloc,
                    .IsOwningStruct = true,
                };
                RegisterFunctionArgument(itr_nameArg->VariableName, namedVar);
            }
            else if (!itr_nameArg->Pointer && GetType(*itr_nameArg)->isStructTy())
            {
                // Struct value parameter: store into an alloca so its address is available
                // (e.g. for reflect(), GEP field access, and taking &param).
                auto* structTy = GetType(*itr_nameArg);
                // Same unsized-shell handling as the move-struct arm above.
                bool unsizedShell = structTy != nullptr && structTy->isStructTy() && !structTy->isSized();
                auto* slotTy = unsizedShell ? (llvm::Type*)builder->getInt8Ty() : structTy;
                // An alias-return source param arrives as the caller's copy slot
                // (ParamIsAliasReturnSlot): that slot IS the parameter, so `return w` names it.
                // An in-place param arrives as the caller's slot address: it IS the parameter.
                const bool callerSlot = inPlaceStorageParam || (abiSlot == nullptr && !unsizedShell
                    && argValue->getType()->isPointerTy());
                llvm::Value* alloc = callerSlot ? argValue
                    : builder->CreateAlloca(slotTy, nullptr, itr_nameArg->VariableName);
                if (!unsizedShell && !callerSlot)
                    RaiseAllocaAlignment(llvm::cast<llvm::AllocaInst>(alloc), (
                        GetEffectiveAlignmentForType(itr_nameArg->TypeName, structTy)));
                if (!unsizedShell && !callerSlot)
                    builder->CreateStore(argValue, alloc);
                NamedVariable namedVar{
                    .TypeAndValue = *itr_nameArg,
                    .BaseType = structTy,
                    .Storage = alloc,
                };
                // A plain by-value OWNING-VALUE param (string/owning struct/fat closure) that is
                // NOT a sink borrows the caller's value - the caller keeps ownership. Mark it so a
                // downstream consuming call (a sink/`move`/unique param) is rejected, not laundered.
                // A consume-inferred sink of a COPYABLE type does NOT consume (store is a copy), so
                // it is still a borrow here - OwningSinkConsumesConcrete makes that call per T.
                // A by-value core unique<X> param is a synthesized sink, exactly as the
                // `unique X*` spelling it desugars from: the callee owns it on entry.
                bool coreUniqueValueParam = !itr_nameArg->Pointer
                    && IsCoreUniqueType(itr_nameArg->TypeName);
                if (!OwningSinkConsumesConcrete(*itr_nameArg) && !itr_nameArg->IsMove
                    && !itr_nameArg->IsAlias
                    && !(ownsCFlatExternParams && CFlatExternOwnsByValueParam(*itr_nameArg))
                    && !coreUniqueValueParam
                    && IsOwningValueOrClosureType(itr_nameArg->TypeName))
                    namedVar.IsBorrowedOwningValue = true;
                // 8a: an owning sink that CONSUMES for this concrete type (a non-copyable owner) OWNS
                // the value on entry. A path that does not move it out must release it at scope exit,
                // or the poisoned caller's value leaks. Marking it owning routes it through the
                // scope-exit full destructor (a no-op on a moved-out/nulled slot, same as a local).
                if ((OwningSinkConsumesConcrete(*itr_nameArg) || coreUniqueValueParam)
                    && IsOwningValueType(itr_nameArg->TypeName)
                    && !IsCopyableType(itr_nameArg->TypeName))
                    namedVar.IsOwningStruct = true;
                if (ResolveTypeAlias(itr_nameArg->TypeName) == "string"
                    && (itr_nameArg->IsConsumeInferredSink || itr_nameArg->IsInterfaceSink)
                    && OwningSinkConsumesConcrete(*itr_nameArg))
                    namedVar.IsOwningString = true;
                if (ownsCFlatExternParams && CFlatExternOwnsByValueParam(*itr_nameArg))
                    namedVar.IsOwningStruct = true;
                RegisterFunctionArgument(itr_nameArg->VariableName, namedVar);
            }
            else
            {
                // Alloca all remaining params (scalars and non-owning pointers) so they
                // are writable (CreateStore targets) just like local variables.
                auto* ty = GetType(*itr_nameArg, nullptr, itr_nameArg->Pointer);
                auto* alloc = builder->CreateAlloca(ty, nullptr, itr_nameArg->VariableName);
                builder->CreateStore(argValue, alloc);
                NamedVariable namedVar
                {
                    .TypeAndValue = *itr_nameArg,
                    .BaseType = ty,
                    .Storage = alloc,
                };
                // Non-move pointer parameters borrow from the caller. Track this so we can
                // reject 'delete' on the param or any local that aliases it via assignment/cast.
                if (itr_nameArg->Pointer && !itr_nameArg->IsMove)
                {
                    namedVar.IsBorrowed = true;
                    namedVar.BorrowedOrigin = itr_nameArg->VariableName;
                    namedVar.PointeeRawArrayLengthStorage = AllocaAtEntry(
                        builder->getInt64Ty(), nullptr,
                        itr_nameArg->VariableName + ".pointee_raw_array_count");
                    builder->CreateStore(rawArrayCountArg != nullptr
                            && itr_nameArg->ValuePointerDepth() > 1
                            && !itr_nameArg->IsMove
                            && !itr_nameArg->IsArrayView
                        ? static_cast<llvm::Value*>(rawArrayCountArg)
                        : static_cast<llvm::Value*>(builder->getInt64(-1)),
                        namedVar.PointeeRawArrayLengthStorage);
                }
                if (itr_nameArg->IsArrayView && rawArrayCountArg != nullptr)
                {
                    namedVar.RawArrayLengthStorage = AllocaAtEntry(
                        builder->getInt64Ty(), nullptr,
                        itr_nameArg->VariableName + ".raw_array_count");
                    builder->CreateStore(rawArrayCountArg, namedVar.RawArrayLengthStorage);
                    RawArrayLengthState lengthState{ false, true, {} };
                    lengthState.SourceParams.push_back(functionParamIndex);
                    SetRawArrayLengthStateForStorage(namedVar.Storage, lengthState);
                }
                RegisterFunctionArgument(itr_nameArg->VariableName, namedVar);
            }
            if (symbolSink_ && !itr_nameArg->VariableName.empty())
                symbolSink_->RegisterVariable(itr_nameArg->VariableName, itr_nameArg->TypeName,
                                              SpellTypeForSymbolDump(*this, *itr_nameArg));

            RecordMoveGenBind(itr_nameArg->VariableName); // fresh parameter binding

        }

        currentFunction = fn;
        autoVaListAlloca = nullptr;
        operandSources_.reset();   // the finished body's entries; a nested build parked its own
        // Deferred loop-delete records belong to one function; a new function starts with none.
        deferredOwnedElementDeletes_.erase(fn);
        // Per-function call state: a stale value from the last function must not match this one.
        lastUniqueOwningCallResult = nullptr;
        lastTernaryJoinValue = nullptr;
        lastTernaryJoinArms = 0;
        lastTernaryJoinShape = {};
    }

llvm::DIType* LLVMBackend::GetDIType(const TypeAndValue& tv)
{
        using namespace llvm::dwarf;
        const llvm::DataLayout& DL = module->getDataLayout();
        unsigned ptrBits = DL.getPointerSizeInBits();

        // Fixed-size array: T[N] - wrap element DI in an array DIType.
        if (tv.ConstArraySize > 0)
        {
            TypeAndValue elem = tv;
            elem.ConstArraySize = 0;
            if (elem.Rare.engaged()) elem.Rare.mut().ConstInnerDimensions.clear();
            auto* elemDI = GetDIType(elem);
            auto* elemTy = GetType(elem, nullptr, elem.Pointer);
            uint64_t total = DL.getTypeAllocSizeInBits(elemTy) * tv.ConstArraySize;
            llvm::SmallVector<llvm::Metadata*, 1> subs;
            subs.push_back(diBuilder->getOrCreateSubrange(0, (int64_t)tv.ConstArraySize));
            return diBuilder->createArrayType(total, 0, elemDI,
                diBuilder->getOrCreateArray(subs));
        }

        // Function pointer: build subroutine + pointer wrapper.
        if (tv.IsFunctionPointer)
        {
            std::vector<llvm::Metadata*> types;
            TypeAndValue retTV;
            retTV.TypeName = tv.Rare.get().FuncPtrReturnTypeName;
            retTV.Pointer = tv.FuncPtrReturnPointer;
            types.push_back((retTV.TypeName == "void" && !retTV.Pointer)
                ? nullptr : (llvm::Metadata*)GetDIType(retTV));
            for (const auto& p : tv.Rare.get().FuncPtrParams)
            {
                TypeAndValue pTV; pTV.TypeName = p.TypeName; pTV.Pointer = p.Pointer;
                types.push_back(GetDIType(pTV));
            }
            auto srt = diBuilder->createSubroutineType(
                diBuilder->getOrCreateTypeArray(types));
            return diBuilder->createPointerType(srt, ptrBits);
        }

        // Pointer wrapper: strip and recurse on base.
        if (tv.Pointer)
        {
            TypeAndValue base = tv;
            base.Pointer = false;
            auto* baseDI = GetDIType(base);
            return diBuilder->createPointerType(baseDI, ptrBits);
        }

        // Interface fat pointer {i8* vtable, i8* data} - cached once.
        if (tv.IsFatInterfaceValue())
        {
            auto it = diTypeCache.find("__interface_fatptr");
            if (it != diTypeCache.end()) return it->second;
            auto i8DI = diBuilder->createBasicType("i8", 8, DW_ATE_unsigned_char);
            auto i8Ptr = diBuilder->createPointerType(i8DI, ptrBits);
            std::vector<llvm::Metadata*> members = {
                diBuilder->createMemberType(compileUnit, "vtable", diFile, 0,
                    ptrBits, ptrBits, 0, llvm::DINode::FlagZero, i8Ptr),
                diBuilder->createMemberType(compileUnit, "data", diFile, 0,
                    ptrBits, ptrBits, ptrBits, llvm::DINode::FlagZero, i8Ptr),
            };
            auto fatTy = diBuilder->createStructType(compileUnit, "__interface",
                diFile, 0, ptrBits * 2, ptrBits, llvm::DINode::FlagZero, nullptr,
                diBuilder->getOrCreateArray(members));
            diTypeCache["__interface_fatptr"] = fatTy;
            return fatTy;
        }

        // Cache lookup for basic + struct types.
        auto cacheIt = diTypeCache.find(tv.TypeName);
        if (cacheIt != diTypeCache.end()) return cacheIt->second;

        llvm::DIType* basic = nullptr;
        if      (tv.TypeName == "int")    basic = diBuilder->createBasicType("int", 32, DW_ATE_signed);
        else if (tv.TypeName == "char")   basic = diBuilder->createBasicType("char", 8, DW_ATE_signed_char);
        else if (tv.TypeName == "short")  basic = diBuilder->createBasicType("short", 16, DW_ATE_signed);
        else if (tv.TypeName == "long")   basic = diBuilder->createBasicType("long", longBits_, DW_ATE_signed);
        else if (tv.TypeName == "ulong")  basic = diBuilder->createBasicType("ulong", longBits_, DW_ATE_unsigned);
        else if (tv.TypeName == "float")  basic = diBuilder->createBasicType("float", 32, DW_ATE_float);
        else if (tv.TypeName == "double") basic = diBuilder->createBasicType("double", 64, DW_ATE_float);
        else if (tv.TypeName == "longdouble") basic = diBuilder->createBasicType("long double", 64, DW_ATE_float);
        else if (tv.TypeName == "bool")   basic = diBuilder->createBasicType("bool", 1, DW_ATE_boolean);
        else if (tv.TypeName == "i8")     basic = diBuilder->createBasicType("i8", 8, DW_ATE_signed);
        else if (tv.TypeName == "i16")    basic = diBuilder->createBasicType("i16", 16, DW_ATE_signed);
        else if (tv.TypeName == "i32")    basic = diBuilder->createBasicType("i32", 32, DW_ATE_signed);
        else if (tv.TypeName == "i64")    basic = diBuilder->createBasicType("i64", 64, DW_ATE_signed);
        else if (tv.TypeName == "i128")   basic = diBuilder->createBasicType("i128", 128, DW_ATE_signed);
        else if (tv.TypeName == "u8")     basic = diBuilder->createBasicType("u8", 8, DW_ATE_unsigned);
        else if (tv.TypeName == "u16")    basic = diBuilder->createBasicType("u16", 16, DW_ATE_unsigned);
        else if (tv.TypeName == "u32")    basic = diBuilder->createBasicType("u32", 32, DW_ATE_unsigned);
        else if (tv.TypeName == "u64")    basic = diBuilder->createBasicType("u64", 64, DW_ATE_unsigned);
        else if (tv.TypeName == "u128")   basic = diBuilder->createBasicType("u128", 128, DW_ATE_unsigned);
        else if (tv.TypeName == "c8")     basic = diBuilder->createBasicType("c8", 8, DW_ATE_unsigned_char);
        else if (tv.TypeName == "c16")    basic = diBuilder->createBasicType("c16", 16, DW_ATE_unsigned);
        else if (tv.TypeName == "c32")    basic = diBuilder->createBasicType("c32", 32, DW_ATE_unsigned);
        else if (tv.TypeName == "wchar")  basic = diBuilder->createBasicType("wchar", wcharBits_,
            wcharSigned_ ? DW_ATE_signed : DW_ATE_unsigned);
        else if (tv.TypeName == "void")   basic = diBuilder->createUnspecifiedType("void");

        if (basic)
        {
            diTypeCache[tv.TypeName] = basic;
            return basic;
        }

        // Struct (including generic instantiations like Box$int and the built-in `string`).
        auto sdIt = dataStructures.find(tv.TypeName);
        if (sdIt != dataStructures.end() && sdIt->second.StructType != nullptr
            && !sdIt->second.StructType->isOpaque())
        {
            auto* st = sdIt->second.StructType;
            uint64_t sizeBits = DL.getTypeAllocSizeInBits(st);
            uint64_t alignBits = (uint64_t)DL.getABITypeAlign(st).value() * 8;
            const llvm::StructLayout* SL = DL.getStructLayout(st);

            // Forward-declare into cache before recursing into fields so that self-referential
            // or mutually-recursive structs resolve without infinite recursion.
            auto fwd = diBuilder->createReplaceableCompositeType(
                llvm::dwarf::DW_TAG_structure_type, tv.TypeName, compileUnit, diFile, 0);
            diTypeCache[tv.TypeName] = fwd;

            std::vector<llvm::Metadata*> members;
            const auto& fields = sdIt->second.StructFields;
            for (size_t i = 0; i < fields.size(); ++i)
            {
                const auto& f = fields[i];
                if (f.IsPadding) continue;   // synthetic alignment slot: not a member
                const unsigned element = CxxFieldElementIndex(sdIt->second, (unsigned)i);
                if (element != std::numeric_limits<unsigned>::max()
                    && element >= st->getNumElements()) continue;
                auto* fDI = GetDIType(f);
                uint64_t fSize = 0;
                uint64_t fAlign = 0;
                uint64_t fOffset = 0;
                if (element == std::numeric_limits<unsigned>::max())
                {
                    // Clang retains zero-storage [[no_unique_address]] members in DWARF
                    // with the member type's size and the record's semantic field offset.
                    fSize = fDI->getSizeInBits();
                    fAlign = fDI->getAlignInBits();
                    fOffset = sdIt->second.CxxFieldOffsets[i] * 8;
                }
                else
                {
                    auto* fieldTy = st->getElementType(element);
                    fSize = DL.getTypeAllocSizeInBits(fieldTy);
                    fAlign = (uint64_t)DL.getABITypeAlign(fieldTy).value() * 8;
                    fOffset = SL->getElementOffsetInBits(element);
                }
                members.push_back(diBuilder->createMemberType(
                    fwd, f.VariableName, diFile, 0,
                    fSize, (uint32_t)fAlign, fOffset, llvm::DINode::FlagZero, fDI));
            }

            auto real = diBuilder->createStructType(
                compileUnit, tv.TypeName, diFile, 0,
                sizeBits, (uint32_t)alignBits, llvm::DINode::FlagZero, nullptr,
                diBuilder->getOrCreateArray(members));

            fwd->replaceAllUsesWith(real);
            diTypeCache[tv.TypeName] = real;
            return real;
        }

        // Unknown / opaque - leave as unspecified so the debugger at least knows the name.
        // Do NOT cache: a struct may be opaque now and become real later (e.g. generic before body layout).
        return diBuilder->createUnspecifiedType(SpellType(*this, tv));
    }

void LLVMBackend::RegisterBuiltinString()
{
        auto* ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* i32Ty = builder->getInt32Ty();

        auto* strTy = llvm::StructType::getTypeByName(*context, "string");
        if (!strTy)
            strTy = llvm::StructType::create(*context, { ptrTy, i32Ty }, "string");

        DeclTypeAndValue ptrField;
        ptrField.TypeName = "char";
        ptrField.VariableName = "_ptr";
        ptrField.Pointer = true;
        // `(const char)*`: a borrowed string may wrap a literal; data_mut() copies before writing.
        ptrField.ConstMask = 1;

        DeclTypeAndValue lenField;
        lenField.TypeName = "i32";
        lenField.VariableName = "_len";

        dataStructures["string"].StructType = strTy;
        dataStructures["string"].StructFields = { ptrField, lenField };

        // Create string() default constructor -> string{nullptr, 0}
        {
            auto* fnTy = llvm::FunctionType::get(strTy, {}, false);
            auto* fn = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage, "string.ctor", *module);
            auto* entry = llvm::BasicBlock::Create(*context, "entry", fn);
            llvm::IRBuilder<> b(entry);
            b.CreateRet(llvm::ConstantAggregateZero::get(strTy));

            FunctionSymbol sym;
            sym.UniqueName = "string.ctor";
            sym.Function = fn;
            sym.ReturnType = TypeAndValue{ "string", "", false };
            sym.Parameters = {};
            functionTable["string"].push_back(sym);
            RecordLastFunctionSymbol("string");
        }

        // string.data/length/hash are library functions in core/string.cb. Only the bare
        // {i8*,i32} layout + default ctor live here for bootstrap (literal typing, __FILE__).

        // String destructor is registered lazily via EnsureStringDtorRegistered()
        // so that the C `free` function is available in the function table first.
    }

void LLVMBackend::RegisterBuiltinStrConcat()
{
        auto* i8Ty     = builder->getInt8Ty();
        auto* ptrTy    = cflat_llvm::PointerTo(i8Ty);
        auto* ptrPtrTy = cflat_llvm::PointerTo(ptrTy);
        auto* i32Ty    = builder->getInt32Ty();
        auto* i32PtrTy = cflat_llvm::PointerTo(i32Ty);
        auto* i64Ty    = builder->getInt64Ty();
        auto* strTy    = llvm::StructType::getTypeByName(*context, "string");

        // Use the function-table overload of malloc so that on Win32 we get the
        // i64-wrapper (_malloc_U8Ptr_i64_) rather than the raw extern malloc(i32).
        auto* mallocFn = GetFunction("malloc");
        if (!mallocFn)
        {
            auto* mallocTy = llvm::FunctionType::get(ptrTy, { i64Ty }, false);
            mallocFn = llvm::dyn_cast<llvm::Function>(
                module->getOrInsertFunction("malloc", mallocTy).getCallee());
        }

        auto* fnTy = llvm::FunctionType::get(strTy, { ptrPtrTy, i32PtrTy, i32Ty }, false);
        auto* fn   = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage, "__strconcat", *module);
        auto  argIt    = fn->arg_begin();
        auto* argPtrs  = &*argIt++;  argPtrs->setName("ptrs");
        auto* argLens  = &*argIt++;  argLens->setName("lens");
        auto* argCount = &*argIt;    argCount->setName("count");

        auto* entryBB = llvm::BasicBlock::Create(*context, "entry",    fn);
        auto* sumCond = llvm::BasicBlock::Create(*context, "sum.cond", fn);
        auto* sumBody = llvm::BasicBlock::Create(*context, "sum.body", fn);
        auto* allocBB = llvm::BasicBlock::Create(*context, "alloc",    fn);
        auto* cpyCond = llvm::BasicBlock::Create(*context, "cpy.cond", fn);
        auto* cpyBody = llvm::BasicBlock::Create(*context, "cpy.body", fn);
        auto* cpyNext = llvm::BasicBlock::Create(*context, "cpy.next", fn);
        auto* nullBB  = llvm::BasicBlock::Create(*context, "null",     fn);

        llvm::IRBuilder<> rb(entryBB);
        auto* totalA = rb.CreateAlloca(i32Ty, nullptr, "total");
        auto* bufA   = rb.CreateAlloca(ptrTy, nullptr, "buf");
        auto* dstA   = rb.CreateAlloca(ptrTy, nullptr, "dst");
        auto* idxA   = rb.CreateAlloca(i32Ty, nullptr, "idx");
        rb.CreateStore(rb.getInt32(0), totalA);
        rb.CreateStore(rb.getInt32(0), idxA);
        rb.CreateBr(sumCond);

        // Sum loop: total = sum of all segment lengths
        rb.SetInsertPoint(sumCond);
        rb.CreateCondBr(rb.CreateICmpSLT(rb.CreateLoad(i32Ty, idxA), argCount), sumBody, allocBB);
        rb.SetInsertPoint(sumBody);
        {
            auto* i   = rb.CreateLoad(i32Ty, idxA);
            auto* len = rb.CreateLoad(i32Ty, rb.CreateGEP(i32Ty, argLens, i));
            rb.CreateStore(rb.CreateAdd(rb.CreateLoad(i32Ty, totalA), len), totalA);
            rb.CreateStore(rb.CreateAdd(i, rb.getInt32(1)), idxA);
            rb.CreateBr(sumCond);
        }

        // Allocate buffer: total + 1 bytes
        rb.SetInsertPoint(allocBB);
        {
            auto* total   = rb.CreateLoad(i32Ty, totalA);
            auto* total64 = rb.CreateSExt(total, i64Ty);
            auto* buf     = rb.CreateCall(mallocFn, { rb.CreateAdd(total64, rb.getInt64(1)) }, "buf");
            rb.CreateStore(buf, bufA);
            rb.CreateStore(buf, dstA);
            rb.CreateStore(rb.getInt32(0), idxA);
            rb.CreateBr(cpyCond);
        }

        // Copy loop: iterate over segments
        rb.SetInsertPoint(cpyCond);
        rb.CreateCondBr(rb.CreateICmpSLT(rb.CreateLoad(i32Ty, idxA), argCount), cpyBody, nullBB);

        rb.SetInsertPoint(cpyBody);
        {
            auto* i      = rb.CreateLoad(i32Ty, idxA);
            auto* src    = rb.CreateLoad(ptrTy,  rb.CreateGEP(ptrTy,  argPtrs, i));
            auto* segLen = rb.CreateLoad(i32Ty,  rb.CreateGEP(i32Ty,  argLens, i));
            auto* jA     = rb.CreateAlloca(i32Ty, nullptr, "j");
            rb.CreateStore(rb.getInt32(0), jA);
            auto* bCond  = llvm::BasicBlock::Create(*context, "b.cond", fn);
            auto* bBody  = llvm::BasicBlock::Create(*context, "b.body", fn);
            rb.CreateBr(bCond);
            rb.SetInsertPoint(bCond);
            rb.CreateCondBr(rb.CreateICmpSLT(rb.CreateLoad(i32Ty, jA), segLen), bBody, cpyNext);
            rb.SetInsertPoint(bBody);
            {
                auto* j2     = rb.CreateLoad(i32Ty, jA);
                auto* dstNow = rb.CreateLoad(ptrTy, dstA);
                auto* byte   = rb.CreateLoad(i8Ty, rb.CreateGEP(i8Ty, src, j2));
                rb.CreateStore(byte, rb.CreateGEP(i8Ty, dstNow, j2));
                rb.CreateStore(rb.CreateAdd(j2, rb.getInt32(1)), jA);
                rb.CreateBr(bCond);
            }
        }

        rb.SetInsertPoint(cpyNext);
        {
            auto* i      = rb.CreateLoad(i32Ty, idxA);
            auto* segLen = rb.CreateLoad(i32Ty, rb.CreateGEP(i32Ty, argLens, i));
            auto* dst    = rb.CreateLoad(ptrTy, dstA);
            auto* sLen64 = rb.CreateSExt(segLen, i64Ty);
            rb.CreateStore(rb.CreateGEP(i8Ty, dst, sLen64), dstA);
            rb.CreateStore(rb.CreateAdd(i, rb.getInt32(1)), idxA);
            rb.CreateBr(cpyCond);
        }

        // Null-terminate the concatenated buffer, build and return a string struct by value.
        rb.SetInsertPoint(nullBB);
        {
            rb.CreateStore(rb.getInt8(0), rb.CreateLoad(ptrTy, dstA));
            llvm::Value* strVal = llvm::UndefValue::get(strTy);
            strVal = rb.CreateInsertValue(strVal, rb.CreateLoad(ptrTy,  bufA),   { 0u });
            // The concatenated buffer is freshly malloc'd: set _len's high OWNED bit so the
            // result owns it (string-redesign FINAL MODEL). length() masks the bit back off.
            auto* ownedLen = rb.CreateOr(rb.CreateLoad(i32Ty, totalA), rb.getInt32(0x80000000));
            strVal = rb.CreateInsertValue(strVal, ownedLen, { 1u });
            rb.CreateRet(strVal);
        }

        FunctionSymbol sym;
        sym.UniqueName = "__strconcat";
        sym.Function   = fn;
        sym.ReturnType = TypeAndValue{ "string", "", false, false };
        sym.Parameters = {
            TypeAndValue{ "i8",  "ptrs",  true,  false },
            TypeAndValue{ "i32", "lens",  true,  false },
            TypeAndValue{ "i32", "count", false, false },
        };
        functionTable["__strconcat"].push_back(sym);
        RecordLastFunctionSymbol("__strconcat");
    }

void LLVMBackend::Init()
{
        context = std::make_unique<llvm::LLVMContext>();
        module = std::make_unique<llvm::Module>("cflat", *context);
        builder = std::make_unique<llvm::IRBuilder<>>(*context);

        // Pre-register the built-in `string` value type { i8* _ptr, i32 _len }.
        RegisterBuiltinString();

        // Pre-register the closure fat type { i8* code, i8* env } (lambda Option A).
        // Dtor + copy registered lazily when function.cb env primitives are available.
        RegisterBuiltinClosure();
    }

void LLVMBackend::RegisterBuiltinClosure()
{
        auto* closureTy = GetClosureFatPtrType();

        DeclTypeAndValue codeField;
        codeField.TypeName = "i8";
        codeField.VariableName = "code";
        codeField.Pointer = true;

        DeclTypeAndValue envField;
        envField.TypeName = "i8";
        envField.VariableName = "env";
        envField.Pointer = true;

        dataStructures["__closure_fat_ptr"].StructType = closureTy;
        dataStructures["__closure_fat_ptr"].StructFields = { codeField, envField };
        builtinStructDefaults_.insert("__closure_fat_ptr");
    }

void LLVMBackend::EnsureClosureLifetimeRegistered()
{
        if (closureLifetimeRegistered) return;

        // Resolve the library primitives. If function.cb has not been compiled yet (e.g. a
        // closure appears in a core file imported before it), defer - try again on next use.
        auto* freeFn  = GetFunction("__closure_env_free");
        auto* cloneFn = GetFunction("__closure_env_clone");
        if (!freeFn || !cloneFn) return;
        closureLifetimeRegistered = true;

        auto* closureTy = GetClosureFatPtrType();
        auto* i8PtrTy   = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* voidTy    = llvm::Type::getVoidTy(*context);
        auto* i64Ty     = builder->getInt64Ty();
        auto* i32Ty     = builder->getInt32Ty();

        // A per-closure capture-cleanup fn (`void(i8* dst, i8* src, i32 mode)`) is stashed in the
        // env header at (captures - 8) by __closure_env_new, or null for a scalar-only closure.
        // Load it from a TAGGED, non-null owned env; returns null if env is null/borrowed/no-cleanup.
        auto* cleanupFnTy = llvm::FunctionType::get(voidTy, { i8PtrTy, i8PtrTy, i32Ty }, false);
        auto loadCleanup = [&](llvm::IRBuilder<>& b, llvm::Value* env) -> llvm::Value* {
            auto* envInt  = b.CreatePtrToInt(env, i64Ty);
            auto* capAddr = b.CreateAnd(envInt, b.getInt64(~(uint64_t)1));
            auto* slotAddr = b.CreateSub(capAddr, b.getInt64(8));
            auto* slotPtr = b.CreateIntToPtr(slotAddr, cflat_llvm::PointerTo(cflat_llvm::PointerTo(cleanupFnTy)));
            return b.CreateLoad(cflat_llvm::PointerTo(cleanupFnTy), slotPtr, "cleanupfn");
        };
        auto envIsOwned = [&](llvm::IRBuilder<>& b, llvm::Value* env) -> llvm::Value* {
            auto* envInt = b.CreatePtrToInt(env, i64Ty);
            return b.CreateICmpNE(b.CreateAnd(envInt, b.getInt64(1)), b.getInt64(0));
        };
        auto capPtrOf = [&](llvm::IRBuilder<>& b, llvm::Value* env) -> llvm::Value* {
            auto* envInt  = b.CreatePtrToInt(env, i64Ty);
            auto* capAddr = b.CreateAnd(envInt, b.getInt64(~(uint64_t)1));
            return b.CreateIntToPtr(capAddr, i8PtrTy);
        };

        // Destructor: destruct owning captures (via the header cleanup fn), free the heap env
        // (no-op if borrowed/null), and null the field.
        {
            auto* dtorTy = llvm::FunctionType::get(voidTy, { cflat_llvm::PointerTo(closureTy) }, false);
            auto* dtorFn = llvm::Function::Create(dtorTy, llvm::Function::InternalLinkage,
                                                  "__closure_fat_ptr.dtor", *module);
            dtorFn->arg_begin()->setName("self");
            auto* entry = llvm::BasicBlock::Create(*context, "entry", dtorFn);
            auto* ownBB = llvm::BasicBlock::Create(*context, "owned", dtorFn);
            auto* callBB = llvm::BasicBlock::Create(*context, "callcleanup", dtorFn);
            auto* freeBB = llvm::BasicBlock::Create(*context, "freeenv", dtorFn);
            llvm::IRBuilder<> b(entry);
            auto* self   = &*dtorFn->arg_begin();
            auto* envPtr = b.CreateStructGEP(closureTy, self, 1, "envfield");
            auto* env    = b.CreateLoad(i8PtrTy, envPtr, "env");
            b.CreateCondBr(envIsOwned(b, env), ownBB, freeBB);

            b.SetInsertPoint(ownBB);
            auto* cleanup = loadCleanup(b, env);
            b.CreateCondBr(b.CreateICmpNE(cleanup,
                llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(cleanupFnTy))), callBB, freeBB);

            b.SetInsertPoint(callBB);
            b.CreateCall(cleanupFnTy, cleanup,
                { capPtrOf(b, env), llvm::ConstantPointerNull::get(i8PtrTy), b.getInt32(0) });
            b.CreateBr(freeBB);

            b.SetInsertPoint(freeBB);
            b.CreateCall(freeFn->getFunctionType(), freeFn, { env });
            b.CreateStore(llvm::ConstantPointerNull::get(i8PtrTy), envPtr);
            b.CreateRetVoid();
            dtorFn->addFnAttr(kClosureDtorAttr);
            RegisterDestructor("__closure_fat_ptr", dtorFn);
        }

        // Registered so HasCopyOverloadFor short-circuits memberwise synth, which would
        // shallow-copy the env pointer and double-free.
        {
            auto* copyTy = llvm::FunctionType::get(closureTy, { closureTy }, false);
            auto* copyFn = llvm::Function::Create(copyTy, llvm::Function::InternalLinkage,
                                                  "__closure_fat_ptr.copy", *module);
            copyFn->arg_begin()->setName("self");
            auto* entry  = llvm::BasicBlock::Create(*context, "entry", copyFn);
            auto* ownBB  = llvm::BasicBlock::Create(*context, "owned", copyFn);
            auto* callBB = llvm::BasicBlock::Create(*context, "callcleanup", copyFn);
            auto* doneBB = llvm::BasicBlock::Create(*context, "done", copyFn);
            llvm::IRBuilder<> b(entry);
            auto* self   = &*copyFn->arg_begin();
            auto* code   = b.CreateExtractValue(self, { 0u }, "code");
            auto* env    = b.CreateExtractValue(self, { 1u }, "env");
            auto* newEnv = b.CreateCall(cloneFn->getFunctionType(), cloneFn, { env }, "clonedenv");
            // Deep-copy owning captures into the fresh env (the byte-clone left them aliasing src).
            b.CreateCondBr(envIsOwned(b, newEnv), ownBB, doneBB);

            b.SetInsertPoint(ownBB);
            auto* cleanup = loadCleanup(b, newEnv);
            b.CreateCondBr(b.CreateICmpNE(cleanup,
                llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(cleanupFnTy))), callBB, doneBB);

            b.SetInsertPoint(callBB);
            b.CreateCall(cleanupFnTy, cleanup, { capPtrOf(b, newEnv), capPtrOf(b, env), b.getInt32(1) });
            b.CreateBr(doneBB);

            b.SetInsertPoint(doneBB);
            llvm::Value* fat = llvm::UndefValue::get(closureTy);
            fat = b.CreateInsertValue(fat, code,   { 0u });
            fat = b.CreateInsertValue(fat, newEnv, { 1u });
            b.CreateRet(fat);

            FunctionSymbol sym;
            sym.UniqueName = "__closure_fat_ptr.copy";
            sym.Function   = copyFn;
            sym.ReturnType = TypeAndValue{ "__closure_fat_ptr", "", false };
            sym.ReturnType.IsMove = true;   // the fresh clone is owned by the caller
            sym.Parameters = { TypeAndValue{ "__closure_fat_ptr", "self", false } };
            functionTable["copy"].push_back(sym);
            RecordLastFunctionSymbol("copy");
        }
    }

void LLVMBackend::RegisterEncodedClosureType(const std::string& encodedName, const TypeAndValue& sig)
{
        if (auto existing = encodedClosureTypes_.find(encodedName); existing != encodedClosureTypes_.end())
        {
            if (existing->second.Rare.get().DiagnosticTypeName.empty() && !sig.Rare.get().DiagnosticTypeName.empty())
                existing->second.Rare.mut().DiagnosticTypeName = sig.Rare.get().DiagnosticTypeName;
            return;
        }
        encodedClosureTypes_[encodedName] = sig;
        EnsureClosureLifetimeRegistered();

        if (!sig.IsThinFnPtr())
        {
            // Fat owning closure: alias the closure fat struct + its dtor so the encoded name is an
            // owning value type (container frees envs; GetType resolves; pointer-wrap works).
            auto& base = dataStructures["__closure_fat_ptr"];
            auto& ds = dataStructures[encodedName];
            ds.StructType   = base.StructType;
            ds.StructFields = base.StructFields;
            ds.Destructor   = base.Destructor;
            // Bind clone-by-default to the closure copy so a copy request deep-clones the env rather
            // than falling back to the memberwise synth (which shallow-shares env -> double-free).
            if (auto* copyFn = module->getFunction("__closure_fat_ptr.copy"))
            {
                FunctionSymbol sym;
                sym.UniqueName = encodedName + ".copy";
                sym.Function   = copyFn;
                sym.ReturnType = TypeAndValue{ encodedName, "", false };
                sym.ReturnType.IsMove = true;
                sym.Parameters = { TypeAndValue{ encodedName, "self", false } };
                functionTable["copy"].push_back(sym);
                RecordLastFunctionSymbol("copy");
            }
        }
        // Thin C fn ptr: a bare code pointer, exactly like a non-generic `function<T>` value. It
        // gets NO struct backing - GetType lowers the encoded name straight to the fn-ptr type.
    }

bool LLVMBackend::IsEncodedClosureType(const std::string& name) const
{
        return encodedClosureTypes_.count(name) != 0;
    }

bool LLVMBackend::IsThinEncodedClosureType(const std::string& name) const
{
        auto it = encodedClosureTypes_.find(name);
        return it != encodedClosureTypes_.end() && it->second.IsThinFnPtr();
    }

std::string LLVMBackend::SpellEncodedClosureType(const TypeAndValue& enc) const
{
        return SpellType(*this, enc);
    }

bool LLVMBackend::IsFatEncodedClosureType(const std::string& name) const
{
        auto it = encodedClosureTypes_.find(name);
        return it != encodedClosureTypes_.end() && !it->second.IsThinFnPtr();
    }

const LLVMBackend::TypeAndValue* LLVMBackend::GetEncodedClosureType(const std::string& name) const
{
        auto it = encodedClosureTypes_.find(name);
        return it == encodedClosureTypes_.end() ? nullptr : &it->second;
    }

void LLVMBackend::EnsureStringDtorRegistered()
{
        if (stringDtorRegistered) return;
        stringDtorRegistered = true;

        auto* strTy = llvm::StructType::getTypeByName(*context, "string");
        if (!strTy) return;

        // Prefer operator delete (allocator-aware) over raw free.
        // operator delete is from memory.cb which is imported before string.cb.
        auto* freeFn  = GetFunction("operator delete");
        if (!freeFn) freeFn = module->getFunction("free");
        if (!freeFn) return;   // neither available yet; destructor cannot be created

        auto* voidTy   = llvm::Type::getVoidTy(*context);
        auto* ptrTy    = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* strPtrTy = cflat_llvm::PointerTo(strTy);

        auto* dtorFnTy = llvm::FunctionType::get(voidTy, { strPtrTy }, false);
        auto* dtorFn   = llvm::Function::Create(dtorFnTy, llvm::Function::InternalLinkage, "string.dtor", *module);
        dtorFn->arg_begin()->setName("self");

        auto* entry = llvm::BasicBlock::Create(*context, "entry", dtorFn);
        llvm::IRBuilder<> b(entry);

        auto* i32Ty   = b.getInt32Ty();
        auto* self    = &*dtorFn->arg_begin();
        auto* ptrPtr  = b.CreateStructGEP(strTy, self, 0, "ptrfield");
        auto* lenPtr  = b.CreateStructGEP(strTy, self, 1, "lenfield");
        auto* ptr     = b.CreateLoad(ptrTy, ptrPtr, "ptr");
        auto* len     = b.CreateLoad(i32Ty, lenPtr, "len");
        auto* nullPtr = llvm::ConstantPointerNull::get(ptrTy);
        // Free iff this string OWNS its buffer (_len high bit = OWNED flag).
        // Borrowed strings (literals, char* wraps) have bit clear - safe to call dtor on ANY string.
        auto* isOwned   = b.CreateICmpNE(
            b.CreateAnd(len, b.getInt32(0x80000000)), b.getInt32(0), "is_owned");
        auto* isNotNull = b.CreateICmpNE(ptr, nullPtr, "is_not_null");
        auto* shouldFree = b.CreateAnd(isOwned, isNotNull, "should_free");
        auto* freeBlock = llvm::BasicBlock::Create(*context, "free", dtorFn);
        auto* doneBlock = llvm::BasicBlock::Create(*context, "done", dtorFn);
        b.CreateCondBr(shouldFree, freeBlock, doneBlock);
        b.SetInsertPoint(freeBlock);
        b.CreateCall(freeFn->getFunctionType(), freeFn, { ptr });
        b.CreateBr(doneBlock);
        b.SetInsertPoint(doneBlock);
        b.CreateStore(nullPtr, ptrPtr);
        b.CreateStore(b.getInt32(0), lenPtr);
        b.CreateRetVoid();

        RegisterDestructor("string", dtorFn);
    }

llvm::Value* LLVMBackend::ClearStringOwnedBit(llvm::Value* value)
{
        if (value == nullptr) return value;
        auto* strTy = llvm::StructType::getTypeByName(*context, "string");
        if (strTy == nullptr || value->getType() != strTy) return value;
        auto* len    = builder->CreateExtractValue(value, { 1 }, "borrow.len");
        auto* masked = builder->CreateAnd(len, builder->getInt32(0x7FFFFFFF), "borrow.len.noown");
        return builder->CreateInsertValue(value, masked, { 1 }, "borrow.str");
    }

llvm::Value* LLVMBackend::ClearStructOwnedBits(llvm::Value* value, const std::string& typeName)
{
        if (value == nullptr || typeName.empty()) return value;
        auto dsIt = dataStructures.find(typeName);
        if (dsIt == dataStructures.end()) return value;
        auto* structTy = dsIt->second.StructType;
        if (structTy == nullptr || value->getType() != structTy) return value;

        for (unsigned i = 0; i < dsIt->second.StructFields.size(); ++i)
        {
            const auto& f = dsIt->second.StructFields[i];
            const unsigned element = CxxFieldElementIndex(dsIt->second, i);
            if (element == std::numeric_limits<unsigned>::max()) continue;
            if (f.Pointer || f.ElemPointer || f.IsArrayView || f.IsSimd || f.IsBitfield || f.IsPadding)
                continue;
            if (f.ConstArraySize > 0)
            {
                // Owning fixed-array value field: clear the owned bit on every element so an
                // escaped shallow borrow does not free buffers the container still owns. Spill to
                // memory and walk (a pointer walk handles multi-dimensional + large N; ExtractValue
                // would need constant per-dimension indices and could not loop).
                if (f.TypeName != "string" && !IsOwningValueType(f.TypeName))
                    continue;
                llvm::Type* fieldTy = structTy->getElementType(element);
                llvm::Type* elemTy = nullptr;
                uint64_t n = PeelFixedArrayType(fieldTy, elemTy);
                auto* slot = AllocaAtEntry(fieldTy, nullptr, "fbarr.slot");
                builder->CreateStore(builder->CreateExtractValue(value, { element }, "fbarr.fld"), slot);
                EmitFixedArrayElementWalk(*builder, slot, elemTy, n, [&](llvm::Value* elemPtr) {
                    if (f.TypeName == "string")
                    {
                        auto* strTy  = llvm::StructType::getTypeByName(*context, "string");
                        auto* lenPtr = builder->CreateStructGEP(strTy, elemPtr, 1, "fbarr.lenp");
                        auto* len    = builder->CreateLoad(builder->getInt32Ty(), lenPtr, "fbarr.len");
                        auto* masked = builder->CreateAnd(len, builder->getInt32(0x7FFFFFFF), "fbarr.noown");
                        builder->CreateStore(masked, lenPtr);
                    }
                    else
                    {
                        auto* sub = builder->CreateLoad(elemTy, elemPtr, "fbarr.sub");
                        builder->CreateStore(ClearStructOwnedBits(sub, f.TypeName), elemPtr);
                    }
                });
                auto* reloaded = builder->CreateLoad(fieldTy, slot, "fbarr.reload");
                value = builder->CreateInsertValue(value, reloaded, { element }, "fbarr.set");
                continue;
            }
            if (f.TypeName == "string")
            {
                auto* len    = builder->CreateExtractValue(value, { element, 1u }, "fborrow.len");
                auto* masked = builder->CreateAnd(len, builder->getInt32(0x7FFFFFFF), "fborrow.noown");
                value = builder->CreateInsertValue(value, masked, { element, 1u }, "fborrow.str");
            }
            else if (IsOwningValueType(f.TypeName))
            {
                auto* sub = builder->CreateExtractValue(value, { element }, "fborrow.sub");
                sub = ClearStructOwnedBits(sub, f.TypeName);
                value = builder->CreateInsertValue(value, sub, { element }, "fborrow.subset");
            }
        }
        return value;
    }

uint64_t LLVMBackend::PeelFixedArrayType(llvm::Type* ty, llvm::Type*& elemTy)
{
        auto* arrTy = llvm::dyn_cast_or_null<llvm::ArrayType>(ty);
        if (arrTy == nullptr) return 0;
        uint64_t n = 1;
        while (arrTy != nullptr)
        {
            n *= arrTy->getNumElements();
            elemTy = arrTy->getElementType();
            arrTy = llvm::dyn_cast<llvm::ArrayType>(elemTy);
        }
        return n;
    }

void LLVMBackend::EmitFixedArrayElementWalk(llvm::IRBuilder<>& b, llvm::Value* base, llvm::Type* elemTy,
                                   uint64_t n, const std::function<void(llvm::Value*)>& emitElem)
{
        EmitFixedArrayElementWalk(b, base, elemTy, n,
            [&](llvm::Value* elemPtr, llvm::Value*) { emitElem(elemPtr); });
    }

void LLVMBackend::EmitFixedArrayElementWalk(llvm::IRBuilder<>& b, llvm::Value* base, llvm::Type* elemTy,
                                   uint64_t n,
                                   const std::function<void(llvm::Value*, llvm::Value*)>& emitElem,
                                   uint64_t unrollLimit)
{
        if (base == nullptr || elemTy == nullptr || n == 0) return;

        if (n <= unrollLimit)
        {
            for (uint64_t i = 0; i < n; i++)
            {
                llvm::Value* index = b.getInt64(i);
                emitElem(b.CreateInBoundsGEP(elemTy, base, { index }, "arrelem"), index);
            }
            return;
        }

        auto* fn = b.GetInsertBlock()->getParent();
        auto* preBB  = b.GetInsertBlock();
        auto* loopBB = llvm::BasicBlock::Create(*context, "arrwalk.loop", fn);
        auto* doneBB = llvm::BasicBlock::Create(*context, "arrwalk.done", fn);
        b.CreateBr(loopBB);

        b.SetInsertPoint(loopBB);
        auto* idx = b.CreatePHI(b.getInt64Ty(), 2, "arrwalk.i");
        idx->addIncoming(b.getInt64(0), preBB);
        emitElem(b.CreateInBoundsGEP(elemTy, base, { idx }, "arrelem"), idx);
        auto* next = b.CreateAdd(idx, b.getInt64(1), "arrwalk.next");
        idx->addIncoming(next, b.GetInsertBlock());
        b.CreateCondBr(b.CreateICmpULT(next, b.getInt64(n)), loopBB, doneBB);
        b.SetInsertPoint(doneBB);
    }

void LLVMBackend::EmitFixedArrayElementWalkReverse(llvm::IRBuilder<>& b, llvm::Value* base,
                                          llvm::Type* elemTy, uint64_t n,
                                          const std::function<void(llvm::Value*)>& emitElem)
{
        if (base == nullptr || elemTy == nullptr || n == 0) return;

        if (n <= kMaxUnrolledArrayElements)
        {
            for (uint64_t i = n; i > 0; i--)
                emitElem(b.CreateInBoundsGEP(elemTy, base, { b.getInt64(i - 1) }, "arrelem"));
            return;
        }

        auto* fn = b.GetInsertBlock()->getParent();
        auto* preBB  = b.GetInsertBlock();
        auto* loopBB = llvm::BasicBlock::Create(*context, "arrwalkr.loop", fn);
        auto* doneBB = llvm::BasicBlock::Create(*context, "arrwalkr.done", fn);
        b.CreateBr(loopBB);

        b.SetInsertPoint(loopBB);
        auto* idx = b.CreatePHI(b.getInt64Ty(), 2, "arrwalkr.i");
        idx->addIncoming(b.getInt64(n - 1), preBB);
        emitElem(b.CreateInBoundsGEP(elemTy, base, { idx }, "arrelem"));
        auto* isFirst = b.CreateICmpEQ(idx, b.getInt64(0), "arrwalkr.first");
        auto* prev = b.CreateSub(idx, b.getInt64(1), "arrwalkr.prev");
        idx->addIncoming(prev, b.GetInsertBlock());
        b.CreateCondBr(isFirst, doneBB, loopBB);
        b.SetInsertPoint(doneBB);
    }

void LLVMBackend::EmitFullDestructorOverStorage(llvm::IRBuilder<>& b, llvm::Value* storage,
                                       llvm::Type* storageTy, llvm::Function* dtor,
                                       const std::string& typeName, bool reverse)
{
        if (storage == nullptr || dtor == nullptr) return;
        auto callDtor = [&](llvm::Value* p) { b.CreateCall(dtor->getFunctionType(), dtor, { p }); };
        llvm::Type* elemTy = nullptr;
        uint64_t n = PeelFixedArrayType(storageTy, elemTy);
        if (n == 0)
            callDtor(storage);
        else if (reverse || HasCxxClassMember(typeName))
            EmitFixedArrayElementWalkReverse(b, storage, elemTy, n, callDtor);
        else
            EmitFixedArrayElementWalk(b, storage, elemTy, n, callDtor);
    }

std::vector<LLVMBackend::FullDestructorMember> LLVMBackend::CollectFullDestructorMembers(
    const std::string& typeName)
{
        std::vector<FullDestructorMember> work;
        auto dsIt = dataStructures.find(typeName);
        if (dsIt == dataStructures.end() || dsIt->second.IsUnion) return work;
        // A reference survives a rehash of dataStructures; the iterator does not.
        const auto& structFields = dsIt->second.StructFields;

        for (unsigned i = 0; i < structFields.size(); ++i)
        {
            const auto& f = structFields[i];
            if (f.IsAlias) continue;
            if (f.IsUnique
                && f.Pointer && !f.ElemPointer && !f.IsArrayView && !f.IsSimd
                && !f.IsBitfield && !f.IsPadding && f.ConstArraySize == 0)
            {
                work.push_back({ i, GetFullDestructorForDelete(f.TypeName), true,
                                 f.TypeName, f.AllocAlignValue });
                continue;
            }
            if (f.IsUnique
                && f.IsFatInterfaceValue()
                && !f.ElemPointer && !f.IsSimd && !f.IsBitfield && !f.IsPadding
                && f.ConstArraySize == 0)
            {
                work.push_back({ i, nullptr, false, f.TypeName, 0, false, true, true });
                continue;
            }
            if (f.IsUnique
                && f.ConstArraySize > 0
                && !f.ElemPointer && !f.IsArrayView && !f.IsSimd && !f.IsBitfield && !f.IsPadding
                && f.Rare.get().ConstInnerDimensions.empty()
                && (f.Pointer || f.IsFatInterfaceValue()))
            {
                work.push_back({ i, nullptr, false, f.TypeName, f.AllocAlignValue, true,
                                 f.IsFatInterfaceValue() });
                continue;
            }
            if (f.Pointer || f.ElemPointer || f.IsArrayView || f.IsSimd || f.IsBitfield || f.IsPadding)
                continue;
            if (f.ConstArraySize > 0)
            {
                if (llvm::Function* elemDtor = GetOrCreateFullDestructor(f.TypeName))
                    work.push_back({ i, elemDtor, false, f.TypeName, 0 });
                continue;
            }
            if (llvm::Function* childDtor = GetOrCreateFullDestructor(f.TypeName))
                work.push_back({ i, childDtor, false, f.TypeName, 0 });
        }
        return work;
    }

bool LLVMBackend::HasCxxClassMember(const std::string& typeName) const
{
        std::unordered_set<std::string> seen;
        std::function<bool(const std::string&)> contains = [&](const std::string& name) {
            if (IsCxxRecord(name)) return true;
            if (!seen.insert(name).second) return false;
            auto it = dataStructures.find(name);
            if (it == dataStructures.end()) return false;
            for (const auto& field : it->second.StructFields)
            {
                if (field.IsAlias || field.Pointer || field.ElemPointer || field.IsArrayView
                    || field.IsSimd || field.IsBitfield || field.IsPadding) continue;
                if (contains(field.TypeName)) return true;
            }
            return false;
        };
        return contains(typeName);
    }

void LLVMBackend::EmitUniqueFieldDelete(llvm::IRBuilder<>& b, llvm::Value* fieldPtr,
                               llvm::Function* pointeeDtor,
                               llvm::Value* replacement)
{
        auto* ptrTy = llvm::PointerType::get(*context, 0);
        auto* ptrVal = b.CreateLoad(ptrTy, fieldPtr, "uq.ptr");
        auto* skip = b.CreateICmpEQ(ptrVal, llvm::ConstantPointerNull::get(ptrTy), "uq.isnull");
        if (replacement != nullptr && replacement->getType() == ptrTy)
            skip = b.CreateOr(skip, b.CreateICmpEQ(ptrVal, replacement, "uq.same"), "uq.skip");
        auto* fn = b.GetInsertBlock()->getParent();
        auto* deleteBB = llvm::BasicBlock::Create(*context, "uq.delete", fn);
        auto* afterBB  = llvm::BasicBlock::Create(*context, "uq.after", fn);
        b.CreateCondBr(skip, afterBB, deleteBB);

        b.SetInsertPoint(deleteBB);
        if (pointeeDtor != nullptr)
            b.CreateCall(pointeeDtor->getFunctionType(), pointeeDtor, { ptrVal });

        llvm::Function* del = GetFunction("operator delete");
        if (del != nullptr)
            b.CreateCall(del->getFunctionType(), del, { ptrVal });

        b.CreateBr(afterBB);
        b.SetInsertPoint(afterBB);
    }

void LLVMBackend::EmitUniqueArrayFieldRelease(llvm::IRBuilder<>& b, llvm::Value* fieldPtr,
                                     llvm::Type* fieldTy, const std::string& typeName,
                                     bool isIface, uint64_t allocAlign)
{
        if (fieldTy == nullptr || !fieldTy->isArrayTy() || b.GetInsertBlock() == nullptr) return;
        NamedVariable nv;
        nv.Storage = fieldPtr;
        nv.BaseType = fieldTy;
        nv.AllocAlignment = allocAlign;
        nv.TypeAndValue.TypeName = typeName;
        nv.TypeAndValue.IsInterface = isIface;

        auto* savedBB = builder->GetInsertBlock();
        auto savedIt = builder->GetInsertPoint();
        auto* savedFn = currentFunction;
        // Same protocol SaveBuilderState uses: the outer function is suspended mid-body while
        // this dtor is emitted, so the escape analysis must not read it as complete.
        if (savedFn != nullptr) suspendedFunctions_.push_back(savedFn);
        currentFunction = b.GetInsertBlock()->getParent();
        builder->SetInsertPoint(b.GetInsertBlock());
        EmitOwningUniqueArrayCleanup(nv);
        b.SetInsertPoint(builder->GetInsertBlock());
        currentFunction = savedFn;
        if (savedFn != nullptr && !suspendedFunctions_.empty()
            && suspendedFunctions_.back() == savedFn) suspendedFunctions_.pop_back();
        if (savedBB != nullptr) builder->SetInsertPoint(savedBB, savedIt);
    }

void LLVMBackend::EmitUniqueInterfaceFieldRelease(llvm::IRBuilder<>& b, llvm::Value* fieldPtr,
                                         const std::string& ifaceName)
{
        if (fieldPtr == nullptr || b.GetInsertBlock() == nullptr) return;
        NamedVariable nv;
        nv.Storage = fieldPtr;
        nv.BaseType = GetFatPtrType();
        nv.TypeAndValue.TypeName = ifaceName;
        nv.TypeAndValue.IsInterface = true;

        auto* savedBB = builder->GetInsertBlock();
        auto savedIt = builder->GetInsertPoint();
        auto* savedFn = currentFunction;
        // Suspend the outer function for the duration - see EmitUniqueArrayFieldRelease.
        if (savedFn != nullptr) suspendedFunctions_.push_back(savedFn);
        currentFunction = b.GetInsertBlock()->getParent();
        builder->SetInsertPoint(b.GetInsertBlock());
        EmitOwningInterfaceCleanup(nv);
        b.SetInsertPoint(builder->GetInsertBlock());
        currentFunction = savedFn;
        if (savedFn != nullptr && !suspendedFunctions_.empty()
            && suspendedFunctions_.back() == savedFn) suspendedFunctions_.pop_back();
        if (savedBB != nullptr) builder->SetInsertPoint(savedBB, savedIt);
    }

llvm::Function* LLVMBackend::GetOrCreateFullDestructor(const std::string& typeName, bool membersOnly)
{
        // membersOnly: the fields' destruction without the user ~T - what a constructor whose
        // body unwinds owes (the object never finished construction).
        if (membersOnly)
        {
            auto dsIt = dataStructures.find(typeName);
            if (typeName == "string" || typeName == "__closure_fat_ptr" || dsIt == dataStructures.end()
                || IsCxxRecord(typeName) || dsIt->second.IsUnion)
                return nullptr;
            if (dsIt->second.Destructor == nullptr) return GetOrCreateFullDestructor(typeName);
        }
        // `string` full dtor is the lazily registered string dtor. Resolve live (never cache)
        // so a call before lazy registration doesn't poison the cache with null.
        if (typeName == "string")
        {
            EnsureStringDtorRegistered();
            auto it = dataStructures.find("string");
            return it != dataStructures.end() ? it->second.Destructor : nullptr;
        }

        // The closure fat type's full dtor is the lazily-registered env-freeing dtor (lambda
        // Option A). Resolve live (never cache a pre-registration null), like `string`.
        if (typeName == "__closure_fat_ptr")
        {
            EnsureClosureLifetimeRegistered();
            auto it = dataStructures.find("__closure_fat_ptr");
            return it != dataStructures.end() ? it->second.Destructor : nullptr;
        }

        // Only synthesized wrappers are cached - they are stable once built. Direct lookups
        // are resolved live so forward-declared types (e.g. generic ~list) aren't frozen as null.
        // The full-destructor key is the name itself: the members-only key is built only for it.
        if (auto it = fullDestructorCache_.find(membersOnly ? typeName + "#members" : typeName);
            it != fullDestructorCache_.end())
            return it->second;

        auto dsIt = dataStructures.find(typeName);
        if (dsIt == dataStructures.end())
            return nullptr;

        /*
         * An IMPORTED C++ class destroys its own subobjects: `~OutputArchive` releases the
         * shared_ptr and the jit::Module member itself. Walking its fields here and destroying
         * them a second time is a double release - the heap corruption only surfaces at some
         * later allocation. So full destruction of a C++ record IS its bound destructor, nothing
         * more. A C++ class with no bound destructor is trivially destructible (a class with a
         * nontrivial member has a nontrivial destructor), so a null answer is correct too.
         */
        if (IsCxxRecord(typeName))
        {
            // A lazily imported record binds its destructor when its layout is projected, as
            // the eager import did; the projection may grow dataStructures, so look it up again.
            const std::string cxxTypeName = typeName;
            EnsureCxxRecordProjected(cxxTypeName, false);
            auto cxxIt = dataStructures.find(cxxTypeName);
            llvm::Function* cxxDtor = cxxIt == dataStructures.end() ? nullptr : cxxIt->second.Destructor;
            if (generatedCxxRecords_.contains(cxxTypeName) && cxxDtor == nullptr)
                LogErrorMessage("generated C++ struct '{}' has no bound destructor",
                                { DisplayCxxClassName(cxxTypeName) });
            return cxxDtor;
        }

        // C++-style raw union semantics: the union has no hidden active-member tag, so the
        // compiler cannot safely synthesize member destruction. Only an explicitly written
        // union destructor runs; users that need managed alternatives must keep the tag and
        // lifetime policy in an enclosing wrapper.
        if (dsIt->second.IsUnion)
            return dsIt->second.Destructor;

        // Value-type member cycles are impossible (infinite size), but guard defensively
        // so a malformed registry cannot recurse forever - fall back to the user dtor.
        if (!fullDestructorInProgress_.insert(typeName).second)
            return membersOnly ? nullptr : dsIt->second.Destructor;

        llvm::Function* userDtor = membersOnly ? nullptr : dsIt->second.Destructor;

        auto work = CollectFullDestructorMembers(typeName);

        dsIt = dataStructures.find(typeName);
        if (dsIt == dataStructures.end())
        {
            fullDestructorInProgress_.erase(typeName);
            return userDtor;
        }
        const auto& structData = dsIt->second;

        fullDestructorInProgress_.erase(typeName);

        if (work.empty())
        {
            // No member work: full destruction is exactly the user dtor (possibly null).
            // Resolved live (not cached) so a later-registered dtor is picked up.
            return userDtor;
        }
        // C++ destroys every member in reverse declaration order, including native CFlat fields.
        ReverseMemberDestructionOrder(work);

        // Synthesize a wrapper: user dtor first (so hand-written free-and-null logic runs
        // before member teardown), then each member's full destructor.
        auto* structTy = structData.StructType;
        auto* voidTy   = llvm::Type::getVoidTy(*context);
        auto* selfPtrTy = cflat_llvm::PointerTo(structTy);
        auto* fnTy = llvm::FunctionType::get(voidTy, { selfPtrTy }, false);
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage,
                                          typeName + (membersOnly ? ".dtormembers" : ".dtorfull"),
                                          *module);
        fn->arg_begin()->setName("self");
        fullDestructorCache_[membersOnly ? typeName + "#members" : typeName] = fn;   // memoize before body

        auto* entry = llvm::BasicBlock::Create(*context, "entry", fn);
        llvm::IRBuilder<> b(entry);
        auto* self = &*fn->arg_begin();

        if (userDtor)
            b.CreateCall(userDtor->getFunctionType(), userDtor, { self });

        for (const auto& w : work)
        {
            const unsigned element = CxxFieldElementIndex(structData, w.Index);
            auto* fieldPtr = CreateCxxFieldGEP(b, structData, self, w.Index, "fld");
            auto* fieldTy = element == std::numeric_limits<unsigned>::max()
                ? GetType(structData.StructFields[w.Index])
                : structTy->getElementType(element);
            if (w.IsUniqueIface)
                EmitUniqueInterfaceFieldRelease(b, fieldPtr, w.TypeName);
            else if (w.IsUniqueArray)
                EmitUniqueArrayFieldRelease(b, fieldPtr, fieldTy,
                                            w.TypeName, w.IsIface, w.AllocAlign);
            else if (w.IsUniquePtr)
                EmitUniqueFieldDelete(b, fieldPtr, w.Dtor);
            else
                // Scalar field: one call; owning fixed-array field: one call per element.
                // Members and their array elements both follow reverse declaration order.
                EmitFullDestructorOverStorage(b, fieldPtr, fieldTy, w.Dtor, w.TypeName, true);
        }
        b.CreateRetVoid();
        return fn;
    }

/*
 * Destruction of a lowered struct after EmitLoweredMemberwiseMove moved it out: its CFlat leaves
 * were nulled, so only the moved-from C++ objects remain to destroy. The user ~T is NOT run - the
 * value's ownership went with the move, as a plain CFlat struct moved out of a return or a
 * temporary never runs its destructor on the husk. Null when nothing needs destroying.
 */
llvm::Function* LLVMBackend::GetOrCreateMovedFromShellDestructor(const std::string& typeName)
{
        if (!IsLoweredCFlatOnlyStruct(typeName)) return GetOrCreateFullDestructor(typeName);
        const std::string cacheKey = typeName + "#shell";
        if (auto it = fullDestructorCache_.find(cacheKey); it != fullDestructorCache_.end())
            return it->second;
        auto dsIt = dataStructures.find(typeName);
        if (dsIt == dataStructures.end() || dsIt->second.StructType == nullptr) return nullptr;
        if (!fullDestructorInProgress_.insert(cacheKey).second) return nullptr;
        const auto& structData = dsIt->second;
        const auto& structFields = structData.StructFields;
        std::vector<std::pair<unsigned, llvm::Function*>> work;
        for (unsigned i = 0; i < structFields.size(); ++i)
        {
            const auto& f = structFields[i];
            if (f.IsAlias || f.Pointer || f.ElemPointer || f.IsArrayView || f.IsSimd
                || f.IsBitfield || f.IsPadding)
                continue;
            llvm::Function* dtor = nullptr;
            if (IsCxxRecord(f.TypeName))
                dtor = GetOrCreateFullDestructor(f.TypeName);
            else if (IsLoweredCFlatOnlyStruct(f.TypeName))
                dtor = GetOrCreateMovedFromShellDestructor(f.TypeName);
            if (dtor != nullptr) work.push_back({ i, dtor });
        }
        fullDestructorInProgress_.erase(cacheKey);
        dsIt = dataStructures.find(typeName);
        if (work.empty() || dsIt == dataStructures.end()) return nullptr;
        const auto& shellData = dsIt->second;
        // Destroy the remaining C++ subobjects in reverse declaration order.
        ReverseMemberDestructionOrder(work);

        auto* structTy = shellData.StructType;
        auto* fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(*context),
                                             { cflat_llvm::PointerTo(structTy) }, false);
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage,
                                          typeName + ".dtorshell", *module);
        fn->arg_begin()->setName("self");
        fullDestructorCache_[cacheKey] = fn;
        auto* entry = llvm::BasicBlock::Create(*context, "entry", fn);
        llvm::IRBuilder<> b(entry);
        auto* self = &*fn->arg_begin();
        for (const auto& [index, dtor] : work)
        {
            const unsigned element = CxxFieldElementIndex(shellData, index);
            auto* fieldPtr = CreateCxxFieldGEP(b, shellData, self, index, "fld");
            auto* fieldTy = element == std::numeric_limits<unsigned>::max()
                ? GetType(shellData.StructFields[index])
                : structTy->getElementType(element);
            EmitFullDestructorOverStorage(b, fieldPtr, fieldTy, dtor,
                                          shellData.StructFields[index].TypeName, true);
        }
        b.CreateRetVoid();
        return fn;
}

void LLVMBackend::EmitCflatOwnedFieldsDestruction(llvm::IRBuilder<>& b,
                                                   const std::string& typeName,
                                                   llvm::Value* self)
{
        auto dsIt = dataStructures.find(typeName);
        if (dsIt == dataStructures.end() || dsIt->second.StructType == nullptr || self == nullptr)
            return;
        const auto& structData = dsIt->second;
        llvm::StructType* structTy = structData.StructType;
        const auto& structFields = structData.StructFields;
        std::vector<unsigned> work;
        for (unsigned i = 0; i < structFields.size(); ++i)
        {
            const auto& f = structFields[i];
            if (!f.IsCflatOwned || f.IsAlias || f.IsPadding || f.IsBitfield) continue;
            const unsigned element = CxxFieldElementIndex(structData, i);
            if (element == std::numeric_limits<unsigned>::max()) continue;
            work.push_back(i);
        }
        ReverseMemberDestructionOrder(work);
        for (unsigned i : work)
        {
            const auto& f = structFields[i];
            const unsigned element = CxxFieldElementIndex(structData, i);
            auto* fieldPtr = CreateCxxFieldGEP(b, structData, self, i, "cflat_field");
            auto* fieldTy = structTy->getElementType(element);
            if (f.IsUnique && f.Pointer && !f.ElemPointer && !f.IsArrayView
                && f.ConstArraySize == 0)
            {
                EmitUniqueFieldDelete(b, fieldPtr, GetFullDestructorForDelete(f.TypeName));
                continue;
            }
            if (f.IsUnique && f.IsFatInterfaceValue() && f.ConstArraySize == 0)
            {
                EmitUniqueInterfaceFieldRelease(b, fieldPtr, f.TypeName);
                continue;
            }
            if (f.IsUnique && f.ConstArraySize > 0 && !f.ElemPointer
                && !f.IsArrayView && f.Rare.get().ConstInnerDimensions.empty())
            {
                EmitUniqueArrayFieldRelease(b, fieldPtr, fieldTy, f.TypeName,
                                            f.IsFatInterfaceValue(), f.AllocAlignValue);
                continue;
            }
            if (f.Pointer || f.ElemPointer || f.IsArrayView || f.IsSimd) continue;
            if (f.ConstArraySize > 0)
            {
                if (auto* dtor = GetOrCreateFullDestructor(f.TypeName))
                    EmitFullDestructorOverStorage(b, fieldPtr, fieldTy, dtor, f.TypeName, true);
                continue;
            }
            if (auto* dtor = GetOrCreateFullDestructor(f.TypeName))
                EmitFullDestructorOverStorage(b, fieldPtr, fieldTy, dtor, f.TypeName, true);
        }
}

llvm::Function* LLVMBackend::GetFullDestructorForDelete(const std::string& typeName)
{
        if (llvm::Function* eager = GetOrCreateFullDestructor(typeName))
            return eager;
        // Eager resolve failed: trivially-destructible OR not-yet-complete. Only data
        // structures can need a (possibly recursive) destructor; anything else is null.
        if (dataStructures.find(typeName) == dataStructures.end())
            return nullptr;
        if (auto it = deferredFullDtor_.find(typeName); it != deferredFullDtor_.end())
            return it->second;
        auto* voidTy   = llvm::Type::getVoidTy(*context);
        auto* selfPtrTy = llvm::PointerType::get(*context, 0);
        auto* fnTy = llvm::FunctionType::get(voidTy, { selfPtrTy }, false);
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage,
                                          typeName + ".dtordeferred", *module);
        fn->arg_begin()->setName("self");
        deferredFullDtor_[typeName] = fn;
        deferredFullDtorOrder_.push_back(typeName);
        return fn;
    }

void LLVMBackend::EmitDeferredFullDestructorBodies()
{
        for (const std::string& typeName : deferredFullDtorOrder_)
        {
            llvm::Function* fn = deferredFullDtor_[typeName];
            if (!fn->empty())
                continue;
            auto* entry = llvm::BasicBlock::Create(*context, "entry", fn);
            llvm::IRBuilder<> b(entry);
            auto* self = &*fn->arg_begin();
            if (llvm::Function* real = GetOrCreateFullDestructor(typeName))
                b.CreateCall(real->getFunctionType(), real, { self });
            b.CreateRetVoid();
        }
    }

bool LLVMBackend::HasUserCopyMethod(const std::string& typeName) const
{
        auto it = functionTable.find("copy");
        if (it == functionTable.end())
            return false;
        for (const auto& sym : it->second)
            if (sym.IsMethod && sym.Parameters.size() == 1
                && sym.Parameters[0].TypeName == typeName)
                return true;
        return false;
    }

bool LLVMBackend::TypeNeedsManagedCopy(const std::string& typeName)
{
        if (typeName.empty() || typeName == "string")
            return false;
        if (dataStructures.find(typeName) == dataStructures.end())
            return false;
        if (!HasUserCopyMethod(typeName))
            return false;
        return GetOrCreateFullDestructor(typeName) != nullptr;
    }

void LLVMBackend::QueueAliasReturnInference(const std::string& functionName, const std::string& returnTypeName,
                                   const std::vector<TypeAndValue>& params)
{
        PendingAliasReturn pending;
        pending.FunctionName = functionName;
        pending.ReturnTypeName = returnTypeName;
        for (const auto& p : params)
            pending.ParamTypeNames.push_back(p.TypeName + (p.Pointer ? "*" : ""));
        pendingAliasReturnInference.push_back(std::move(pending));
    }

void LLVMBackend::ResolvePendingAliasReturnInference()
{
        if (pendingAliasReturnInference.empty()) return;
        auto pending = std::move(pendingAliasReturnInference);
        pendingAliasReturnInference.clear();
        for (const auto& p : pending)
        {
            // The forward-ref scan registers an EMPTY struct shell; fields arrive during the
            // codegen walk. Until then the ownership gate cannot be evaluated - stay queued.
            auto structIt = dataStructures.find(p.ReturnTypeName);
            if (structIt == dataStructures.end() || structIt->second.StructFields.empty())
            {
                pendingAliasReturnInference.push_back(p);
                continue;
            }
            if (!TypeOwnsUniquePointer(p.ReturnTypeName)) continue;
            auto it = functionTable.find(p.FunctionName);
            if (it == functionTable.end()) continue;
            for (auto& sym : it->second)
            {
                if (sym.ReturnType.TypeName != p.ReturnTypeName) continue;
                if (sym.ReturnType.Pointer || sym.ReturnType.IsMove) continue;
                if (sym.Parameters.size() != p.ParamTypeNames.size()) continue;
                bool same = true;
                for (size_t i = 0; i < sym.Parameters.size(); ++i)
                    if (sym.Parameters[i].TypeName + (sym.Parameters[i].Pointer ? "*" : "") != p.ParamTypeNames[i])
                    { same = false; break; }
                if (!same) continue;
                sym.ReturnsAlias = true;
                sym.ReturnsAliasOfByValueParam = true;
                sym.ReturnType.IsAlias = true;
                // The forward-ref pass may have emitted this declaration before the
                // struct fields were known well enough to infer the borrow return. Keep
                // its LLVM ABI in sync before the main pass attaches the body.
                if (sym.Function != nullptr && !FunctionHasDefinition(sym.Function) && sym.Function->materialized_use_empty())
                {
                    // A C++-holder return planned as sret before the inference is an alias now: the
                    // recipe is rebuilt the way CreateFunctionDefinition derives it for the body.
                    AbiRecipe inferredRecipe;
                    if (!sym.External)
                    {
                        inferredRecipe = ComputeCxxReturnAbiRecipe(sym.ReturnType, sym.Parameters);
                        if (IsNativeValueConstructor(p.FunctionName, sym.ReturnType, sym.Parameters))
                            inferredRecipe = NativeValueConstructorRecipe(sym.ReturnType, sym.Parameters);
                    }
                    const bool staleRecipe = !sym.External
                        && (sym.Recipe.hasLowering || inferredRecipe.hasLowering);
                    auto* inferredType = inferredRecipe.hasLowering
                        ? BuildCFlatSRetFunctionType(ExternAbiReturnShape(sym.ReturnType, false),
                                                     sym.Parameters, sym.Variadic, inferredRecipe)
                        : GetFunctionType(sym.ReturnType, sym.Parameters, sym.Variadic, sym.External);
                    if (inferredType != sym.Function->getFunctionType())
                    {
                        auto* oldFunction = sym.Function;
                        std::string oldName = oldFunction->getName().str();
                        oldFunction->setName(oldName + ".alias_old");
                        std::string inferredName = ComputeMangledName(
                            p.FunctionName, sym.ReturnType, sym.Parameters, sym.Variadic);
                        auto* newFunction = llvm::Function::Create(
                            inferredType, oldFunction->getLinkage(), inferredName, *module);
                        newFunction->setCallingConv(oldFunction->getCallingConv());
                        if (staleRecipe)
                        {
                            // The old sret / by-value param attributes belong to the stale recipe.
                            newFunction->setAttributes(llvm::AttributeList::get(*context,
                                llvm::AttributeList::FunctionIndex, llvm::AttrBuilder(*context,
                                    oldFunction->getAttributes().getFnAttrs())));
                            if (inferredRecipe.hasLowering) ApplyAbiAttributes(newFunction, inferredRecipe);
                            sym.Recipe = inferredRecipe;
                        }
                        else
                            newFunction->setAttributes(oldFunction->getAttributes());
                        newFunction->addFnAttr(llvm::Attribute::NullPointerIsValid);
                        oldFunction->eraseFromParent();
                        sym.Function = newFunction;
                        RecordFunctionSymbols(p.FunctionName);
                        sym.UniqueName = inferredName;
                    }
                }
            }
        }
    }

bool LLVMBackend::IsOwningValueOrClosureType(const std::string& typeName)
{
        return typeName == "string" || IsOwningValueType(typeName)
            || typeName == "__closure_fat_ptr" || IsEncodedClosureType(typeName);
    }

int LLVMBackend::JoinArmStringLiteralKind(const llvm::Value* value, int depth) const
{
    if (value == nullptr) return -1;
    if (auto* c = llvm::dyn_cast<llvm::Constant>(value))
    {
        // A null arm carries no data, so it neither proves nor blocks - the same neutral
        // reading JoinArmDataKind gives it. `default` on a pointer lowers to this null.
        if (c->isNullValue()) return 0;
        if (IsStringLiteralConstant(const_cast<llvm::Constant*>(c))) return 1;
    }
    return JoinIsAllStringLiterals(value, depth) ? 1 : -1;
}

bool LLVMBackend::JoinIsAllStringLiterals(const llvm::Value* value, int depth) const
{
    if (value == nullptr || depth > kMaxJoinArmDepth) return false;
    // A '?:' joins through a PHI whose incoming values ARE the arms; a '??' joins through a
    // slot, so its arms survive only in the nullCoalesceJoins_ ledger.
    if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
    {
        if (phi->getNumIncomingValues() == 0) return false;
        for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
        {
            const int kind = JoinArmStringLiteralKind(phi->getIncomingValue(i), depth + 1);
            if (kind > 0) return true;
        }
        return false;
    }
    if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
    {
        if (join->Arms.empty()) return false;
        for (const auto& arm : join->Arms)
        {
            const int kind = JoinArmStringLiteralKind(arm.Value, depth + 1);
            if (kind > 0) return true;
        }
        return false;
    }
    return false;
}

bool LLVMBackend::JoinIsCharPointer(const llvm::Value* value, bool includeNullCoalesce) const
{
        if (value == nullptr || (!llvm::isa<llvm::SelectInst>(value)
            && !llvm::isa<llvm::PHINode>(value)
            && !(includeNullCoalesce && FindNullCoalesceJoin(value) != nullptr)))
            return false;
        const auto arms = JoinArmValues(value);
        if (arms.empty()) return false;
        const std::string joinedElementType = ResolvePointerElementTypeName(
            const_cast<llvm::Value*>(value));
        auto armElementTypeName = [&](llvm::Value* arm) {
            std::string name = ResolvePointerElementTypeName(arm);
            if (!name.empty()) return name;
            const llvm::Value* storage = arm;
            if (const auto* gep = llvm::dyn_cast_or_null<llvm::GEPOperator>(storage))
                storage = gep->getPointerOperand();
            const TypeAndValue* declared = FindDeclaredTypeAndValueForStorage(storage);
            return declared != nullptr && declared->ConstArraySize != 0
                ? declared->TypeName : std::string();
        };
        bool sawCharacterValue = false;
        for (const llvm::Value* arm : arms)
        {
            const auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arm);
            if (constant != nullptr && constant->isNullValue()) continue;
            if (constant != nullptr
                && IsStringLiteralConstant(const_cast<llvm::Constant*>(constant)))
            {
                sawCharacterValue = true;
                continue;
            }
            const std::string armElementType = arm == nullptr || !arm->getType()->isPointerTy()
                ? std::string() : armElementTypeName(const_cast<llvm::Value*>(arm));
            const std::string& knownElementType = armElementType.empty()
                ? joinedElementType : armElementType;
            if (arm != nullptr && arm->getType()->isPointerTy()
                && knownElementType == "char")
            {
                sawCharacterValue = true;
                continue;
            }
            if (arm == nullptr || !arm->getType()->isPointerTy()
                || knownElementType != "char")
                return false;
            sawCharacterValue = true;
        }
        return sawCharacterValue;
}

bool LLVMBackend::IsStringLiteralIntoStructPointer(const TypeAndValue& destTV, llvm::Value* right)
{
    if (right == nullptr || !destTV.Pointer) return false;
    // Only a SINGLE star over a plain struct slot is provably wrong: a 'char**' element, a
    // function pointer, an interface fat slot and an array view all read the value differently.
    if (destTV.IsFunctionPointer || destTV.IsInterface || destTV.IsArrayView) return false;
    if (destTV.PointerDepth > 1 || destTV.ElemPointer || destTV.ConstArraySize > 0) return false;
    auto* c = llvm::dyn_cast<llvm::Constant>(right);
    const bool literal = (c != nullptr && IsStringLiteralConstant(c))
        || JoinIsAllStringLiterals(right);
    if (!literal) return false;
    return GetDataStructureType(destTV.TypeName) != nullptr;
}

bool LLVMBackend::IsImplicitPrimitiveToPointer(const TypeAndValue& destTV,
                                               const NamedVariable& sourceNV,
                                               llvm::Value* value) const
{
    // A function<> slot is a code pointer: a number or a struct value is no more a function than
    // an integer is an address (T185). Only a function value, nullptr and the zero literal bind.
    // A generic-substituted slot (Box<function<int(int)>>.v) keeps only its encoded name; the
    // registry holds its signature, so it is checked as a plain function slot.
    const TypeAndValue* encodedSlot = destTV.Pointer ? nullptr
        : GetEncodedClosureType(ResolveTypeAlias(destTV.TypeName));
    const bool functionSlot = destTV.IsFunctionPointer || encodedSlot != nullptr;
    if (!destTV.Pointer && !functionSlot)
        return false;
    // A bare 'function' slot takes its signature from the value (T176 inference), and that
    // inference keeps refusing a non-function value with its own text (T182 leg).
    if (destTV.IsFunctionPointer && destTV.Rare.get().FuncPtrReturnTypeName.empty())
        return false;
    if (destTV.IsArrayView || value == nullptr)
        return false;
    const auto& sourceTV = sourceNV.TypeAndValue;
    if (sourceTV.Pointer || sourceTV.IsArrayView || sourceTV.ConstArraySize != 0
        || sourceTV.IsInterface || sourceTV.IsFunctionPointer || sourceTV.IsSimd
        || value->getType()->isPointerTy())
        return false;

    auto* constantInt = llvm::dyn_cast<llvm::ConstantInt>(value);
    // A closure value keeps its encoded fat/thin type name (registered in encodedClosureTypes_) and
    // may carry that signature with IsFunctionPointer still false (the call-argument loop), so the
    // struct test excludes registered closure types by the registry, never by spelling.
    if (functionSlot && !sourceTV.TypeName.empty() && !sourceTV.IsThinFnPtr()
        && sourceTV.TypeName != "__closure_fat_ptr" && sourceTV.Rare.get().FuncPtrReturnTypeName.empty())
    {
        const std::string resolved = ResolveTypeAlias(sourceTV.TypeName);
        auto it = dataStructures.find(resolved);
        if (!IsEncodedClosureType(resolved) && it != dataStructures.end()
            && it->second.StructType != nullptr)
            return true;
    }
    if (sourceTV.TypeName.empty())
    {
        if (!value->getType()->isIntegerTy() && !value->getType()->isFloatingPointTy())
            return false;
        // Preserve the existing CFlat null spelling: only an integer literal zero is exempt.
        return constantInt == nullptr || !constantInt->isZero()
            || value->getType()->isIntegerTy(1);
    }

    const std::string resolved = ResolveTypeAlias(sourceTV.TypeName);
    if (resolved == "void")
        return false;
    const bool isEnum = sourceTV.IsScopedEnum || !ResolveEnumTypeName(resolved).empty()
        || !sourceTV.Rare.get().EnumBacking.empty();
    return isEnum || IsPrimitiveTypeName(resolved);
}

std::string LLVMBackend::DescribeImplicitPrimitiveToPointer(
    const TypeAndValue& destTV, const NamedVariable& sourceNV, llvm::Value* value,
    const std::string& action, const std::string& destination, bool concatOperand,
    bool genericPointee) const
{
    std::string sourceType = SpellType(*this, sourceNV.TypeAndValue);
    // The declared type survives where TypeName is dropped for a primitive; every integer width
    // otherwise prints as 'int' below.
    if (sourceType.empty() && !sourceNV.InferSourceTypeName.empty())
        sourceType = SpellType(*this, TypeAndValue{ .TypeName = sourceNV.InferSourceTypeName });
    if (sourceType.empty())
    {
        auto* sourceLlvmType = value == nullptr ? nullptr : value->getType();
        if (sourceLlvmType != nullptr && sourceLlvmType->isIntegerTy())
            sourceType = sourceLlvmType->isIntegerTy(1) ? "bool" : "int";
        else if (sourceLlvmType != nullptr && sourceLlvmType->isDoubleTy())
            sourceType = "double";
        else if (sourceLlvmType != nullptr && sourceLlvmType->isFloatingPointTy())
            sourceType = "float";
        else
            sourceType = LlvmTypeToTypeName(sourceLlvmType);
    }
    const std::string targetType = SpellType(*this, destTV);
    const TypeAndValue* encodedSlot = destTV.Pointer ? nullptr
        : GetEncodedClosureType(ResolveTypeAlias(destTV.TypeName));
    if (destTV.IsFunctionPointer || encodedSlot != nullptr)
    {
        // A generic-substituted slot spells its signature from the registry entry (T185 r2).
        const TypeAndValue& sig = destTV.IsFunctionPointer ? destTV : *encodedSlot;
        const bool thin = destTV.IsFunctionPointer ? destTV.IsThinFnPtr()
            : IsThinEncodedClosureType(ResolveTypeAlias(destTV.TypeName));
        const char* head = thin ? "function" : "Lambda";
        const std::string slotType = sig.Rare.get().FuncPtrReturnTypeName.empty()
            ? std::format("{}<>", head)
            : std::format("{}<{}>", head, FuncPtrSpellingOf(sig));
        return std::format(
            "cannot {} {} of type '{}' from a value of type '{}' - a number, data pointer or struct is "
            "not a function; bind a named function, a '{}' value, nullptr or a lambda, or assert "
            "a code address with an explicit cast '({})x'",
            action, destination, slotType, sourceType, head, slotType);
    }
    // '&x' is advice only when the source IS the pointee ('int' into 'int*'); 'strlen(k)' with an int
    // gets the cast alone, since '&k' is an 'int*' and would not fit a 'char*' parameter either.
    // A generic callee's T* pointee is fixed by deduction, so '&x' stays the advice there.
    // A 'void*' parameter takes the address of any object, so '&x' is the advice for every source type.
    const bool pointeeMatches = genericPointee || (destTV.Pointer && targetType.size() > 1
        && targetType.back() == '*'
        && (targetType.substr(0, targetType.size() - 1) == sourceType || targetType == "void*"));
    // 'string + 5': the cast would hand the number's bits to strlen-style code; text comes from toString.
    if (concatOperand)
        return std::format(
            "cannot {} {} of type '{}' from a value of type '{}' - a number is not text; "
            "use toString(x) or an interpolated string to build text from it",
            action, destination, targetType, sourceType);
    if (!pointeeMatches)
        return std::format(
            "cannot {} {} of type '{}' from a value of type '{}' - an integer or other primitive "
            "is not an address; an explicit cast '({})x' asserts this conversion",
            action, destination, targetType, sourceType, targetType);
    return std::format(
        "cannot {} {} of type '{}' from a value of type '{}' - an integer or other primitive "
        "is not an address; use '&x' to take an address or an explicit cast '({})x' to assert "
        "this conversion",
        action, destination, targetType, sourceType, targetType);
}

bool LLVMBackend::IsImplicitPointerToNumber(const TypeAndValue& destTV,
                                            const NamedVariable& sourceNV,
                                            llvm::Value* value) const
{
    // A fixed-array destination (`char[8] c = ...`) has its own array-init guards.
    if (destTV.Pointer || destTV.IsArrayView || destTV.IsFunctionPointer || value == nullptr
        || destTV.ConstArraySize != 0)
        return false;
    if ((sourceNV.Primary != nullptr && llvm::isa<llvm::Function>(sourceNV.Primary))
        || (sourceNV.BaseType != nullptr && sourceNV.BaseType->isFunctionTy()))
        return false;

    std::string resolved = ResolveTypeAlias(destTV.TypeName);
    if (resolved == "bool") return false;
    const bool isEnum = destTV.IsScopedEnum || !ResolveEnumTypeName(resolved).empty()
        || !destTV.Rare.get().EnumBacking.empty();
    if (!isEnum && (!IsPrimitiveTypeName(resolved) || resolved == "void")) return false;

    const auto& sourceTV = sourceNV.TypeAndValue;
    if (sourceNV.IsStringLiteral) return true;
    const std::string sourceType = ResolveTypeAlias(sourceTV.TypeName);
    if (!sourceTV.Pointer && !sourceTV.IsFunctionPointer && sourceType == resolved
        && !value->getType()->isPointerTy())
        return false;
    if (sourceTV.IsArrayView) return true;
    return value->getType()->isPointerTy();
}

std::string LLVMBackend::DescribeImplicitPointerToNumber(
    const TypeAndValue& destTV, const NamedVariable& sourceNV, llvm::Value* value,
    const std::string& action, const std::string& destination) const
{
    const auto& sourceTV = sourceNV.TypeAndValue;
    std::string sourceType = sourceNV.IsStringLiteral
        ? "const char*" : SpellType(*this, sourceTV);
    if (!sourceType.empty() && !sourceTV.IsArrayView && !sourceTV.Pointer)
    {
        std::vector<uint64_t> dimensions;
        if (sourceTV.ConstArraySize != 0)
            dimensions.push_back(sourceTV.ConstArraySize);
        dimensions.insert(dimensions.end(), sourceTV.Rare.get().ConstInnerDimensions.begin(),
                          sourceTV.Rare.get().ConstInnerDimensions.end());
        if (dimensions.empty())
        {
            auto* arrayType = llvm::dyn_cast_or_null<llvm::ArrayType>(sourceNV.BaseType);
            while (arrayType != nullptr)
            {
                dimensions.push_back(arrayType->getNumElements());
                arrayType = llvm::dyn_cast<llvm::ArrayType>(arrayType->getElementType());
            }
        }
        for (uint64_t dimension : dimensions)
            sourceType += std::format("[{}]", dimension);
    }

    if (sourceType.empty() && value != nullptr && value->getType()->isPointerTy())
    {
        if (sourceTV.IsCxxNullptrT
            || llvm::isa<llvm::ConstantPointerNull>(value))
            sourceType = "nullptr";
        else
        {
            std::unordered_set<llvm::Value*> seen;
            std::function<std::string(llvm::Value*)> inferPointerElementType;
            inferPointerElementType = [&](llvm::Value* candidate) -> std::string {
                if (candidate == nullptr || !candidate->getType()->isPointerTy()
                    || !seen.insert(candidate).second)
                    return {};
                std::string known = ResolvePointerElementTypeName(candidate);
                if (!known.empty()) return known;
                if (llvm::isa<llvm::ConstantPointerNull>(candidate)) return {};

                std::vector<llvm::Value*> incoming;
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(candidate))
                {
                    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i)
                        incoming.push_back(phi->getIncomingValue(i));
                }
                else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(candidate))
                {
                    incoming = { select->getTrueValue(), select->getFalseValue() };
                }
                else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(candidate))
                {
                    if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()))
                        for (llvm::User* user : slot->users())
                            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                                store != nullptr && store->getPointerOperand() == slot)
                                incoming.push_back(store->getValueOperand());
                }
                else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(candidate))
                    incoming.push_back(gep->getPointerOperand());
                else if (auto* cast = llvm::dyn_cast<llvm::BitCastInst>(candidate))
                    incoming.push_back(cast->getOperand(0));

                std::string joinedType;
                bool unknownIncoming = false;
                for (llvm::Value* arm : incoming)
                {
                    if (llvm::isa<llvm::ConstantPointerNull>(arm)) continue;
                    std::string armType = inferPointerElementType(arm);
                    if (armType.empty())
                    {
                        unknownIncoming = true;
                        continue;
                    }
                    if (!joinedType.empty() && joinedType != armType)
                        return {};
                    joinedType = std::move(armType);
                }
                return unknownIncoming ? std::string() : joinedType;
            };
            std::string elementType = inferPointerElementType(value);
            if (!elementType.empty())
            {
                TypeAndValue pointerType;
                pointerType.TypeName = elementType;
                pointerType.Pointer = true;
                sourceType = SpellType(*this, pointerType);
            }
        }
    }
    if (sourceType.empty() && value != nullptr && value->getType()->isPointerTy())
        sourceType = "pointer";

    const std::string destinationType = SpellType(*this, destTV);
    if (destTV.IsFloatingPoint() >= 0)
        return std::format(
            "cannot {} {} of type '{}' from a value of type '{}' - a pointer has no floating conversion",
            action, destination, destinationType, sourceType);

    std::string referenceMember;
    if (!sourceNV.OwningStructName.empty() && !sourceNV.FieldName.empty())
    {
        auto structData = dataStructures.find(sourceNV.OwningStructName);
        if (structData != dataStructures.end())
            for (const auto& field : structData->second.StructFields)
                if (field.VariableName == sourceNV.FieldName
                    && field.IsAlias && field.IsCxxRefToPointer)
                {
                    referenceMember = sourceNV.FieldPathText.empty()
                        ? sourceNV.FieldName : sourceNV.FieldPathText;
                    break;
                }
    }
    if (!referenceMember.empty())
        return std::format(
            "cannot {} {} of type '{}' from a value of type '{}' - a pointer is not a number; "
            "read the pointed-to value with '*{}'",
            action, destination, destinationType, sourceType, referenceMember);

    return std::format(
        "cannot {} {} of type '{}' from a value of type '{}' - a pointer is not a number; "
        "use an explicit cast '({})p' to convert '{}' to '{}'",
        action, destination, destinationType, sourceType,
        destinationType, sourceType, destinationType);
}

std::string LLVMBackend::DescribeStringLiteralIntoStructPointer(const TypeAndValue& destTV,
                                                   const std::string& destDesc) const
{
    TypeAndValue destBase = destTV;
    destBase.Pointer = false;
    destBase.ElemPointer = false;
    destBase.PointerDepth = 0;
    destBase.IsArrayView = false;
    const std::string displayType = SpellType(*this, destBase);
    return std::format(
        "cannot store a string literal into {} of type '{}{}' - a string literal is a "
        "'const char*', not a pointer to a '{}', so reading a member through it would interpret "
        "the characters as a '{}'. Bind the text to a '{}' value and store its address, or "
        "declare the slot 'const char*'. A cast on the literal itself is still rejected (the "
        "underlying pointer is unchanged); route it through a 'const char*' local first, e.g. "
        "'const char* r = \"...\"; {}* q = ({}*)r;', to assert the reinterpret explicitly.",
        destDesc, displayType, destTV.IsNullable ? "?" : "*",
        displayType, displayType, displayType, displayType, displayType);
}

bool LLVMBackend::HasNonTrivialDestructor(const std::string& typeName)
{
        if (typeName.empty())
            return false;
        return GetOrCreateFullDestructor(typeName) != nullptr;
    }

bool LLVMBackend::IsOwningValueType(const std::string& typeName)
{
        return HasTypeAnnotation(typeName, "unique") || HasNonTrivialDestructor(typeName);
    }

void LLVMBackend::ZeroMovedSource(llvm::Value* storage, llvm::Type* type)
{
        if (storage == nullptr || type == nullptr || builder == nullptr || !type->isSized()) return;
        const uint64_t size = module->getDataLayout().getTypeAllocSize(type);
        if (size == 0) return;
        builder->CreateMemSet(storage, builder->getInt8(0), builder->getInt64(size), llvm::Align(1));
    }

void LLVMBackend::ClearMovableTempField(llvm::Type* parentType, llvm::Value* parentStorage,
        llvm::Value* fieldIndex, llvm::Type* fieldType, bool clearConditionalOwners)
{
        if (builder == nullptr || parentStorage == nullptr || fieldType == nullptr) return;
        if (fieldIndex == nullptr)
        {
            LogError("internal compiler error: movable temporary field has invalid index metadata");
            return;
        }
        auto clearAt = [&](llvm::Value* storage) {
            llvm::Value* sourceField = nullptr;
            if (auto* parentStruct = llvm::dyn_cast_or_null<llvm::StructType>(parentType))
            {
                auto* constantIndex = llvm::dyn_cast<llvm::ConstantInt>(fieldIndex);
                if (constantIndex == nullptr || constantIndex->getZExtValue() >= parentStruct->getNumElements()
                    || parentStruct->getElementType(static_cast<unsigned>(constantIndex->getZExtValue())) != fieldType)
                {
                    LogError("internal compiler error: movable temporary field type does not match its struct slot");
                    return;
                }
                sourceField = builder->CreateStructGEP(
                    parentStruct, storage, static_cast<unsigned>(constantIndex->getZExtValue()), "movedfld");
            }
            else if (auto* parentArray = llvm::dyn_cast_or_null<llvm::ArrayType>(parentType))
            {
                if (parentArray->getElementType() != fieldType)
                {
                    LogError("internal compiler error: movable temporary field type does not match its array element");
                    return;
                }
                sourceField = builder->CreateGEP(parentArray, storage,
                    { builder->getInt32(0), fieldIndex }, "movedfld");
            }
            else
            {
                LogError("internal compiler error: movable temporary parent is neither a struct nor an array");
                return;
            }
            builder->CreateStore(llvm::Constant::getNullValue(fieldType), sourceField);
        };

        clearAt(parentStorage);
        if (!clearConditionalOwners) return;

        std::vector<llvm::GetElementPtrInst*> parentPath;
        llvm::Value* rootStorage = parentStorage;
        while (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(rootStorage))
        {
            parentPath.push_back(gep);
            rootStorage = gep->getPointerOperand();
        }
        auto* rootAlloca = llvm::dyn_cast<llvm::AllocaInst>(rootStorage);
        if (rootAlloca == nullptr) return;
        for (llvm::Value* owner : FindPendingStructTempOwnersOf(rootStorage))
        {
            auto* ownerAlloca = llvm::dyn_cast<llvm::AllocaInst>(owner);
            if (ownerAlloca == nullptr || ownerAlloca == rootAlloca
                || ownerAlloca->getAllocatedType() != rootAlloca->getAllocatedType())
                continue;
            llvm::Value* mappedStorage = ownerAlloca;
            for (auto it = parentPath.rbegin(); it != parentPath.rend(); ++it)
            {
                std::vector<llvm::Value*> indices;
                for (llvm::Value* index : (*it)->indices()) indices.push_back(index);
                mappedStorage = builder->CreateGEP((*it)->getSourceElementType(), mappedStorage,
                    indices, "movedfld.parent");
            }
            clearAt(mappedStorage);
        }
}

bool LLVMBackend::CFlatExternOwnsByValueParam(const TypeAndValue& p)
{
        if (p.Pointer || p.ElemPointer || p.IsInterface || p.IsInterfacePointer) return false;
        if (p.IsArrayView || p.IsSimd || p.ConstArraySize > 0 || p.IsMove || p.IsAlias) return false;
        return !IsForeignNontrivialCxxClass(p.TypeName) && IsOwningValueType(p.TypeName);
    }

bool LLVMBackend::HasForeignNontrivialCxxField(const std::string& typeName) const
{
        // Only IsForeignNontrivialCxxClass answers true, and with no such record and none pending
        // projection it answers false for every name without side effects: skip the field walk.
        if (cxxNontrivialRecords_.empty() && pendingCxxRecordProjections_.empty()) return false;
        std::unordered_set<std::string> seen;
        std::function<bool(const std::string&)> contains = [&](const std::string& name) {
            if (IsForeignNontrivialCxxClass(name)) return true;
            if (!seen.insert(name).second) return false;
            auto it = dataStructures.find(name);
            if (it == dataStructures.end()) return false;
            for (const auto& field : it->second.StructFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsArrayView
                    || field.IsSimd || field.IsBitfield || field.IsPadding)
                    continue;
                if (contains(field.TypeName)) return true;
            }
            return false;
        };
        return contains(typeName);
    }

bool LLVMBackend::BitCopySharesOwner(const std::string& typeName) const
{
        if (!IsCopyableType(typeName)) return true;
        auto it = dataStructures.find(typeName);
        if (typeName == "string" || it == dataStructures.end()) return false;
        for (const auto& f : it->second.StructFields)
        {
            if (f.TypeName == "__closure_fat_ptr" || IsFatEncodedClosureType(f.TypeName)) return true;
            if (f.Pointer || f.ElemPointer || f.IsArrayView || f.IsAlias) continue;
            if (f.TypeName == "string" || BitCopySharesOwner(f.TypeName)) return true;
        }
        return false;
}

bool LLVMBackend::TypeOwnsUniquePointer(const std::string& typeName, std::string* outPath,
                               std::unordered_set<std::string>* seen) const
{
        if (HasTypeAnnotation(typeName, "unique"))
        {
            if (outPath) outPath->clear();
            return true;
        }
        // Only the outermost call owns the set; a recursive call (seen != nullptr) builds none.
        std::optional<std::unordered_set<std::string>> localSeen;
        if (seen == nullptr) seen = &localSeen.emplace();
        if (!seen->insert(typeName).second) return false;
        auto it = dataStructures.find(typeName);
        if (it == dataStructures.end()) return false;
        for (const auto& f : it->second.StructFields)
        {
            // A unique interface field is a fat owning value rather than a thin pointer, but it
            // has the same non-copyable ownership contract and must block memberwise bit copies.
            bool ownsCoreUniqueField = IsCoreUniqueType(f.TypeName)
                && !f.Pointer && !f.ElemPointer
                && !f.IsArrayView && !f.IsSimd && !f.IsBitfield;
            bool ownsUniqueField = ownsCoreUniqueField
                || (f.IsUnique
                    && !f.IsAlias
                && !f.IsArrayView && !f.IsSimd && !f.IsBitfield
                && ((f.Pointer && !f.ElemPointer && f.ConstArraySize == 0)
                    || (f.IsInterface && !f.Pointer && f.ConstArraySize == 0)));
            if (ownsUniqueField)
            {
                if (outPath) *outPath = f.VariableName;
                return true;
            }
            // Only by-value struct members can carry the claim onward; a pointer member is a
            // borrow the copy shallow-shares by design.
            if (f.Pointer || f.ElemPointer || f.IsArrayView || f.IsSimd || f.IsBitfield || f.IsPadding)
                continue;
            std::string sub;
            if (TypeOwnsUniquePointer(f.TypeName, &sub, seen))
            {
                if (outPath) *outPath = f.VariableName + "." + sub;
                return true;
            }
        }
        return false;
    }

bool LLVMBackend::HasCopyOverloadFor(const std::string& typeName) const
{
        auto it = functionTable.find("copy");
        if (it == functionTable.end()) return false;
        for (const auto& sym : it->second)
            if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == typeName)
                return true;
        return false;
    }

bool LLVMBackend::IsCopyableType(const std::string& typeNameIn) const
{
        std::string base = typeNameIn;
        if (base.rfind("alias ", 0) == 0) base = base.substr(6);
        if (base.empty()) return false;
        if (base.back() == '*') return true;
        if (IsForeignNontrivialCxxClass(base))
        {
            const auto* info = GetCxxClassInfo(base);
            if (info == nullptr || info->hasDeletedCopyCtor) return false;
            for (const auto& ctor : info->constructors)
                if (ctor.isCopyCtor && !ctor.isDeleted
                    && ctor.access != cflat_cinterop::AccessPrivate)
                    return true;
            return false;
        }
        if (dataStructures.count(base) == 0) return true;
        // A raw pointer/view plus a non-trivial destructor needs an author-defined copy policy.
        // Safe destructor-backed value types may still use the memberwise synth.
        if (!HasRealCopyOverloadFor(base) && StructSynthCopyUnsafe(base))
            return false;
        if (HasCopyOverloadFor(base)) return true;
        return !TypeOwnsUniquePointer(base);
    }

bool LLVMBackend::IsImmovableFreshOperand(const NamedVariable& nv) const
{
        return nv.IsRvalue && !nv.IsExplicitMove;
}

bool LLVMBackend::IsImmovableType(const std::string& typeNameIn) const
{
        std::string base = typeNameIn;
        if (base.rfind("alias ", 0) == 0) base = base.substr(6);
        if (base.empty() || base.back() == '*') return false;
        std::unordered_set<std::string> seen;
        std::function<bool(const std::string&)> walk = [&](const std::string& name) -> bool {
            if (!seen.insert(name).second) return false;
            if (HasTypeAnnotation(name, "immovable")) return true;
            // A C++ class is immovable only when BOTH move and copy constructors are deleted; the
            // member projection is the one the by-value gate already uses (no new clang request).
            if (const CxxClassInfo* info = GetCxxClassInfo(name); info != nullptr && info->hasDeletedCopyCtor)
            {
                const CxxClassInfo* withCtors = GetCxxClassInfoWithConstructors(name);
                if (withCtors != nullptr && withCtors->hasDeletedMoveCtor) return true;
                return false;
            }
            auto it = dataStructures.find(name);
            if (it == dataStructures.end()) return false;
            for (const auto& field : it->second.StructFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsSimd
                    || field.IsBitfield || field.IsPadding || field.IsInterface)
                    continue;
                if (walk(field.TypeName)) return true;
            }
            return false;
        };
        return walk(base);
    }

bool LLVMBackend::ParamIsAliasReturnSlot(const TypeAndValue& ret, const TypeAndValue& p) const
{
        if (!ret.IsAlias || ret.Pointer || ret.ElemPointer || ret.IsArrayView || ret.IsFunctionPointer
            || ret.IsInterface || ret.IsCxxRefToPointer || ret.TypeName.empty())
            return false;
        if (!p.IsReturnInferredSink || p.IsWriteInferredSink
            || p.Pointer || p.ElemPointer || p.IsAlias || p.IsMove
            || p.IsArrayView || p.IsInterface || p.IsFunctionPointer || p.IsCxxRefToPointer)
            return false;
        if (ResolveTypeAlias(p.TypeName) != ResolveTypeAlias(ret.TypeName)) return false;
        auto* valueType = GetType(p);
        return valueType != nullptr && valueType->isStructTy();
    }

std::string LLVMBackend::AliasReturnSlotParamName(const TypeAndValue& ret,
                                                  const std::vector<TypeAndValue>& params) const
{
        for (const auto& p : params)
            if (ParamIsAliasReturnSlot(ret, p)) return p.VariableName.empty() ? "?" : p.VariableName;
        return {};
    }

void LLVMBackend::RecordAliasReturnAddressUse(const llvm::Function* function,
                                              const std::string& interfaceName)
{
        if (function == nullptr) return;
        firstAliasReturnAddressUse_.try_emplace(function->getName().str(),
            AliasReturnAddressUse{ sourceFileName, currentLine, currentColumn, interfaceName });
}

bool LLVMBackend::OwningSinkConsumesConcrete(const TypeAndValue& p) const
{
        if (p.IsInterfaceSink) return true;
        if (!p.IsOwningSink) return false;
        if (p.IsReturnInferredSink && !p.IsWriteInferredSink
            && TypeOwnsUniquePointer(p.TypeName)) return false;
        if (ResolveTypeAlias(p.TypeName) == "string")
        {
            if (p.IsMove) return true;
            if (p.IsReturnInferredSink && p.IsWriteInferredSink)
                return p.IsConsumeInferredSink;
            if (p.IsReturnInferredSink || p.IsWriteInferredSink)
                return false;
            return p.IsConsumeInferredSink;
        }
        if (p.IsConsumeInferredSink && IsCopyableType(p.TypeName)
            && ResolveTypeAlias(p.TypeName) != "string") return false;
        if (p.IsReturnInferredSink && p.IsWriteInferredSink)
            return true;
        if (p.IsConsumeInferredSink) return !IsCopyableType(p.TypeName);
        return true;
    }

bool LLVMBackend::FuncPtrParamMoveAgrees(const TypeAndValue::FuncPtrParam& dest,
        const TypeAndValue::FuncPtrParam& src)
{
        if (dest.AllocAlignValue != 0 && src.AllocAlignValue != 0
            && dest.AllocAlignValue != src.AllocAlignValue)
            return false;
        if (!dest.Pointer && !src.Pointer
            && IsCxxUniquePtrPointee(CxxUniquePtrPointee(dest.TypeName))
            && IsCxxUniquePtrPointee(CxxUniquePtrPointee(src.TypeName)))
            return true;
        if (dest.IsMove == src.IsMove) return true;
        // A consuming literal has no `move` token but does consume, so it satisfies a declared
        // sink. The reverse (source spells `move`, destination does not) still disagrees.
        if (!dest.IsMove || !src.IsOwningSink) return false;
        // ...but only when the sink CONSUMES for this concrete type. A consume-inferred sink of a
        // COPYABLE owner stores a copy, so the caller's declared-move transfer would poison a
        // source nobody took and leak it - that stays the pre-existing rejection.
        return OwningSinkConsumesConcrete(FuncPtrParamAsTypeAndValue(src, 0));
    }

int LLVMBackend::FindLostClosureSinkParam(const TypeAndValue& dest, const TypeAndValue& src)
{
        // The SIGNATURE is the proof, not IsFunctionPointer: a closure ARGUMENT reaches the
        // overload scorer with FuncPtrParams copied but IsFunctionPointer deliberately left alone.
        if (!dest.IsFunctionPointer || src.Rare.get().FuncPtrParams.empty()) return -1;
        if (dest.Rare.get().FuncPtrParams.size() != src.Rare.get().FuncPtrParams.size()) return -1;
        for (size_t i = 0; i < src.Rare.get().FuncPtrParams.size(); i++)
        {
            const auto& d = dest.Rare.get().FuncPtrParams[i];
            if (d.IsMove || d.IsOwningSink) continue;
            TypeAndValue s = FuncPtrParamAsTypeAndValue(src.Rare.get().FuncPtrParams[i], i);
            if (!OwningSinkConsumesConcrete(s)) continue;
            if (!IsOwningValueOrClosureType(s.TypeName)) continue;
            return (int)i;
        }
        return -1;
    }

std::string LLVMBackend::DescribeLostClosureSink(const TypeAndValue& dest, size_t index,
        const std::string& destDescription)
{
        // Rebuild the destination's own spelling with `move` added at the offending parameter.
        std::string family = dest.IsThinFnPtr() ? "function" : "Lambda";
        auto spellParam = [this](const TypeAndValue::FuncPtrParam& p, size_t i)
        {
            TypeAndValue tv = FuncPtrParamAsTypeAndValue(p, i);
    return tv.Rare.get().DiagnosticTypeName.empty() ? SpellType(*this, tv) : tv.Rare.get().DiagnosticTypeName;
        };
        TypeAndValue returnType;
        returnType.TypeName = dest.Rare.get().FuncPtrReturnTypeName;
        returnType.Pointer = dest.FuncPtrReturnPointer;
        returnType.PointerDepth = dest.FuncPtrReturnPointerDepth;
        std::string spelled = family + "<" + SpellType(*this, returnType) + "(";
        for (size_t i = 0; i < dest.Rare.get().FuncPtrParams.size(); i++)
        {
            if (i > 0) spelled += ", ";
            if (i == index || dest.Rare.get().FuncPtrParams[i].IsMove) spelled += "move ";
            spelled += spellParam(dest.Rare.get().FuncPtrParams[i], i);
        }
        spelled += ")>";
        return std::format(
            "this closure CONSUMES parameter {} ('{}'), but {} does not spell it - ownership cannot "
            "travel with a closure value, so the caller would free it again. Spell the sink in the "
            "type: '{}'",
            index + 1, spellParam(dest.Rare.get().FuncPtrParams[index], index),
            destDescription, spelled);
    }

bool LLVMBackend::HasRealCopyOverloadFor(const std::string& typeName) const
{
        auto it = functionTable.find("copy");
        if (it == functionTable.end()) return false;
        const std::string synthName = typeName + ".copy.synth";
        for (const auto& sym : it->second)
            if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == typeName
                && sym.UniqueName != synthName)
                return true;
        return false;
    }

bool LLVMBackend::ClosureCaptureDeepCopyable(const std::string& typeName)
{
        if (!IsOwningValueType(typeName)) return false;
        if (HasRealCopyOverloadFor(typeName)) return true;
        auto ds = dataStructures.find(typeName);
        if (ds == dataStructures.end()) return false;
        for (const auto& f : ds->second.StructFields)
            if (f.Pointer || f.ElemPointer || f.IsArrayView)
                return false;
        return true;
    }

// The env clone copies every owned capture; these types refuse that copy (see the lambda capture move).
bool LLVMBackend::ClosureCaptureHasNoCopy(const std::string& typeName)
{
        if (HasCopyOverloadFor(typeName)) return false;
        if (IsCoreUniqueType(typeName) || HasTypeAnnotation(typeName, "unique")) return true;
        return HasNonTrivialDestructor(typeName)
            && (TypeOwnsUniquePointer(typeName) || StructSynthCopyUnsafe(typeName));
    }

bool LLVMBackend::StructSynthCopyUnsafe(const std::string& typeName) const
{
        if (typeName == "string" || typeName == "__closure_fat_ptr") return false;
        auto it = dataStructures.find(typeName);
        if (it == dataStructures.end() || it->second.Destructor == nullptr) return false;
        for (const auto& f : it->second.StructFields)
            if (f.Pointer || f.ElemPointer || f.IsArrayView)
                return true;
        return false;
    }

bool LLVMBackend::HasArrowOverloadFor(const std::string& typeName) const
{
        if (IsCxxRecord(typeName))
            const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(typeName, "operator->");
        auto it = functionTable.find("operator->");
        if (it == functionTable.end()) return false;
        for (const auto& sym : it->second)
            if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == typeName)
                return true;
        return false;
    }

bool LLVMBackend::MemberIsScalarField(const std::string& typeName, const std::string& memberName) const
{
        auto ds = dataStructures.find(typeName);
        if (ds == dataStructures.end()) return false;
        for (const auto& f : ds->second.StructFields)
        {
            if (f.VariableName != memberName) continue;
            return !f.Pointer && !f.IsInterface && !f.IsFunctionPointer
                && f.ConstArraySize == 0 && f.TypeName != "string"
                && dataStructures.find(f.TypeName) == dataStructures.end();
        }
        return false;
    }

bool LLVMBackend::TypeHasMember(const std::string& typeName, const std::string& memberName) const
{
        const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(typeName, memberName);
        if (auto ds = dataStructures.find(typeName); ds != dataStructures.end())
        {
            for (const auto& f : ds->second.StructFields)
                if (f.VariableName == memberName) return true;
            for (const auto& b : ds->second.Bitfields)
                if (b.Name == memberName) return true;
        }
        if (auto fn = functionTable.find(memberName); fn != functionTable.end())
            for (const auto& sym : fn->second)
                if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == typeName)
                    return true;
        if (!IsCxxRecord(typeName)
            && functionTable.find(typeName + "." + memberName) != functionTable.end())
            return true;
        return GetWinrtSlot(typeName, memberName) != nullptr;
    }

bool LLVMBackend::IsCxxStaticMethod(const std::string& typeName, const std::string& memberName,
                                    bool staticOnly)
{
        EnsureCxxMemberProjected(typeName, memberName);
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        auto has = [&](const std::vector<std::string>& names) {
            return std::find(names.begin(), names.end(), memberName) != names.end();
        };
        return info != nullptr && has(info->staticMethodNames)
            && !(staticOnly && has(info->instanceMethodNames))
            && GetFunction(typeName + "." + memberName) != nullptr;
    }

bool LLVMBackend::HasOnlyCxxDefaultWrappers(const std::string& typeName,
                                            const std::string& memberName,
                                            bool isStatic) const
{
        const std::string key = isStatic ? typeName + "." + memberName : memberName;
        auto fn = functionTable.find(key);
        if (fn == functionTable.end()) return false;
        bool sawWrapper = false;
        for (const auto& sym : fn->second)
        {
            if (!isStatic
                && (sym.Parameters.empty() || sym.Parameters[0].TypeName != typeName))
                continue;
            if (!sym.UniqueName.starts_with("__cflat_dflt_")) return false;
            sawWrapper = true;
        }
        return sawWrapper;
}

bool LLVMBackend::IsNonStaticMember(const std::string& typeName, const std::string& memberName)
{
        if (IsCxxRecord(typeName))
        {
            EnsureCxxMemberProjected(typeName, memberName);
            if (TypeHasMember(typeName, memberName)) return true;
            std::set<std::string> visited;
            std::function<bool(const std::string&)> hasInstanceMember = [&](const std::string& owner) {
                if (!visited.insert(owner).second) return false;
                auto record = cxxRecordEntries_.find(owner);
                if (record != cxxRecordEntries_.end())
                {
                    if (std::any_of(record->second.fields.begin(), record->second.fields.end(),
                        [&](const auto& field) { return field.name == memberName; }))
                        return true;
                }
                if (const CxxClassInfo* info = GetCxxClassInfo(owner))
                {
                    if (info->fieldAccess.count(memberName) != 0) return true;
                    if (std::any_of(info->directMethods.begin(), info->directMethods.end(),
                        [&](const auto& method) {
                            return method.raw.name == memberName
                                && method.raw.kind == cflat_cinterop::RawCxxMember::Instance;
                        }))
                        return true;
                    for (const auto& base : info->bases)
                        if (hasInstanceMember(base.name)) return true;
                }
                return false;
            };
            return hasInstanceMember(typeName);
        }

        if (auto record = dataStructures.find(typeName); record != dataStructures.end())
        {
            if (std::any_of(record->second.StructFields.begin(), record->second.StructFields.end(),
                [&](const auto& field) { return field.VariableName == memberName; }))
                return true;
            if (std::any_of(record->second.Bitfields.begin(), record->second.Bitfields.end(),
                [&](const auto& field) { return field.Name == memberName; }))
                return true;
        }
        auto functions = functionTable.find(memberName);
        if (functions != functionTable.end())
            for (const auto& function : functions->second)
                if (function.IsMethod && !function.Parameters.empty()
                    && function.Parameters.front().TypeName == typeName)
                    return true;
        return false;
}

llvm::Function* LLVMBackend::GetOrCreateMemberwiseCopy(const std::string& typeName)
{
        if (auto it = memberwiseCopyCache_.find(typeName); it != memberwiseCopyCache_.end())
            return it->second;
        auto dsIt = dataStructures.find(typeName);
        if (dsIt == dataStructures.end()) return nullptr;
        const auto& structData = dsIt->second;
        auto* structTy = structData.StructType;
        if (structTy == nullptr) return nullptr;

        // Refuse before creating IR when a C++ field has no usable copy constructor. The
        // synthesized function cannot be completed after a field copy reports an error.
        std::unordered_set<std::string> copyabilitySeen;
        std::string failedClass;
        std::string failedField;
        std::function<bool(const std::string&, const std::string&)> canCopyField;
        canCopyField = [&](const std::string& fieldType, const std::string& fieldPath) {
            if (IsForeignNontrivialCxxClass(fieldType))
            {
                if (FindCxxCopyCtor(fieldType) != nullptr) return true;
                const CxxClassInfo* info = GetCxxClassInfo(fieldType);
                if (info != nullptr && info->hasTrivialCopyCtor && !info->hasDeletedCopyCtor)
                    return true;
                failedClass = fieldType;
                failedField = fieldPath;
                return false;
            }
            if (!copyabilitySeen.insert(fieldType).second) return true;
            auto nested = dataStructures.find(fieldType);
            if (nested == dataStructures.end()) return true;
            const auto& nestedFields = nested->second.StructFields;
            for (const auto& field : nestedFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsSimd
                    || field.IsBitfield || field.IsPadding)
                    continue;
                const std::string nestedPath = fieldPath.empty()
                    ? field.VariableName : fieldPath + "." + field.VariableName;
                if (!canCopyField(field.TypeName, nestedPath)) return false;
            }
            return true;
        };
        for (const auto& field : structData.StructFields)
        {
            if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsSimd
                || field.IsBitfield || field.IsPadding)
                continue;
            if (!canCopyField(field.TypeName, field.VariableName))
            {
                const CxxClassInfo* info = GetCxxClassInfo(failedClass);
                const bool deleted = info != nullptr && info->hasDeletedCopyCtor;
                LogError(std::format(
                    "cannot copy struct '{}' because field '{}' contains C++ class '{}' whose "
                    "copy constructor is {}",
                    typeName, failedField, DisplayCxxClassName(failedClass),
                    deleted ? "deleted" : "not accessible from the imported header"));
                return nullptr;
            }
        }

        // Signature: T copy(T self) - self by value (a borrow; not destructed), result by value.
        auto* fnTy = llvm::FunctionType::get(structTy, { structTy }, false);
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage,
                                          typeName + ".copy.synth", *module);
        fn->arg_begin()->setName("self");
        memberwiseCopyCache_[typeName] = fn;   // memoize before body (re-entrancy / recursion safe)

        // Register so overload resolution (user `x.copy()` + internal copy calls) finds it.
        {
            FunctionSymbol sym;
            sym.UniqueName = typeName + ".copy.synth";
            sym.Function   = fn;
            sym.ReturnType = TypeAndValue{ typeName, "", false };
            sym.ReturnType.IsMove = true;       // the fresh copy is owned by the caller
            sym.Parameters = { TypeAndValue{ typeName, "self", false } };
            functionTable["copy"].push_back(sym);
            RecordLastFunctionSymbol("copy");
        }

        auto savedIP = builder->saveIP();
        auto* entry = llvm::BasicBlock::Create(*context, "entry", fn);
        builder->SetInsertPoint(entry);

        // A struct holding a nontrivial C++ field starts from raw storage: no live C++ object
        // representation is placed over a field before its copy constructor runs. Any other
        // struct starts as the shallow `result = self` it always was, so the receiver-temp
        // retention walk keeps its verdict for a by-value snapshot of a pointee (test_move).
        auto* resultSlot = builder->CreateAlloca(structTy, nullptr, "result");
        if (HasForeignNontrivialCxxField(typeName))
            builder->CreateStore(llvm::Constant::getNullValue(structTy), resultSlot);
        else
            builder->CreateStore(&*fn->arg_begin(), resultSlot);
        auto* sourceSlot = builder->CreateAlloca(structTy, nullptr, "source");
        builder->CreateStore(&*fn->arg_begin(), sourceSlot);

        // An unwind out of a field copy destroys the fields already deep-copied; the rest still
        // alias `self` and must not be touched.
        UnwindPartialScope copiedFields(*this);
        // Copy fields into the fresh object; never place a live C++ object representation over
        // a field before its copy constructor starts its lifetime.
        for (unsigned i = 0; i < structData.StructFields.size(); ++i)
        {
            const auto& f = structData.StructFields[i];
            const unsigned element = CxxFieldElementIndex(structData, i);
            if (element == std::numeric_limits<unsigned>::max())
            {
                if (IsForeignNontrivialCxxClass(f.TypeName))
                {
                    auto* fieldPtr = CreateCxxFieldGEP(structData, resultSlot, i, "fld");
                    auto* sourceFieldPtr = CreateCxxFieldGEP(structData, sourceSlot, i, "fldsrc");
                    if (EmitCxxCopyOrMoveConstruct(f.TypeName, fieldPtr, sourceFieldPtr,
                            /*useMove*/ false,
                            std::format("in synthesized copy of struct '{}', field '{}'",
                                        typeName, f.VariableName).c_str(),
                            {}, false, /*directInit*/ true))
                        NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, fieldPtr, f.TypeName);
                }
                continue;
            }
            auto* fieldPtr = CreateCxxFieldGEP(structData, resultSlot, i, "fld");
            auto* sourceFieldPtr = CreateCxxFieldGEP(structData, sourceSlot, i, "fldsrc");
            auto* fieldTy = structTy->getElementType(element);
            if (f.Pointer || f.ElemPointer || f.IsArrayView || f.IsSimd
                || f.IsBitfield || f.IsPadding)
            {
                builder->CreateStore(builder->CreateLoad(fieldTy, sourceFieldPtr), fieldPtr);
                continue;                       // pointer/view/simd/bitfield/pad: shallow
            }
            if (f.ConstArraySize > 0)
            {
                // Owning fixed-array value field: deep-copy every element so the copy is
                // independent (FULLY-LIVE contract, in lockstep with the destructor).
                llvm::Type* elemTy = nullptr;
                uint64_t n = PeelFixedArrayType(structTy->getElementType(element), elemTy);
                auto* base = CreateCxxFieldGEP(structData, resultSlot, i, "fldarr");
                auto* sourceBase = CreateCxxFieldGEP(structData, sourceSlot, i, "fldarrsrc");
                EmitFixedArrayCopyConstruct(f.TypeName, fieldTy, base, sourceBase,
                    std::format("in synthesized copy of struct '{}', field '{}'",
                                typeName, f.VariableName).c_str());
                NoteUnwindArrayPrefix(base, elemTy, builder->getInt64(n), f.TypeName);
                continue;
            }
            if (!HasCopyOverloadFor(f.TypeName) && !IsOwningValueType(f.TypeName)
                && !IsForeignNontrivialCxxClass(f.TypeName)
                && !IsLoweredCFlatOnlyStruct(f.TypeName))
            {
                builder->CreateStore(builder->CreateLoad(fieldTy, sourceFieldPtr), fieldPtr);
                continue;                       // POD field: the shallow copy is already correct
            }
            if (IsForeignNontrivialCxxClass(f.TypeName))
            {
                EmitCxxCopyOrMoveConstruct(f.TypeName, fieldPtr, sourceFieldPtr,
                    /*useMove*/ false,
                    std::format("in synthesized copy of struct '{}', field '{}'",
                                typeName, f.VariableName).c_str(),
                    {}, false, /*directInit*/ true);
                NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, fieldPtr, f.TypeName);
                continue;
            }
            if (IsLoweredCFlatOnlyStruct(f.TypeName))
            {
                if (!EmitLoweredMemberwiseCopy(f.TypeName, fieldTy, fieldPtr, sourceFieldPtr,
                                               "in synthesized copy of nested field"))
                    continue;
                NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, fieldPtr, f.TypeName);
                continue;
            }
            NamedVariable argNV;
            argNV.Storage  = sourceFieldPtr;
            argNV.BaseType = fieldTy;
            argNV.TypeAndValue.TypeName = f.TypeName;
            if (auto* copied = CreateOverloadedFunctionCall("copy", { argNV }))
            {
                builder->CreateStore(copied, fieldPtr);
                NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, fieldPtr, f.TypeName);
            }
        }
        copiedFields.Release();

        auto* resultVal = builder->CreateLoad(structTy, resultSlot, "copyresult");
        builder->CreateRet(resultVal);
        builder->restoreIP(savedIP);
        return fn;
    }

/*
 * i8* __closure_env_move(i8** slot): move the env in *slot out, returning the env for the
 * destination; *slot keeps a valid moved-from env. Null or borrowed (untagged): shared as is.
 * Scalar-only env (null cleanup): the destination gets a clone, the source keeps its env.
 * Otherwise the destination takes the env and the source gets a byte copy on which the
 * per-closure cleanup fn runs MOVE (mode 2) field by field (scalars kept, owning fields nulled
 * in the source, captured closures moved recursively).
 */
llvm::Function* LLVMBackend::GetOrCreateClosureEnvMove()
{
        if (llvm::Function* existing = module->getFunction("__closure_env_move")) return existing;
        llvm::Function* envNew = GetFunction("__closure_env_new");
        if (envNew == nullptr) return nullptr;
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* fnTy = llvm::FunctionType::get(i8PtrTy, { cflat_llvm::PointerTo(i8PtrTy) }, false);
        // weak_odr: modules that each emitted it (core cache, C++ wrappers) merge to one.
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::WeakODRLinkage,
                                          "__closure_env_move", *module);
        auto* entry = llvm::BasicBlock::Create(*context, "entry", fn);
        auto* share = llvm::BasicBlock::Create(*context, "share", fn);
        auto* owned = llvm::BasicBlock::Create(*context, "owned", fn);
        auto* clone = llvm::BasicBlock::Create(*context, "clone", fn);
        auto* transfer = llvm::BasicBlock::Create(*context, "transfer", fn);
        llvm::IRBuilder<> b(entry);
        auto* i64Ty = b.getInt64Ty();
        auto untag = [&](llvm::Value* tagged) {
            return b.CreateIntToPtr(b.CreateAnd(b.CreatePtrToInt(tagged, i64Ty),
                                                b.getInt64(~uint64_t(1))), i8PtrTy);
        };
        llvm::Value* slot = fn->getArg(0);
        llvm::Value* env = b.CreateLoad(i8PtrTy, slot);
        llvm::Value* bits = b.CreatePtrToInt(env, i64Ty);
        b.CreateCondBr(b.CreateICmpEQ(b.CreateAnd(bits, 1), b.getInt64(0)), share, owned);
        b.SetInsertPoint(share);
        b.CreateRet(env);
        b.SetInsertPoint(owned);
        llvm::Value* captures = untag(env);
        llvm::Value* size = b.CreateLoad(i64Ty, b.CreateConstGEP1_64(b.getInt8Ty(), captures, -16));
        llvm::Value* cleanup = b.CreateLoad(i8PtrTy, b.CreateConstGEP1_64(b.getInt8Ty(), captures, -8));
        llvm::Value* fresh = b.CreateCall(envNew->getFunctionType(), envNew, { size, cleanup });
        llvm::Value* freshCaptures = untag(fresh);
        b.CreateMemCpy(freshCaptures, llvm::MaybeAlign(1), captures, llvm::MaybeAlign(1), size);
        b.CreateCondBr(b.CreateICmpEQ(cleanup, llvm::ConstantPointerNull::get(i8PtrTy)), clone, transfer);
        b.SetInsertPoint(clone);
        b.CreateRet(fresh);
        b.SetInsertPoint(transfer);
        auto* cleanupTy = llvm::FunctionType::get(b.getVoidTy(), { i8PtrTy, i8PtrTy, b.getInt32Ty() }, false);
        b.CreateCall(cleanupTy, cleanup, { captures, freshCaptures, b.getInt32(2) });
        b.CreateStore(fresh, slot);
        b.CreateRet(env);
        return fn;
}

static constexpr const char* kClosureCodeMD = "cflat.closure.code";
static constexpr const char* kClosureGuardName = "__closure_checked_code";

llvm::Value* LLVMBackend::CheckedClosureCode(llvm::Value* code, const TypeAndValue& closureType)
{
        auto* load = llvm::dyn_cast<llvm::ExtractValueInst>(code);
        if (load == nullptr) return code;
        if (module->getFunction(kClosureGuardName) == nullptr)
        {
            auto* abortFn = GetFunction("__closure_null_call");
            if (abortFn == nullptr) return code;
            auto* ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
            auto* type = llvm::FunctionType::get(ptrTy, { ptrTy, ptrTy }, false);
            auto* guard = llvm::Function::Create(type, llvm::Function::InternalLinkage, kClosureGuardName, *module);
            guard->addFnAttr(llvm::Attribute::AlwaysInline);
            auto* entry = llvm::BasicBlock::Create(*context, "entry", guard);
            auto* nullBB = llvm::BasicBlock::Create(*context, "null", guard);
            auto* okBB = llvm::BasicBlock::Create(*context, "ok", guard);
            llvm::IRBuilder<> b(entry);
            b.CreateCondBr(b.CreateIsNull(guard->getArg(0)), nullBB, okBB,
                           llvm::MDBuilder(*context).createBranchWeights(1, 1u << 20));
            b.SetInsertPoint(nullBB);
            b.CreateCall(abortFn->getFunctionType(), abortFn, { guard->getArg(1) });
            b.CreateUnreachable();
            b.SetInsertPoint(okBB);
            b.CreateRet(guard->getArg(0));
        }
        TypeAndValue shown = closureType;
        shown.VariableName.clear();
        load->setMetadata(kClosureCodeMD, llvm::MDNode::get(*context,
            { llvm::MDString::get(*context, SpellTypeForSymbolDump(*this, shown)) }));
        return code;
}

void LLVMBackend::InsertClosureNullChecks()
{
        auto* guard = module->getFunction(kClosureGuardName);
        if (guard == nullptr) return;
        const unsigned kind = context->getMDKindID(kClosureCodeMD);
        llvm::StringMap<llvm::Constant*> typeNames;
        for (auto& function : *module)
            for (auto& block : function)
                for (auto& inst : llvm::make_early_inc_range(block))
                {
                    auto* node = inst.hasMetadataOtherThanDebugLoc() ? inst.getMetadata(kind) : nullptr;
                    if (node == nullptr) continue;
                    inst.setMetadata(kind, nullptr);
                    const llvm::StringRef type = llvm::cast<llvm::MDString>(node->getOperand(0))->getString();
                    llvm::IRBuilder<> b(inst.getNextNode());
                    b.SetCurrentDebugLocation(inst.getDebugLoc());
                    auto*& name = typeNames[type];
                    if (name == nullptr) name = b.CreateGlobalString(type, "closure_type");
                    auto* checked = b.CreateCall(guard, { &inst, name }, "checked_code");
                    inst.replaceUsesWithIf(checked, [&](llvm::Use& use) { return use.getUser() != checked; });
                }
}

namespace
{
/*
 * Which functions can free a closure env, directly or in a callee. Visible follows the calls whose
 * body is in the module; ByType also follows an indirect call to every address-taken function of its
 * type; Unseen takes every indirect call and every call out of the module for a release, except
 * intrinsics and the C library. The allocator entry points (their hooks never see closures) never do.
 */
enum class ReleaseScan { Visible, ByType, Unseen };
class ClosureReleaseReach
{
public:
    ClosureReleaseReach(llvm::Module& module, llvm::Function* freeFn,
                        const llvm::SmallPtrSetImpl<llvm::Function*>& allocators, ReleaseScan scan)
        : freeFn_(freeFn), allocators_(allocators), scan_(scan), libraryImpl_(module.getTargetTriple()),
          library_(libraryImpl_)
    {
        if (scan != ReleaseScan::ByType) return;
        for (auto& function : module)
            if (!function.isDeclaration() && function.hasAddressTaken())
                addressTaken_[function.getFunctionType()].push_back(&function);
    }

    void Scan(llvm::ArrayRef<llvm::Function*> roots)
    {
        llvm::SmallVector<llvm::Function*> work;
        auto enqueue = [&](llvm::Function* function) {
            if (seen_.insert(function).second) work.push_back(function);
        };
        for (llvm::Function* root : roots) enqueue(root);
        llvm::SmallVector<llvm::Function*> hits;
        auto hit = [&](llvm::Function* function) {
            if (reaching_.insert(function).second) hits.push_back(function);
        };
        while (!work.empty())
        {
            llvm::Function* function = work.pop_back_val();
            for (auto& inst : llvm::instructions(function))
            {
                auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
                if (call == nullptr || call->isInlineAsm()) continue;
                llvm::Function* callee = Callee(*call);
                if (callee == freeFn_) hit(function);
                else if (callee != nullptr)
                {
                    if (allocators_.contains(callee)) continue;
                    if (callee->isDeclaration()) { if (IsUnseen(*call, *callee)) hit(function); continue; }
                    callers_[callee].push_back(function);
                    enqueue(callee);
                }
                else if (scan_ == ReleaseScan::Unseen) hit(function);
                else if (scan_ == ReleaseScan::ByType)
                {
                    auto [entry, isNew] = callersOfType_.try_emplace(call->getFunctionType());
                    entry->second.push_back(function);
                    if (!isNew) continue;
                    if (auto targets = addressTaken_.find(call->getFunctionType()); targets != addressTaken_.end())
                        for (llvm::Function* target : targets->second) enqueue(target);
                }
            }
        }
        while (!hits.empty())
        {
            llvm::Function* function = hits.pop_back_val();
            if (auto callers = callers_.find(function); callers != callers_.end())
                for (llvm::Function* caller : callers->second) hit(caller);
            auto* type = function->getFunctionType();
            if (scan_ != ReleaseScan::ByType || callersOfType_.find(type) == callersOfType_.end()
                || !function->hasAddressTaken() || !releasingTypes_.insert(type).second) continue;
            for (llvm::Function* caller : callersOfType_[type]) hit(caller);
        }
    }

    bool Reaches(llvm::Function* function) const { return reaching_.contains(function); }

    // Whether this call can free an env.
    bool Reaches(const llvm::CallBase& call) const
    {
        if (call.isInlineAsm()) return false;
        llvm::Function* callee = Callee(call);
        if (callee == nullptr)
            return scan_ == ReleaseScan::Unseen || releasingTypes_.contains(call.getFunctionType());
        return callee == freeFn_ || reaching_.contains(callee) || (callee->isDeclaration() && IsUnseen(call, *callee));
    }

private:
    static llvm::Function* Callee(const llvm::CallBase& call)
    {
        return llvm::dyn_cast<llvm::Function>(call.getCalledOperand()->stripPointerCasts());
    }

    // A call out of the module that may call back: not an intrinsic, not a C library function
    // without a callback argument.
    bool IsUnseen(const llvm::CallBase& call, const llvm::Function& callee) const
    {
        if (scan_ != ReleaseScan::Unseen || allocators_.contains(&callee)) return false;
        if (callee.isIntrinsic()) return callee.getName().starts_with("llvm.coro.");
        llvm::LibFunc known;
        return !library_.getLibFunc(callee, known) || known == llvm::LibFunc_qsort
            || std::any_of(call.arg_begin(), call.arg_end(), [](const llvm::Use& argument) {
                   return llvm::isa<llvm::Function>(argument.get()->stripPointerCasts()); });
    }

    llvm::Function* freeFn_;
    const llvm::SmallPtrSetImpl<llvm::Function*>& allocators_;
    ReleaseScan scan_;
    llvm::TargetLibraryInfoImpl libraryImpl_;
    llvm::TargetLibraryInfo library_;
    llvm::DenseMap<llvm::FunctionType*, llvm::SmallVector<llvm::Function*, 4>> addressTaken_;
    llvm::DenseMap<llvm::Function*, llvm::SmallVector<llvm::Function*, 4>> callers_;
    llvm::DenseMap<llvm::FunctionType*, llvm::SmallVector<llvm::Function*, 4>> callersOfType_;
    llvm::SmallPtrSet<llvm::FunctionType*, 8> releasingTypes_;
    llvm::SmallPtrSet<llvm::Function*, 32> seen_, reaching_;
};

using ClosurePath = llvm::SmallVector<unsigned, 4>;

// Every place a closure sits by value in `type` (a closure parameter, or a field of a struct parameter).
void CollectClosurePaths(llvm::Type* type, llvm::Type* closureType, ClosurePath& prefix,
                         std::vector<ClosurePath>& paths)
{
        if (type == closureType) { paths.push_back(prefix); return; }
        const unsigned count = type->isStructTy() ? type->getStructNumElements()
            : type->isArrayTy() ? static_cast<unsigned>(std::min<uint64_t>(type->getArrayNumElements(), 16)) : 0;
        for (unsigned i = 0; i < count && paths.size() < 16; ++i)
        {
            prefix.push_back(i);
            CollectClosurePaths(type->isStructTy() ? type->getStructElementType(i) : type->getArrayElementType(),
                                closureType, prefix, paths);
            prefix.pop_back();
        }
}

/*
 * The instructions that read `value` or anything computed from it, through the local slots it is
 * spilled to. A destructor of the slot is the owner's own release, not a read. False when the value or
 * its slot is stored elsewhere (a nested closure captures it): then it can be read at any time.
 */
bool CollectClosureReads(llvm::Value* value, llvm::SmallPtrSetImpl<llvm::Instruction*>& reads)
{
        llvm::SmallVector<llvm::Value*, 8> work{ value };
        llvm::SmallPtrSet<llvm::Value*, 8> slots;
        bool complete = true;
        while (!work.empty())
        {
            llvm::Value* current = work.pop_back_val();
            for (llvm::User* user : current->users())
            {
                auto* inst = llvm::dyn_cast<llvm::Instruction>(user);
                if (inst == nullptr) continue;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    if (store->getValueOperand() != current) continue;
                    auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand()->stripPointerCasts());
                    if (slot == nullptr) complete = false;
                    else if (slots.insert(slot).second) work.push_back(slot);
                    continue;
                }
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(inst); call != nullptr && call->getCalledFunction()
                    && call->getCalledFunction()->getName().contains(".dtor")) continue;
                // A call result is a new value; everything else (extract, cast, GEP, load) carries it on.
                if (reads.insert(inst).second && !llvm::isa<llvm::CallBase>(inst)) work.push_back(inst);
            }
        }
        return complete;
}

/*
 * What can run after `from` (or before it, with Forward = false), without running `barrier` again.
 */
template <bool Forward>
class Reachable
{
public:
    Reachable(llvm::ArrayRef<llvm::Instruction*> from, const llvm::Instruction* barrier) : barrier_(barrier)
    {
        llvm::SmallVector<llvm::BasicBlock*> work;
        auto leave = [&](llvm::BasicBlock* block) {
            if constexpr (Forward) { for (auto* next : llvm::successors(block)) if (blocks_.insert(next).second) work.push_back(next); }
            else { for (auto* next : llvm::predecessors(block)) if (blocks_.insert(next).second) work.push_back(next); }
        };
        for (llvm::Instruction* start : from)
        {
            starts_.push_back(start);
            const bool blocked = barrier != nullptr && start != barrier && barrier->getParent() == start->getParent()
                && Before(start, barrier);
            if (!blocked) leave(start->getParent());
        }
        while (!work.empty())
        {
            llvm::BasicBlock* block = work.pop_back_val();
            if (barrier == nullptr || barrier->getParent() != block) leave(block);
        }
    }

    bool Contains(const llvm::Instruction* inst) const
    {
        if (blocks_.contains(inst->getParent())
            && (barrier_ == nullptr || barrier_->getParent() != inst->getParent() || Before(inst, barrier_))) return true;
        for (const llvm::Instruction* start : starts_)
            if (start->getParent() == inst->getParent() && start != inst && Before(start, inst)) return true;
        return false;
    }

private:
    static bool Before(const llvm::Instruction* a, const llvm::Instruction* b)
    {
        return Forward ? a->comesBefore(b) : b->comesBefore(a);
    }

    const llvm::Instruction* barrier_;
    llvm::SmallVector<const llvm::Instruction*, 4> starts_;
    llvm::SmallPtrSet<const llvm::BasicBlock*, 16> blocks_;
};

// A closure loaded before an argument that can release it, up to the calls that take it.
struct ClosureArgumentHold { llvm::LoadInst* Load; ClosurePath Path; llvm::SmallVector<llvm::CallBase*, 2> Takers; };

/*
 * `g(f())` and `run(g, f())` load g before f runs, and f may replace g: the loads of `function` with one
 * of `releases` between the load and a call that takes the value or its env. The same for a struct that
 * holds closures.
 */
std::vector<ClosureArgumentHold> CollectClosureArgumentHolds(llvm::Function& function, llvm::Type* closureType,
                                                             llvm::ArrayRef<llvm::Instruction*> releases)
{
        std::vector<ClosureArgumentHold> result;
        for (auto& inst : llvm::instructions(function))
        {
            auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst);
            if (load == nullptr) continue;
            std::vector<ClosurePath> paths;
            ClosurePath prefix;
            CollectClosurePaths(load->getType(), closureType, prefix, paths);
            for (auto& path : paths)
            {
                ClosureArgumentHold hold{ load, path, {} };
                llvm::SmallVector<llvm::Value*, 8> work{ load };
                llvm::SmallPtrSet<llvm::Value*, 8> seen;
                while (!work.empty())
                    for (llvm::User* user : work.pop_back_val()->users())
                    {
                        if (!seen.insert(user).second) continue;
                        if (auto* field = llvm::dyn_cast<llvm::ExtractValueInst>(user); field != nullptr
                            && field->getAggregateOperand() == load
                            && !std::equal(path.begin(), path.begin() + std::min<size_t>(path.size(), field->getNumIndices()),
                                           field->idx_begin())) continue;   // another field
                        if (auto* call = llvm::dyn_cast<llvm::CallBase>(user)) hold.Takers.push_back(call);
                        else if (llvm::isa<llvm::ExtractValueInst, llvm::InsertValueInst, llvm::CastInst, llvm::BinaryOperator,
                                           llvm::PHINode, llvm::SelectInst>(user)) work.push_back(user);
                    }
                if (hold.Takers.empty()) continue;
                const bool local = std::all_of(hold.Takers.begin(), hold.Takers.end(), [&](llvm::CallBase* taker) {
                    return taker->getParent() == load->getParent() && load->comesBefore(taker); });
                bool between = false;
                if (local)
                    between = std::any_of(releases.begin(), releases.end(), [&](llvm::Instruction* release) {
                        return release->getParent() == load->getParent() && load->comesBefore(release)
                            && std::any_of(hold.Takers.begin(), hold.Takers.end(), [&](llvm::CallBase* taker) {
                                   return release->comesBefore(taker); }); });
                else
                {
                    llvm::SmallVector<llvm::Instruction*, 4> takers(hold.Takers.begin(), hold.Takers.end());
                    Reachable<true> after(load, load);
                    Reachable<false> before(takers, load);
                    between = std::any_of(releases.begin(), releases.end(), [&](llvm::Instruction* release) {
                        return after.Contains(release) && before.Contains(release); });
                }
                if (between) result.push_back(std::move(hold));
            }
        }
        return result;
}
}

/*
 * A closure stays alive while it runs. core/function.cb keeps a list of holds per thread; a hold names
 * an env by address and never reads it, so holding an env that is freed already is harmless. While a
 * hold on an env is open, its release is put off until the hold closes.
 *
 * Who holds, in a program where some closure body can release a closure through code in the module:
 *  - such a body, its own env;
 *  - a function that reads a closure parameter after a call that can release one, that closure;
 *  - a function that loads a closure before an argument that can release it, that closure.
 * The body of the function moves into `<name>.held`; what stays closes the holds however it is left.
 * A hold opens just before the first call that may release anything: a run without one pays a flag test.
 * Runs once every body is linked.
 */
void LLVMBackend::HoldRunningClosures()
{
        llvm::SmallVector<llvm::Function*> bodies;
        for (auto& function : *module)
            if (!function.isDeclaration() && function.hasFnAttribute(kClosureEnvArgumentAttr))
                bodies.push_back(&function);
        llvm::Function* freeFn = GetFunction("__closure_env_free");
        if (bodies.empty() || freeFn == nullptr) return;
        MaterializeCoreIfLazy();
        llvm::SmallPtrSet<llvm::Function*, 16> allocators;
        for (const char* name : { "operator new", "operator delete" })
            if (auto symbols = functionTable.find(name); symbols != functionTable.end())
                for (const auto& symbol : symbols->second) allocators.insert(symbol.Function);

        // A held env: an argument of the function (at a path into it), or a loaded value.
        struct Hold { unsigned Argument = 0; ClosurePath Path; bool IsEnv = false; };
        struct HeldFunction { std::vector<Hold> Holds; std::vector<ClosureArgumentHold> Loads; };
        llvm::MapVector<llvm::Function*, HeldFunction> held;
        ClosureReleaseReach visible(*module, freeFn, allocators, ReleaseScan::Visible);
        visible.Scan(bodies);
        auto canHold = [](const llvm::Function* function) {
            return !function->isVarArg() && !function->hasFnAttribute(llvm::Attribute::PresplitCoroutine)
                && !function->hasFnAttribute(llvm::Attribute::Naked);
        };
        for (llvm::Function* body : bodies)
        {
            unsigned envIndex = 0;
            body->getFnAttribute(kClosureEnvArgumentAttr).getValueAsString().getAsInteger(10, envIndex);
            body->removeFnAttr(kClosureEnvArgumentAttr);
            if (visible.Reaches(body) && envIndex < body->arg_size() && canHold(body))
                held[body].Holds.push_back({ envIndex, {}, true });
        }
        if (held.empty()) return;

        auto* closureTy = GetClosureFatPtrType();
        llvm::Function* openFn = GetFunction("__closure_hold_open");
        llvm::Function* closeFn = GetFunction("__closure_hold_close");
        llvm::Function* releaseFn = GetFunction("__closure_env_release");
        auto* holdsVar = module->getGlobalVariable("__closure_holds", /*AllowInternal*/ true);
        llvm::Function* forgetFn = GetFunction("__closure_hold_forget");
        llvm::Function* staleFn = GetFunction("__closure_hold_stale");
        llvm::Function* envNewFn = GetFunction("__closure_env_new");
        if (openFn == nullptr || closeFn == nullptr || releaseFn == nullptr || holdsVar == nullptr
            || forgetFn == nullptr || staleFn == nullptr || envNewFn == nullptr) return;
        // Reads slots of frames that may be gone, which asan would report.
        if (asan_) staleFn->addFnAttr(llvm::Attribute::DisableSanitizerInstrumentation);
        std::vector<llvm::Function*> functions;
        for (auto& function : *module)
            if (!function.isDeclaration() && &function != openFn && &function != closeFn && &function != releaseFn)
                functions.push_back(&function);
        ClosureReleaseReach byType(*module, freeFn, allocators, ReleaseScan::ByType);
        byType.Scan(functions);
        for (llvm::Function* function : functions)
        {
            if (!byType.Reaches(function) || !canHold(function)) continue;
            llvm::SmallVector<llvm::Instruction*> releases;
            for (auto& inst : llvm::instructions(function))
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst); call != nullptr && byType.Reaches(*call))
                    releases.push_back(call);
            if (auto loads = CollectClosureArgumentHolds(*function, closureTy, releases); !loads.empty())
                held[function].Loads = std::move(loads);
            std::optional<Reachable<true>> afterRelease;
            for (auto& argument : function->args())
            {
                std::vector<ClosurePath> paths;
                ClosurePath prefix;
                CollectClosurePaths(argument.getType(), closureTy, prefix, paths);
                if (paths.empty()) continue;
                llvm::SmallPtrSet<llvm::Instruction*, 16> reads;
                bool readsLater = !CollectClosureReads(&argument, reads);
                if (!afterRelease) afterRelease.emplace(releases, nullptr);
                readsLater |= std::any_of(reads.begin(), reads.end(), [&](llvm::Instruction* read) {
                    return afterRelease->Contains(read); });
                if (!readsLater) continue;
                for (auto& path : paths) held[function].Holds.push_back({ argument.getArgNo(), std::move(path), false });
            }
        }

        ClosureReleaseReach unseen(*module, freeFn, allocators, ReleaseScan::Unseen);
        unseen.Scan(functions);
        // The releases of the program look at the holds from here on.
        const ClosureHoldHelpers helpers = CreateClosureHoldHelpers(holdsVar, openFn, closeFn, releaseFn);
        for (llvm::Function* function : functions)
            if (function->hasFnAttribute(kClosureDtorAttr)) EmitHeldClosureDtor(function, helpers.Release);

        auto* scopeTy = builder->getInt64Ty();
        for (auto& [function, plan] : held)
        {
            const unsigned holdCount = static_cast<unsigned>(plan.Holds.size() + plan.Loads.size());
            llvm::SmallVector<llvm::CallBase*> openers;
            if (!plan.Holds.empty())
                for (auto& inst : llvm::instructions(*function))
                    if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst); call != nullptr && unseen.Reaches(*call))
                        openers.push_back(call);

            // The body moves into a function that takes the scopes as one more argument.
            auto* type = function->getFunctionType();
            llvm::SmallVector<llvm::Type*, 8> parameterTypes(type->param_begin(), type->param_end());
            parameterTypes.push_back(builder->getPtrTy());
            auto* inner = llvm::Function::Create(llvm::FunctionType::get(type->getReturnType(), parameterTypes, false),
                                                 llvm::Function::InternalLinkage, function->getAddressSpace(),
                                                 function->getName() + ".held", module.get());
            inner->copyAttributesFrom(function);
            inner->setVisibility(llvm::GlobalValue::DefaultVisibility);
            inner->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
            inner->setLinkage(llvm::GlobalValue::InternalLinkage);
            inner->splice(inner->begin(), function);
            inner->copyMetadata(function, 0);
            function->clearMetadata();
            function->setPersonalityFn(nullptr);
            // The scopes stay on the stack: asan could move them to a fake one, where no order holds.
            if (asan_) function->addFnAttr(llvm::Attribute::DisableSanitizerInstrumentation);
            for (auto& argument : function->args())
            {
                argument.replaceAllUsesWith(inner->getArg(argument.getArgNo()));
                inner->getArg(argument.getArgNo())->takeName(&argument);
            }
            llvm::Value* scopes = inner->getArg(function->arg_size());
            auto scopeAt = [&](llvm::IRBuilder<>& b, llvm::Value* base, unsigned index) {
                return b.CreateConstInBoundsGEP1_64(scopeTy, base, index);
            };

            llvm::IRBuilder<> b(&*inner->getEntryBlock().getFirstInsertionPt());
            llvm::SmallVector<llvm::Value*, 4> envs, opened;
            for (auto& hold : plan.Holds)
            {
                // Never leaves this frame, so the test of it folds away; the scope itself is in the list.
                opened.push_back(b.CreateAlloca(b.getInt1Ty(), nullptr, "opened"));
                b.CreateStore(b.getFalse(), opened.back());
                llvm::Value* env = inner->getArg(hold.Argument);
                if (!hold.IsEnv)
                {
                    hold.Path.push_back(1);
                    env = b.CreateExtractValue(env, hold.Path);
                }
                envs.push_back(env);
            }
            auto locate = [&](llvm::IRBuilder<>& at) {
                if (inner->getSubprogram() != nullptr && !at.getCurrentDebugLocation())
                    at.SetCurrentDebugLocation(llvm::DILocation::get(*context, 0, 0, inner->getSubprogram()));
            };
            // In front of the outermost loop when there is one: opening early costs nothing but the hold.
            llvm::SmallSetVector<llvm::Instruction*, 8> openAt;
            if (!openers.empty())
            {
                llvm::DominatorTree dominators(*inner);
                llvm::LoopInfo loops(dominators);
                for (llvm::CallBase* opener : openers)
                {
                    llvm::Loop* loop = loops.getLoopFor(opener->getParent());
                    llvm::BasicBlock* before = loop == nullptr ? nullptr : loop->getOutermostLoop()->getLoopPreheader();
                    openAt.insert(before == nullptr ? static_cast<llvm::Instruction*>(opener) : before->getTerminator());
                }
            }
            for (llvm::Instruction* opener : openAt)
            {
                llvm::IRBuilder<> at(opener);
                locate(at);
                for (unsigned i = 0; i < envs.size(); ++i)
                {
                    // A body gets its env without the tag.
                    llvm::Value* env = !plan.Holds[i].IsEnv ? envs[i]
                        : at.CreateIntToPtr(at.CreateOr(at.CreatePtrToInt(envs[i], scopeTy), 1), builder->getPtrTy());
                    at.CreateCall(helpers.OpenOnce, { opened[i], scopeAt(at, scopes, i), env });
                }
            }
            for (unsigned i = 0; i < plan.Loads.size(); ++i)
            {
                const auto& hold = plan.Loads[i];
                const unsigned index = static_cast<unsigned>(plan.Holds.size()) + i;
                llvm::IRBuilder<> at(hold.Load->getNextNode());
                locate(at);
                at.CreateCall(helpers.Close, { scopeAt(at, scopes, index) });   // of the last iteration
                ClosurePath path = hold.Path;
                path.push_back(1);
                at.CreateCall(helpers.Open, { scopeAt(at, scopes, index), at.CreateExtractValue(hold.Load, path) });
                // Close after a call no other one can follow; what is left closes with the function.
                for (llvm::CallBase* taker : hold.Takers)
                {
                    Reachable<true> later({ taker }, hold.Load);
                    if (taker->isTerminator() || std::any_of(hold.Takers.begin(), hold.Takers.end(),
                            [&](llvm::CallBase* other) { return later.Contains(other); })) continue;
                    llvm::IRBuilder<> after(taker->getNextNode());
                    locate(after);
                    after.CreateCall(helpers.Close, { scopeAt(after, scopes, index) });
                }
            }

            b.SetInsertPoint(llvm::BasicBlock::Create(*context, "entry", function));
            auto* storage = b.CreateAlloca(llvm::ArrayType::get(scopeTy, holdCount), nullptr, "holds");
            for (unsigned i = 0; i < holdCount; ++i) b.CreateStore(b.getInt64(0), scopeAt(b, storage, i));
            llvm::SmallVector<llvm::Value*, 8> args;
            for (auto& argument : function->args()) args.push_back(&argument);
            args.push_back(storage);
            auto closeAll = [&](llvm::ArrayRef<llvm::OperandBundleDef> bundles) {
                for (unsigned i = holdCount; i-- > 0;) b.CreateCall(helpers.Close, { scopeAt(b, storage, i) }, bundles);
            };
            llvm::Function* personality = cppInteropUsed_ && !inner->doesNotThrow()
                ? GetTargetEhPersonality() : nullptr;
            llvm::CallBase* call = nullptr;
            if (personality == nullptr) call = b.CreateCall(inner, args);
            else
            {
                auto* returned = llvm::BasicBlock::Create(*context, "returned", function);
                auto* thrown = llvm::BasicBlock::Create(*context, "thrown", function);
                function->setPersonalityFn(personality);
                call = b.CreateInvoke(inner, returned, thrown, args);
                b.SetInsertPoint(thrown);
                if (targetWindows_)
                {
                    auto* pad = b.CreateCleanupPad(llvm::ConstantTokenNone::get(*context), {});
                    llvm::Value* token = pad;
                    closeAll(llvm::OperandBundleDef("funclet", token));
                    b.CreateCleanupRet(pad);
                }
                else
                {
                    auto* pad = b.CreateLandingPad(
                        llvm::StructType::get(*context, { b.getPtrTy(), b.getInt32Ty() }), 0);
                    pad->setCleanup(true);
                    closeAll({});
                    b.CreateResume(pad);
                }
                b.SetInsertPoint(returned);
            }
            call->setCallingConv(inner->getCallingConv());
            // The ABI attributes of the parameters and the result; nothing else describes the call.
            llvm::SmallVector<llvm::AttributeSet, 8> argumentAttrs;
            for (unsigned i = 0; i < inner->arg_size(); ++i)
                argumentAttrs.push_back(inner->getAttributes().getParamAttrs(i));
            call->setAttributes(llvm::AttributeList::get(*context, llvm::AttributeSet(),
                                                         inner->getAttributes().getRetAttrs(), argumentAttrs));
            closeAll({});
            if (call->getType()->isVoidTy()) b.CreateRetVoid();
            else b.CreateRet(call);
        }

        // Last, no scan knows it: a new env clears the holds that name an old one at its address.
        auto* newFn = llvm::Function::Create(envNewFn->getFunctionType(), llvm::Function::InternalLinkage,
                                             "__closure_env_new.list", *module);
        envNewFn->replaceUsesWithIf(newFn, [&](llvm::Use& use) { return llvm::isa<llvm::CallBase>(use.getUser()); });
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(*context, "entry", newFn));
        auto* env = b.CreateCall(envNewFn, { newFn->getArg(0), newFn->getArg(1) });
        b.CreateCall(forgetFn, { b.CreateThreadLocalAddress(holdsVar), env });
        b.CreateRet(env);
}

// The closure destructor of a program that holds closures: `if (owned) __closure_env_release(env)`.
void LLVMBackend::EmitHeldClosureDtor(llvm::Function* dtorFn, llvm::Function* releaseFn)
{
        dtorFn->dropAllReferences();
        llvm::IRBuilder<> b(llvm::BasicBlock::Create(*context, "entry", dtorFn));
        auto* ownedBB = llvm::BasicBlock::Create(*context, "owned", dtorFn);
        auto* doneBB = llvm::BasicBlock::Create(*context, "done", dtorFn);
        auto* envField = b.CreateStructGEP(GetClosureFatPtrType(), dtorFn->getArg(0), 1, "envfield");
        auto* env = b.CreateLoad(b.getPtrTy(), envField, "env");
        b.CreateCondBr(b.CreateICmpNE(b.CreateAnd(b.CreatePtrToInt(env, b.getInt64Ty()), 1), b.getInt64(0)),
                       ownedBB, doneBB);
        b.SetInsertPoint(ownedBB);
        b.CreateCall(releaseFn, { env });
        b.CreateBr(doneBB);
        b.SetInsertPoint(doneBB);
        b.CreateStore(llvm::ConstantPointerNull::get(b.getPtrTy()), envField);
        b.CreateRetVoid();
}

/*
 * Open(scope, taggedEnv); OpenOnce(opened, scope, taggedEnv) tests and sets the flag `opened`;
 * Close(scope) does nothing for a scope that is not in the list. The tests are in line, the list work
 * of core out of line. Release(taggedEnv) is what the closure destructor calls.
 */
LLVMBackend::ClosureHoldHelpers LLVMBackend::CreateClosureHoldHelpers(llvm::GlobalVariable* holdsVar,
    llvm::Function* openFn, llvm::Function* closeFn, llvm::Function* releaseFn)
{
        auto* scopeTy = builder->getInt64Ty();
        auto* onePtrTy = llvm::FunctionType::get(builder->getVoidTy(), { builder->getPtrTy() }, false);
        auto* twoPtrTy = llvm::FunctionType::get(builder->getVoidTy(), { builder->getPtrTy(), builder->getPtrTy() }, false);
        auto make = [&](const char* name, llvm::FunctionType* type, llvm::Attribute::AttrKind inlining) {
            auto* function = llvm::Function::Create(type, llvm::Function::InternalLinkage, name, *module);
            function->addFnAttr(inlining);
            return function;
        };
        // `name(args...)`: the core function with the list of this thread, in a frame of its own.
        auto makeListCall = [&](const char* name, llvm::FunctionType* type, llvm::Function* target, bool passFrame) {
            auto* function = make(name, type, llvm::Attribute::NoInline);
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(*context, "entry", function));
            llvm::SmallVector<llvm::Value*, 4> args{ b.CreateThreadLocalAddress(holdsVar) };
            for (auto& argument : function->args()) args.push_back(&argument);
            if (passFrame)
                args.push_back(b.CreateIntrinsic(llvm::Intrinsic::frameaddress, { b.getPtrTy() }, { b.getInt32(0) }));
            b.CreateCall(target, args);
            b.CreateRetVoid();
            return function;
        };
        auto* openListFn = makeListCall("__closure_hold_open.list", twoPtrTy, openFn, true);
        auto* closeListFn = makeListCall("__closure_hold_close.list", onePtrTy, closeFn, false);
        auto* threePtrTy = llvm::FunctionType::get(builder->getVoidTy(),
            { builder->getPtrTy(), builder->getPtrTy(), builder->getPtrTy() }, false);
        ClosureHoldHelpers helpers{ openListFn, make("__closure_hold_enter", threePtrTy, llvm::Attribute::AlwaysInline),
                                    make("__closure_hold_leave", onePtrTy, llvm::Attribute::AlwaysInline),
                                    makeListCall("__closure_env_release.list", onePtrTy, releaseFn, true) };
        auto emitTest = [&](llvm::Function* function, auto test, auto act) {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(*context, "entry", function));
            auto* actBB = llvm::BasicBlock::Create(*context, "act", function);
            auto* doneBB = llvm::BasicBlock::Create(*context, "done", function);
            b.CreateCondBr(test(b), actBB, doneBB, llvm::MDBuilder(*context).createBranchWeights(1, 1u << 10));
            b.SetInsertPoint(actBB);
            act(b);
            b.CreateBr(doneBB);
            b.SetInsertPoint(doneBB);
            b.CreateRetVoid();
        };
        llvm::Function* once = helpers.OpenOnce;
        emitTest(once, [&](llvm::IRBuilder<>& b) { return b.CreateNot(b.CreateLoad(b.getInt1Ty(), once->getArg(0))); },
                 [&](llvm::IRBuilder<>& b) {
                     b.CreateStore(b.getTrue(), once->getArg(0));
                     b.CreateCall(openListFn, { once->getArg(1), once->getArg(2) });
                 });
        llvm::Function* leave = helpers.Close;
        emitTest(leave, [&](llvm::IRBuilder<>& b) {
                     return b.CreateICmpNE(b.CreateLoad(scopeTy, leave->getArg(0)), b.getInt64(0)); },
                 [&](llvm::IRBuilder<>& b) { b.CreateCall(closeListFn, { leave->getArg(0) }); });
        return helpers;
}

llvm::Function* LLVMBackend::GenerateClosureCaptureCleanup(const std::string& name, llvm::StructType* capTy,
        const std::vector<std::pair<unsigned, std::string>>& owningFields)
{
        if (owningFields.empty()) return nullptr;
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* i32Ty   = builder->getInt32Ty();
        auto* voidTy  = llvm::Type::getVoidTy(*context);
        auto* fnTy = llvm::FunctionType::get(voidTy, { i8PtrTy, i8PtrTy, i32Ty }, false);
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage, name, module.get());

        // Created first: it may emit its own body, and needs no builder position.
        llvm::Function* envMove = GetOrCreateClosureEnvMove();
        auto savedIP  = builder->saveIP();
        auto* entry   = llvm::BasicBlock::Create(*context, "entry", fn);
        auto* notMoveBB = llvm::BasicBlock::Create(*context, "notmove", fn);
        auto* moveBB  = llvm::BasicBlock::Create(*context, "move", fn);
        auto* cloneBB = llvm::BasicBlock::Create(*context, "clone", fn);
        auto* freeBB  = llvm::BasicBlock::Create(*context, "free", fn);
        builder->SetInsertPoint(entry);
        auto* dstCaps = builder->CreateBitCast(fn->getArg(0), cflat_llvm::PointerTo(capTy), "dstcaps");
        builder->CreateCondBr(builder->CreateICmpEQ(fn->getArg(2), builder->getInt32(2)),
                              moveBB, notMoveBB);
        builder->SetInsertPoint(notMoveBB);
        auto* isClone = builder->CreateICmpEQ(fn->getArg(2), builder->getInt32(1));
        builder->CreateCondBr(isClone, cloneBB, freeBB);

        /*
         * MOVE: dst (handed over) and src (kept by the moved-from closure) hold the same bytes.
         * Like a C++ lambda move, field by field: scalars stay in both; an owning value moves to
         * dst and src's field is left in CFlat's moved-from (null) state; a captured closure
         * keeps its code in both and moves its own env recursively (__closure_env_move).
         */
        builder->SetInsertPoint(moveBB);
        {
            auto* srcCaps = builder->CreateBitCast(fn->getArg(1), cflat_llvm::PointerTo(capTy), "srccaps");
            for (const auto& [idx, tn] : owningFields)
            {
                llvm::Type* fieldTy = capTy->getElementType(idx);
                auto* srcField = builder->CreateStructGEP(capTy, srcCaps, idx);
                if (fieldTy == GetClosureFatPtrType() && envMove != nullptr)
                {
                    auto* srcEnv = builder->CreateStructGEP(capTy->getElementType(idx), srcField, 1);
                    auto* moved = builder->CreateCall(envMove->getFunctionType(), envMove, { srcEnv });
                    auto* dstField = builder->CreateStructGEP(capTy, dstCaps, idx);
                    builder->CreateStore(moved, builder->CreateStructGEP(fieldTy, dstField, 1));
                    continue;
                }
                if (auto* arrayTy = llvm::dyn_cast<llvm::ArrayType>(fieldTy))
                {
                    llvm::Type* elemTy = nullptr;
                    uint64_t count = PeelFixedArrayType(arrayTy, elemTy);
                    auto* elems = builder->CreateBitCast(srcField, cflat_llvm::PointerTo(elemTy),
                                                          "move.arr.elems");
                    EmitFixedArrayElementWalk(*builder, elems, elemTy, count,
                        [&](llvm::Value* elemPtr) {
                            builder->CreateStore(llvm::Constant::getNullValue(elemTy), elemPtr);
                        });
                }
                else
                    builder->CreateStore(llvm::Constant::getNullValue(fieldTy), srcField);
            }
            builder->CreateRetVoid();
        }

        // CLONE: dst currently aliases src's owning handles (byte copy); replace each with a
        // deep copy so dst owns independent buffers.
        builder->SetInsertPoint(cloneBB);
        auto* srcCaps = builder->CreateBitCast(fn->getArg(1), cflat_llvm::PointerTo(capTy), "srccaps");
        for (const auto& [idx, tn] : owningFields)
        {
            NamedVariable argNV;
            argNV.Storage  = builder->CreateStructGEP(capTy, srcCaps, idx);
            argNV.BaseType = capTy->getElementType(idx);
            argNV.TypeAndValue.TypeName = tn;
            auto* dstField = builder->CreateStructGEP(capTy, dstCaps, idx);
            if (auto* arrayTy = llvm::dyn_cast<llvm::ArrayType>(argNV.BaseType))
            {
                llvm::Type* elemTy = nullptr;
                uint64_t count = PeelFixedArrayType(arrayTy, elemTy);
                auto* srcElems = builder->CreateBitCast(argNV.Storage,
                    cflat_llvm::PointerTo(elemTy), "clone.arr.src");
                auto* dstElems = builder->CreateBitCast(dstField,
                    cflat_llvm::PointerTo(elemTy), "clone.arr.dst");
                EmitFixedArrayElementWalk(*builder, srcElems, elemTy, count,
                    [&](llvm::Value* srcElem, llvm::Value* index) {
                        auto* dstElem = builder->CreateInBoundsGEP(elemTy, dstElems,
                            { index }, "clone.arr.elem");
                        NamedVariable elemNV;
                        elemNV.Storage = srcElem;
                        elemNV.BaseType = elemTy;
                        elemNV.TypeAndValue.TypeName = tn;
                        if (auto* copied = CreateOverloadedFunctionCall("copy", { elemNV }))
                            builder->CreateStore(copied, dstElem);
                    });
            }
            else if (auto* copied = CreateOverloadedFunctionCall("copy", { argNV }))
                builder->CreateStore(copied, dstField);
        }
        builder->CreateRetVoid();

        // FREE: destruct dst's owning fields.
        builder->SetInsertPoint(freeBB);
        for (const auto& [idx, tn] : owningFields)
        {
            auto* fldPtr = builder->CreateStructGEP(capTy, dstCaps, idx);
            if (llvm::isa<llvm::ArrayType>(capTy->getElementType(idx)))
                EmitFullDestructorOverStorage(*builder, fldPtr, capTy->getElementType(idx),
                    GetOrCreateFullDestructor(tn), tn, true);
            else if (auto* dtor = GetOrCreateFullDestructor(tn))
                builder->CreateCall(dtor->getFunctionType(), dtor,
                    { builder->CreateBitCast(fldPtr, dtor->getArg(0)->getType()) });
        }
        builder->CreateRetVoid();
        builder->restoreIP(savedIP);
        return fn;
    }

void LLVMBackend::EnsureStrConcatRegistered()
{
        if (strConcatRegistered) return;
        strConcatRegistered = true;
        RegisterBuiltinStrConcat();
    }

llvm::StructType* LLVMBackend::VaListTagType()
{
        auto* i32Ty = llvm::Type::getInt32Ty(*context);
        auto* ptrTy = llvm::PointerType::getUnqual(*context);
        return llvm::StructType::get(*context, { i32Ty, i32Ty, ptrTy, ptrTy });
    }

void LLVMBackend::CreateVaStart(llvm::Value* apAlloca)
{
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::vastart,
                                                                { apAlloca->getType() });
        // macOS arm64 (Darwin): va_list is a plain char* (Apple passes every variadic
        // argument on the stack), so the slot IS the va_list - init it directly, exactly
        // like the Windows path. NOT the x86-64 SysV __va_list_tag indirection below.
        if (!targetWindows_ && !targetMacOS_)
        {
            // x86-64 SysV: allocate the 24-byte tag, point the va_list slot at it, init the tag.
            auto* tag = AllocaAtEntry(VaListTagType(), nullptr, "va.tag", 16);
            builder->CreateStore(tag, apAlloca);
            builder->CreateCall(fn, {tag});
            return;
        }
        builder->CreateCall(fn, {apAlloca});
    }

void LLVMBackend::CreateVaEnd(llvm::Value* apAlloca)
{
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::vaend,
                                                                { apAlloca->getType() });
        if (!targetWindows_ && !targetMacOS_)
        {
            // x86-64 SysV: the slot holds the tag pointer (set by CreateVaStart); va_end takes the tag.
            auto* tag = builder->CreateLoad(llvm::PointerType::getUnqual(*context), apAlloca, "va.tag");
            builder->CreateCall(fn, {tag});
            return;
        }
        builder->CreateCall(fn, {apAlloca});
    }

llvm::Value* LLVMBackend::CreateFloatIntrinsic(const std::string& methodName, llvm::Value* floatVal)
{
        llvm::Intrinsic::ID id;
        if      (methodName == "round")     id = llvm::Intrinsic::round;
        else if (methodName == "floor")     id = llvm::Intrinsic::floor;
        else if (methodName == "ceil")      id = llvm::Intrinsic::ceil;
        else if (methodName == "trunc")     id = llvm::Intrinsic::trunc;
        else if (methodName == "abs")       id = llvm::Intrinsic::fabs;
        else if (methodName == "rint")      id = llvm::Intrinsic::rint;
        else if (methodName == "nearbyint") id = llvm::Intrinsic::nearbyint;
        else if (methodName == "sqrt")      id = llvm::Intrinsic::sqrt;
        else if (methodName == "sin")       id = llvm::Intrinsic::sin;
        else if (methodName == "cos")       id = llvm::Intrinsic::cos;
        else if (methodName == "exp")       id = llvm::Intrinsic::exp;
        else if (methodName == "exp2")      id = llvm::Intrinsic::exp2;
        else if (methodName == "log")       id = llvm::Intrinsic::log;
        else if (methodName == "log2")      id = llvm::Intrinsic::log2;
        else if (methodName == "log10")     id = llvm::Intrinsic::log10;
        else return nullptr;

        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), id, {floatVal->getType()});
        return builder->CreateCall(fn, {floatVal});
    }

llvm::Value* LLVMBackend::CreateRdtscp()
{
        // llvm.x86.rdtscp returns { i64 cycles, i32 aux } and takes no arguments.
        auto* fn   = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::x86_rdtscp);
        auto* call = builder->CreateCall(fn, {});
        return builder->CreateExtractValue(call, { 0u }, "rdtscp");
    }

llvm::Value* LLVMBackend::CreateReadCycleCounter()
{
        // llvm.readcyclecounter is target-independent: it returns an i64 cycle
        // count and takes no arguments. Lowers to RDTSC on x86, the cycle-count
        // register elsewhere (e.g. mftb/CNTVCT), or 0 where unsupported.
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::readcyclecounter);
        return builder->CreateCall(fn, {}, "cyclecount");
    }

void LLVMBackend::CreateLfence()
{
        // llvm.x86.sse2.lfence returns void and takes no arguments.
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::x86_sse2_lfence);
        builder->CreateCall(fn, {});
    }

void LLVMBackend::CreateFenceAcquire()
{
        builder->CreateFence(llvm::AtomicOrdering::Acquire);
    }

void LLVMBackend::CreatePause()
{
        // llvm.x86.sse2.pause returns void and takes no arguments.
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::x86_sse2_pause);
        builder->CreateCall(fn, {});
    }

llvm::Value* LLVMBackend::CreatePopcount(llvm::Value* intVal)
{
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::ctpop, { intVal->getType() });
        return builder->CreateCall(fn, { intVal }, "popcount");
    }

llvm::Value* LLVMBackend::CreateCtz(llvm::Value* intVal)
{
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::cttz, { intVal->getType() });
        return builder->CreateCall(fn, { intVal, llvm::ConstantInt::getFalse(*context) }, "ctz");
    }

llvm::Value* LLVMBackend::CreateClz(llvm::Value* intVal)
{
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::ctlz, { intVal->getType() });
        return builder->CreateCall(fn, { intVal, llvm::ConstantInt::getFalse(*context) }, "clz");
    }

void LLVMBackend::CreatePrefetch(llvm::Value* addr)
{
        auto* i32ty = llvm::Type::getInt32Ty(*context);
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::prefetch, { addr->getType() });
        builder->CreateCall(fn, {
            addr,
            llvm::ConstantInt::get(i32ty, 0),   // rw: 0 = read
            llvm::ConstantInt::get(i32ty, 3),   // locality: 3 = high temporal
            llvm::ConstantInt::get(i32ty, 1) }); // cache type: 1 = data cache
    }

llvm::Value* LLVMBackend::CreateFma(llvm::Value* a, llvm::Value* b, llvm::Value* c)
{
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::fma, { a->getType() });
        return builder->CreateCall(fn, { a, b, c }, "fma");
    }

llvm::Value* LLVMBackend::CreateExpect(llvm::Value* cond, bool expected)
{
        auto* fn = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::expect, { cond->getType() });
        return builder->CreateCall(fn, { cond, llvm::ConstantInt::get(cond->getType(), expected ? 1 : 0) }, "expect");
    }

llvm::Value* LLVMBackend::CreateIntegerConvert(const std::string& methodName, llvm::Value* intVal)
{
        struct Target { unsigned bits; bool isSigned; };
        static const std::unordered_map<std::string, Target> table = {
            {"to_i8",  {8,  true}},  {"to_u8",  {8,  false}},
            {"to_i16", {16, true}},  {"to_u16", {16, false}},
            {"to_i32", {32, true}},  {"to_u32", {32, false}},
            {"to_i64", {64, true}},  {"to_u64", {64, false}},
            {"to_i128", {128, true}}, {"to_u128", {128, false}},
        };
        auto it = table.find(methodName);
        if (it == table.end()) return nullptr;

        unsigned srcBits  = intVal->getType()->getIntegerBitWidth();
        unsigned destBits = it->second.bits;
        auto* destTy = llvm::Type::getIntNTy(*context, destBits);

        if (srcBits > destBits)  return builder->CreateTrunc(intVal, destTy);
        if (srcBits < destBits)  return it->second.isSigned
                                     ? builder->CreateSExt(intVal, destTy)
                                     : builder->CreateZExt(intVal, destTy);
        return intVal; // same width - no-op
    }
